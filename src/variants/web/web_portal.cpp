#ifdef ARDUINO

#include "web_portal.h"

#include <Arduino.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_https_server.h>
#include <lwip/sockets.h>
#include <mbedtls/platform.h>

#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

#include "generated/web_assets.h"
#include "captive_dns.h"
#include "config_store.h"
#include "tls_cert.h"
#include "web_request.h"
#include "debug_serial.h"
#ifdef DEBUG_WEB
#include <mbedtls/base64.h>
#endif

namespace {
constexpr std::uint16_t kDnsPort = 53;
constexpr int kDnsPacketsPerLoop = 4;
constexpr std::size_t kMaxDnsQuery = 512;
constexpr std::uint32_t kDnsDropLogMs = 10000;
// While a Wi-Fi scan takes the radio off-channel, status pushes are throttled
// so the Wi-Fi TX buffers stay free for the browser's requests.
constexpr std::uint32_t kScanStatusIntervalMs = 1000;
constexpr std::uint32_t kPolicyIntervalMs = 1000;
// Each TLS session holds ~35 kB (mbedTLS record buffers), in PSRAM when present (see useTlsPsram).
constexpr std::size_t kMaxHttpsSockets = 4;
constexpr std::size_t kMaxRedirectSockets = 2;
constexpr std::size_t kMaxPlainSockets = 7;  // HTTPS off: UI/API on port 80
constexpr std::size_t kMaxClientSockets = kMaxPlainSockets;
constexpr std::uint16_t kHttpsCtrlPort = 32768;
constexpr std::uint16_t kHttpCtrlPort = 32769;
// Arduino-ESP32 2.x builds mbedTLS with CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC: next to Wi-Fi and
// BLE, internal RAM then only fits a few TLS sessions and further handshakes fail with
// MBEDTLS_ERR_SSL_ALLOC_FAILED (-0x7F00). Small blocks matter too: every session parses its own
// copy of the certificate and key, and handshakes allocate many small bignums. Internal RAM
// left over must cover the Wi-Fi TX buffers and the AES/SHA DMA bounce buffers (otherwise
// "esp-aes: Failed to allocate memory" and "could not send data: 12"), so all mbedTLS blocks go
// to PSRAM; internal RAM is only the fallback.
void* tlsCalloc(std::size_t count, std::size_t size) {
    void* block = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return block ? block : heap_caps_calloc(count, size, MALLOC_CAP_8BIT);
}
void tlsFree(void* block) { heap_caps_free(block); }
void useTlsPsram() {
    if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0) return;
    mbedtls_platform_set_calloc_free(tlsCalloc, tlsFree);
}

void logMemory(const char* when) {
    DBG_SERIAL.printf("[Mem] %s: internal %u kB free (largest %u kB), PSRAM %u/%u kB free\n", when,
                      static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                      static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                      static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                      static_cast<unsigned>(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024));
}
constexpr std::size_t kMaxSocketFrame = 128;  // clients only listen; anything larger closes the socket
constexpr int kBodyRecvRetries = 3;
// Firmware uploads: receive timeouts (5 s each) tolerated in a row while the browser sends the image.
constexpr int kUploadRecvRetries = 6;
constexpr std::size_t kUploadChunk = 4096;

const char* const kPostEndpoints[] = {"scan",     "pair",    "unpair", "connect",       "disconnect", "simulate",
                                      "control",  "config",  "factory-reset", "restart",    "wifi-scan",
                                      "firmware/check", "firmware/install"};

// Scheme of the web interface; written in WebPortal::begin() before any server task starts.
bool secureWeb = true;

const char* scheme() { return secureWeb ? "https://" : "http://"; }
std::string staIp() { return WiFi.localIP().toString().c_str(); }
std::string apIp() { return WiFi.softAPIP().toString().c_str(); }

// False if the header is absent; an empty header is present with an empty value.
bool header(httpd_req_t* request, const char* name, std::string& value) {
    value.clear();
    const std::size_t length = httpd_req_get_hdr_value_len(request, name);
    std::string buffer(length + 1, '\0');
    if (httpd_req_get_hdr_value_str(request, name, &buffer[0], buffer.size()) != ESP_OK) return false;
    value.assign(buffer.c_str(), length);
    return true;
}

bool hasHeader(httpd_req_t* request, const char* name) {
    std::string ignored;
    return header(request, name, ignored);
}

std::string pathOf(httpd_req_t* request) {
    const char* uri = request->uri;
    return std::string(uri, std::strcspn(uri, "?"));
}

esp_err_t sendJson(httpd_req_t* request, int status, const std::string& body) {
    httpd_resp_set_status(request, web::statusLine(status));
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, body.data(), body.size());
}

esp_err_t redirectTo(httpd_req_t* request, const std::string& location) {
    httpd_resp_set_status(request, web::statusLine(302));
    httpd_resp_set_hdr(request, "Location", location.c_str());
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, nullptr, 0);
}

std::string errorJson(const std::string& message) {
    JsonDocument document;
    document["error"] = message;
    std::string body;
    serializeJson(document, body);
    return body;
}

// Answers and, if the request body was not read, closes the connection
// instead of draining a body nobody wants.
esp_err_t reject(httpd_req_t* request, int status, const char* body) {
    sendJson(request, status, body);
    return request->content_len > 0 ? ESP_FAIL : ESP_OK;
}

// Reads exactly Content-Length bytes (max ApiExchange::kMaxBodySize).
int readBody(httpd_req_t* request, std::string& body) {
    const std::size_t total = request->content_len;
    std::string storage(total + 1, '\0');
    web::BodyReceipt receipt{total, 0, false};
    char chunk[256];
    int retries = 0;
    while (receipt.received < total && !receipt.invalid) {
        const std::size_t wanted = std::min(sizeof(chunk), total - receipt.received);
        const int got = httpd_req_recv(request, chunk, wanted);
        if (got == HTTPD_SOCK_ERR_TIMEOUT && ++retries < kBodyRecvRetries) continue;
        if (got <= 0) break;
        receipt.append(&storage[0], chunk, static_cast<std::size_t>(got), receipt.received, total);
    }
    const int status = web::bodyStatus(&receipt, total, false);
    if (status == 200) body.assign(storage.c_str(), receipt.received);
    return status;
}

// Captive portal: OS connectivity checks and unknown hosts land on the UI.
esp_err_t notFound(httpd_req_t* request, httpd_err_code_t) {
    std::string host;
    header(request, "Host", host);
    if (request->method == HTTP_GET && !web::ownHost(host, staIp(), apIp()) && (WiFi.getMode() & WIFI_AP))
        return redirectTo(request, scheme() + apIp() + "/");
    return reject(request, 404, "{\"error\":\"not found\"}");
}

// HTTPS mode: port 80 only redirects to HTTPS (captive-portal probes included).
esp_err_t redirectToHttps(httpd_req_t* request) {
    std::string host;
    header(request, "Host", host);
    return redirectTo(request, web::httpsRedirect(host, request->uri, staIp(), apIp()));
}
// HTTPS off: OS connectivity checks land on the UI.
esp_err_t redirectToPortal(httpd_req_t* request) { return redirectTo(request, "http://" + apIp() + "/"); }
}  // namespace

struct WebPortal::Impl {
    struct Broadcast {
        Impl* impl;
        std::string message;
    };

    WebPortal& portal;
    httpd_handle_t server = nullptr;    // UI, REST API and WebSocket (HTTPS on 443, or HTTP on 80)
    httpd_handle_t redirect = nullptr;  // HTTPS mode only: port 80 -> HTTPS
    web::TlsIdentity tls;
    // Plain lwIP socket instead of WiFiUDP: replies dropped while the Wi-Fi TX
    // buffers are full (ENOMEM) are counted and logged rate-limited, not per packet.
    int dnsSocket = -1;
    web::CaptiveDns captiveDns;
    std::vector<std::uint8_t> dnsReply;
    bool dnsRunning = false;
    unsigned dnsDropped = 0;
    int dnsLastErrno = 0;
    std::uint32_t lastDnsDropLogMs = 0;
    bool mdnsRunning = false;
    bool scanPending = false;
    bool configPending = false;
    bool wifiScanPending = false;
    std::string wifiScanJson;
    std::atomic<bool> sending{false};
#ifdef DEBUG_WEB
    std::uint64_t debugCursor = 0;
    std::size_t websocketClients = 0;
    std::uint32_t lastWebSocketLogMs = 0;
    struct LogResponse {
        httpd_req_t* request;
        std::string offset;
        bool started = false;
    };

    static bool logSink(const char* data, std::size_t size, std::uint64_t end, void* context) {
        auto& response = *static_cast<LogResponse*>(context);
        auto* request = response.request;
        if (!data) {
            httpd_resp_set_type(request, "text/plain; charset=utf-8");
            httpd_resp_set_hdr(request, "Cache-Control", "no-store");
            httpd_resp_set_hdr(request, "Content-Disposition", "attachment; filename=\"debug.log\"");
            response.offset = std::to_string(end);
            httpd_resp_set_hdr(request, "X-Debug-End", response.offset.c_str());
            httpd_resp_set_hdr(request, "X-Debug-Logging", debugweb::loggingEnabled() ? "on" : "off");
            return true;
        }
        response.started = true;
        return httpd_resp_send_chunk(request, data, size) == ESP_OK;
    }

    static esp_err_t debugLog(httpd_req_t* request) {
        LogResponse response{request, {}, false};
        if (!debugweb::streamLog(logSink, &response))
            return response.started ? ESP_FAIL : sendJson(request, 503, "{\"error\":\"debug log unavailable\"}");
        return httpd_resp_send_chunk(request, nullptr, 0);
    }

    // {"enabled":false} stops file logging (and the web output); true resumes it.
    static esp_err_t debugLogging(httpd_req_t* request) {
        std::string contentType;
        std::string origin;
        header(request, "Content-Type", contentType);
        const bool hasOrigin = header(request, "Origin", origin);
        const int policy = web::postRequestStatus(contentType, hasOrigin, origin, staIp(), apIp(),
                                                  hasHeader(request, "Transfer-Encoding"), secureWeb);
        if (policy != 200) {
            return reject(request, policy, policy == 415 ? "{\"error\":\"Content-Type must be application/json\"}" :
                policy == 403 ? "{\"error\":\"foreign origin\"}" : "{\"error\":\"chunked bodies not supported\"}");
        }
        if (request->content_len > ApiExchange::kMaxBodySize)
            return reject(request, 413, "{\"error\":\"request body too large\"}");
        std::string body;
        if (readBody(request, body) != 200) {
            sendJson(request, 400, "{\"error\":\"incomplete or invalid body\"}");
            return ESP_FAIL;
        }
        JsonDocument document;
        if (deserializeJson(document, body) || !document["enabled"].is<bool>())
            return sendJson(request, 400, "{\"error\":\"expected {\\\"enabled\\\":true|false}\"}");
        debugweb::setLoggingEnabled(document["enabled"].as<bool>());
        return sendJson(request, 200, debugweb::loggingEnabled() ? "{\"enabled\":true}" : "{\"enabled\":false}");
    }

    void publishDebug() {
        if (!server || sending) return;
        std::array<int, kMaxClientSockets> fds{};
        std::size_t count = fds.size();
        if (httpd_get_client_list(server, &count, fds.data()) != ESP_OK) return;
        std::size_t listeners = 0;
        for (std::size_t i = 0; i < count; ++i)
            listeners += httpd_ws_get_fd_info(server, fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET;
        const std::uint32_t now = millis();
        if (listeners != websocketClients && now - lastWebSocketLogMs >= 1000) {
            websocketClients = listeners;
            lastWebSocketLogMs = now;
            DBG_SERIAL.printf("[WebSocket] %s (%u client(s))\n",
                              websocketClients ? "client connected" : "client disconnected",
                              static_cast<unsigned>(websocketClients));
        }
        const bool listening = listeners != 0;
        if (!listening) return;
        char data[1024];
        const auto chunk = debugweb::readChunk(debugCursor, data, sizeof(data));
        if (!chunk.size) return;
        // Base64 preserves byte offsets and partial UTF-8 sequences across frames.
        unsigned char encoded[4 * ((sizeof(data) + 2) / 3) + 1];
        std::size_t length = 0;
        if (mbedtls_base64_encode(encoded, sizeof(encoded), &length,
                                 reinterpret_cast<const unsigned char*>(data), chunk.size) != 0) return;
        JsonDocument document;
        document["type"] = "debug";
        document["start"] = chunk.start;
        document["end"] = chunk.end;
        document["reset"] = chunk.reset;
        document["data"] = std::string(reinterpret_cast<const char*>(encoded), length);
        std::string message;
        serializeJson(document, message);
        if (broadcast(message)) debugCursor = chunk.end;
    }
#endif

    explicit Impl(WebPortal& owner) : portal(owner) {}

    bool startDns() {
        dnsSocket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (dnsSocket < 0) return false;
        const int reuse = 1;
        ::setsockopt(dnsSocket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(kDnsPort);
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        if (::bind(dnsSocket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
            stopDns();
            return false;
        }
        return true;
    }

    void stopDns() {
        if (dnsSocket >= 0) ::close(dnsSocket);
        dnsSocket = -1;
    }

    static Impl& of(httpd_req_t* request) { return *static_cast<Impl*>(request->user_ctx); }

    static esp_err_t index(httpd_req_t* request) {
        httpd_resp_set_type(request, "text/html");
        httpd_resp_set_hdr(request, "Content-Encoding", "gzip");
        httpd_resp_set_hdr(request, "Cache-Control", "no-cache");
        return httpd_resp_send(request, reinterpret_cast<const char*>(kIndexHtmlGz), sizeof(kIndexHtmlGz));
    }

    static esp_err_t serveIcon(httpd_req_t* request) {
        httpd_resp_set_type(request, "image/png");
        httpd_resp_set_hdr(request, "Cache-Control", "public, max-age=86400");
        return httpd_resp_send(request, reinterpret_cast<const char*>(kAppIconPng), sizeof(kAppIconPng));
    }

    static esp_err_t serveManifest(httpd_req_t* request) {
        static const char kManifest[] =
            "{\"name\":\"Domyos TB900\","
            "\"short_name\":\"TB900\","
            "\"start_url\":\"/\","
            "\"display\":\"standalone\","
            "\"background_color\":\"#07111d\","
            "\"theme_color\":\"#07111d\","
            "\"icons\":[{\"src\":\"/icon-180.png\",\"sizes\":\"180x180\",\"type\":\"image/png\",\"purpose\":\"any\"}]}";
        httpd_resp_set_type(request, "application/manifest+json");
        httpd_resp_set_hdr(request, "Cache-Control", "no-cache");
        return httpd_resp_send(request, kManifest, sizeof(kManifest) - 1);
    }

    static esp_err_t serveCaCert(httpd_req_t* request) {
        std::string caPem;
        if (!web::loadTlsCaCert(caPem)) return reject(request, 404, "{\"error\":\"no certificate stored\"}");
        httpd_resp_set_type(request, "application/x-x509-ca-cert");
        httpd_resp_set_hdr(request, "Content-Disposition", "attachment; filename=\"Domyos-TB900-CA.crt\"");
        httpd_resp_set_hdr(request, "Cache-Control", "no-store");
        return httpd_resp_send(request, caPem.c_str(), caPem.size());
    }

    static esp_err_t tlsCertUpload(httpd_req_t* request) {
        std::string contentType;
        std::string origin;
        header(request, "Content-Type", contentType);
        const bool hasOrigin = header(request, "Origin", origin);
        const int policy = web::postRequestStatus(contentType, hasOrigin, origin, staIp(), apIp(),
                                                  hasHeader(request, "Transfer-Encoding"), secureWeb);
        if (policy != 200) {
            return reject(request, policy, policy == 415 ? "{\"error\":\"Content-Type must be application/json\"}" :
                policy == 403 ? "{\"error\":\"foreign origin\"}" : "{\"error\":\"chunked bodies not supported\"}");
        }
        constexpr std::size_t kMaxTlsBody = 8192;
        const std::size_t total = request->content_len;
        if (total == 0 || total > kMaxTlsBody)
            return reject(request, 413, "{\"error\":\"TLS payload must be 1..8192 bytes\"}");
        std::string body;
        if (readBody(request, body) != 200) {
            sendJson(request, 400, "{\"error\":\"incomplete or invalid body\"}");
            return ESP_FAIL;
        }
        JsonDocument document;
        if (deserializeJson(document, body) || !document["cert"].is<const char*>() ||
            !document["key"].is<const char*>()) {
            return sendJson(request, 400, "{\"error\":\"expected {\\\"cert\\\":...,\\\"key\\\":...,\\\"ca\\\":...}\"}");
        }
        const std::string cert = document["cert"].as<const char*>();
        const std::string key = document["key"].as<const char*>();
        const std::string ca = document["ca"].is<const char*>() ? document["ca"].as<const char*>() : "";
        std::string error;
        if (!web::storeTlsIdentity(cert, key, ca, error))
            return sendJson(request, 400, errorJson(error));
        return sendJson(request, 200, "{\"ok\":true,\"message\":\"TLS certificate stored; restart to apply\"}");
    }

    static esp_err_t apiGet(httpd_req_t* request) {
        ApiExchange& api = of(request).portal.api_;
        const std::string path = pathOf(request);
        if (path == "/api/status") return sendJson(request, 200, api.snapshot(ApiExchange::Snapshot::Status));
        if (path == "/api/scan/results") return sendJson(request, 200, api.snapshot(ApiExchange::Snapshot::Scan));
        if (path == "/api/wifi-scan/results")
            return sendJson(request, 200, api.snapshot(ApiExchange::Snapshot::WifiScan));
        if (path == "/api/config") return sendJson(request, 200, api.snapshot(ApiExchange::Snapshot::Config));
        if (path == "/api/firmware") return sendJson(request, 200, of(request).portal.firmware_.statusJson());
        if (path == "/api/result") {
            char query[64] = {};
            char id[16] = {};
            const bool found = httpd_req_get_url_query_str(request, query, sizeof(query)) == ESP_OK &&
                               httpd_query_key_value(query, "id", id, sizeof(id)) == ESP_OK;
            const ApiResponse response =
                api.result(found ? static_cast<std::uint32_t>(std::strtoul(id, nullptr, 10)) : 0);
            return sendJson(request, response.status, response.body);
        }
        return notFound(request, HTTPD_404_NOT_FOUND);
    }

    static esp_err_t apiPost(httpd_req_t* request) {
        WebPortal& portal = of(request).portal;
        const std::string name = pathOf(request).substr(std::strlen("/api/"));
        if (name == "firmware/upload") return firmwareUpload(request, portal.firmware_);
        if (name == "tls-cert") return tlsCertUpload(request);
        bool known = false;
        for (const char* endpoint : kPostEndpoints) known = known || name == endpoint;
        if (!known) return reject(request, 404, "{\"error\":\"not found\"}");

        std::string contentType;
        std::string origin;
        header(request, "Content-Type", contentType);
        const bool hasOrigin = header(request, "Origin", origin);
        const int policy = web::postRequestStatus(contentType, hasOrigin, origin, staIp(), apIp(),
                                                  hasHeader(request, "Transfer-Encoding"), secureWeb);
        if (policy != 200) {
            return reject(request, policy, policy == 415 ? "{\"error\":\"Content-Type must be application/json\"}" :
                policy == 403 ? "{\"error\":\"foreign origin\"}" : "{\"error\":\"chunked bodies not supported\"}");
        }
        if (request->content_len > ApiExchange::kMaxBodySize)
            return reject(request, 413, "{\"error\":\"request body too large\"}");
        std::string body;
        if (readBody(request, body) != 200) {
            sendJson(request, 400, "{\"error\":\"incomplete or invalid body\"}");
            return ESP_FAIL;  // the rest of the body is unknown; do not reuse the connection
        }
        if (name == "wifi-scan") {  // handled by the Wi-Fi manager, not BridgeController
            portal.wifiScanRequested_ = true;
            return sendJson(request, 202, "{\"scanning\":true}");
        }
        if (name == "firmware/check" || name == "firmware/install") {  // run by FirmwareOta on its own task
            std::string error;
            const int status = name == "firmware/check" ? portal.firmware_.startCheck(error)
                                                         : portal.firmware_.startOnlineInstall(error);
            return sendJson(request, status, status == 202 ? portal.firmware_.statusJson() : errorJson(error));
        }
        const ApiResponse response = portal.api_.submit(name, body);
        return sendJson(request, response.status, response.body);
    }

    // Raw firmware image (application/octet-stream) streamed into the inactive OTA slot.
    static esp_err_t firmwareUpload(httpd_req_t* request, FirmwareOta& firmware) {
        std::string contentType;
        std::string origin;
        header(request, "Content-Type", contentType);
        const bool hasOrigin = header(request, "Origin", origin);
        const std::size_t total = request->content_len;
        const int policy = web::uploadRequestStatus(contentType, hasOrigin, origin, staIp(), apIp(),
                                                    hasHeader(request, "Transfer-Encoding"), total,
                                                    firmware.maxImageSize(), secureWeb);
        if (policy != 200) {
            return reject(request, policy,
                policy == 415 ? "{\"error\":\"Content-Type must be application/octet-stream\"}" :
                policy == 403 ? "{\"error\":\"foreign origin\"}" :
                policy == 413 ? "{\"error\":\"image larger than the update slot\"}" :
                "{\"error\":\"firmware image (Content-Length) required\"}");
        }
        std::string error;
        int status = firmware.beginUpload(total, error);
        if (status != 200) return reject(request, status, errorJson(error).c_str());
        std::unique_ptr<std::uint8_t[]> buffer(new (std::nothrow) std::uint8_t[kUploadChunk]);
        if (!buffer) {
            firmware.abortUpload("not enough memory for the upload");
            return reject(request, 500, "{\"error\":\"not enough memory for the upload\"}");
        }
        std::size_t received = 0;
        int retries = 0;
        while (received < total) {
            const int got = httpd_req_recv(request, reinterpret_cast<char*>(buffer.get()),
                                           std::min(kUploadChunk, total - received));
            if (got == HTTPD_SOCK_ERR_TIMEOUT && ++retries <= kUploadRecvRetries) continue;
            if (got <= 0) {
                firmware.abortUpload("upload interrupted");
                return ESP_FAIL;  // the connection is unusable; nobody waits for an answer
            }
            retries = 0;
            if (!firmware.writeUpload(buffer.get(), static_cast<std::size_t>(got), error)) {
                firmware.abortUpload(error);
                sendJson(request, 500, errorJson(error));
                return ESP_FAIL;  // the rest of the body is not read
            }
            received += static_cast<std::size_t>(got);
        }
        status = firmware.finishUpload(error);
        return sendJson(request, status, status == 200 ? firmware.statusJson() : errorJson(error));
    }

    // Server-to-client telemetry on wss://<host>/ws (ws:// with HTTPS off). Clients only listen; requests go through the REST API.
    static esp_err_t socket(httpd_req_t* request) {
        if (request->method == HTTP_GET) {  // called right after the handshake
            std::string origin;
            if (header(request, "Origin", origin) && !web::trustedOrigin(origin, staIp(), apIp(), secureWeb))
                return ESP_FAIL;  // closes the socket before anything is sent
            const std::string status = of(request).portal.api_.snapshot(ApiExchange::Snapshot::Status);
            httpd_ws_frame_t frame{};
            frame.final = true;
            frame.type = HTTPD_WS_TYPE_TEXT;
            frame.payload = reinterpret_cast<std::uint8_t*>(const_cast<char*>(status.data()));
            frame.len = status.size();
            return httpd_ws_send_frame(request, &frame);
        }
        httpd_ws_frame_t frame{};
        if (httpd_ws_recv_frame(request, &frame, 0) != ESP_OK || frame.len > kMaxSocketFrame) return ESP_FAIL;
        std::uint8_t ignored[kMaxSocketFrame];
        frame.payload = ignored;
        return frame.len ? httpd_ws_recv_frame(request, &frame, frame.len) : ESP_OK;
    }

    // Runs on the server task, so TLS sessions are never written concurrently.
    static void sendBroadcast(void* argument) {
        std::unique_ptr<Broadcast> job(static_cast<Broadcast*>(argument));
        httpd_handle_t server = job->impl->server;
        std::array<int, kMaxClientSockets> fds{};
        std::size_t count = fds.size();
        if (httpd_get_client_list(server, &count, fds.data()) == ESP_OK) {
            httpd_ws_frame_t frame{};
            frame.final = true;
            frame.type = HTTPD_WS_TYPE_TEXT;
            frame.payload = reinterpret_cast<std::uint8_t*>(&job->message[0]);
            frame.len = job->message.size();
            for (std::size_t i = 0; i < count; ++i) {
                if (httpd_ws_get_fd_info(server, fds[i]) != HTTPD_WS_CLIENT_WEBSOCKET) continue;
                if (httpd_ws_send_frame_async(server, fds[i], &frame) == ESP_OK)
                    httpd_sess_update_lru_counter(server, fds[i]);  // listeners never send; keep them off the LRU purge
                else
                    httpd_sess_trigger_close(server, fds[i]);
            }
        }
        job->impl->sending = false;
    }

    bool broadcast(const std::string& message) {
        if (!server) return false;
        std::array<int, kMaxClientSockets> fds{};
        std::size_t count = fds.size();
        if (httpd_get_client_list(server, &count, fds.data()) != ESP_OK) return false;
        std::size_t listeners = 0;
        for (std::size_t i = 0; i < count; ++i) listeners += httpd_ws_get_fd_info(server, fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET;
        // One broadcast in flight at a time; slow clients make the loop skip updates instead of queueing them.
        if (!web::canBroadcast(listeners, !sending)) return false;
        auto* job = new (std::nothrow) Broadcast{this, message};
        if (!job) return false;
        sending = true;
        if (httpd_queue_work(server, sendBroadcast, job) != ESP_OK) {
            delete job;
            sending = false;
            return false;
        }
        return true;
    }

    void registerHandlers() {
        const httpd_uri_t handlers[] = {
            {"/", HTTP_GET, index, this, false, false, nullptr},
            {"/icon-180.png", HTTP_GET, serveIcon, this, false, false, nullptr},
            {"/manifest.webmanifest", HTTP_GET, serveManifest, this, false, false, nullptr},
            {"/ca.crt", HTTP_GET, serveCaCert, this, false, false, nullptr},
            {"/ws", HTTP_GET, socket, this, true, false, nullptr},
            {"/api/*", HTTP_GET, apiGet, this, false, false, nullptr},
            {"/api/*", HTTP_POST, apiPost, this, false, false, nullptr},
#ifdef DEBUG_WEB
            {"/debug/log", HTTP_GET, debugLog, this, false, false, nullptr},
            {"/debug/logging", HTTP_POST, debugLogging, this, false, false, nullptr},
#endif
        };
        for (const httpd_uri_t& handler : handlers) httpd_register_uri_handler(server, &handler);
        httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, notFound);
    }

    bool startHttps() {
        if (!web::loadOrCreateTlsIdentity(std::string(kHostname) + ".local", {192, 168, 4, 1}, tls)) return false;
        httpd_ssl_config_t config = HTTPD_SSL_CONFIG_DEFAULT();
        config.cacert_pem = reinterpret_cast<const std::uint8_t*>(tls.certificatePem.c_str());
        config.cacert_len = tls.certificatePem.size() + 1;
        config.prvtkey_pem = reinterpret_cast<const std::uint8_t*>(tls.privateKeyPem.c_str());
        config.prvtkey_len = tls.privateKeyPem.size() + 1;
        config.port_secure = kHttpsPort;
        config.httpd.ctrl_port = kHttpsCtrlPort;
        config.httpd.max_open_sockets = kMaxHttpsSockets;
        config.httpd.max_uri_handlers = 14;
        config.httpd.lru_purge_enable = true;
        config.httpd.uri_match_fn = httpd_uri_match_wildcard;
        if (httpd_ssl_start(&server, &config) != ESP_OK) {
            server = nullptr;
            return false;
        }
        registerHandlers();
        return true;
    }

    bool startHttpRedirect() {
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = kHttpPort;
        config.ctrl_port = kHttpCtrlPort;
        config.max_open_sockets = kMaxRedirectSockets;
        config.max_uri_handlers = 8;
        config.lru_purge_enable = true;
        config.uri_match_fn = httpd_uri_match_wildcard;
        if (httpd_start(&redirect, &config) != ESP_OK) {
            redirect = nullptr;
            return false;
        }
        // Serve /ca.crt over plain HTTP before the catch-all HTTPS redirect so iPhones
        // can download and trust the local CA before visiting https://smartfitness.local/.
        const httpd_uri_t handlers[] = {
            {"/ca.crt", HTTP_GET, serveCaCert, this, false, false, nullptr},
            {"/*", HTTP_GET, redirectToHttps, this, false, false, nullptr},
            {"/*", HTTP_HEAD, redirectToHttps, this, false, false, nullptr},
        };
        for (const httpd_uri_t& handler : handlers) httpd_register_uri_handler(redirect, &handler);
        return true;
    }

    // HTTPS off: the same UI/API/WebSocket over plain HTTP on port 80.
    bool startHttp() {
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = kHttpPort;
        config.ctrl_port = kHttpCtrlPort;
        config.max_open_sockets = kMaxPlainSockets;
        config.max_uri_handlers = 14;
        config.stack_size = 8192;  // firmware uploads validate the image on this task
        config.lru_purge_enable = true;
        config.uri_match_fn = httpd_uri_match_wildcard;
        if (httpd_start(&server, &config) != ESP_OK) {
            server = nullptr;
            return false;
        }
        registerHandlers();
        for (const char* probe : {"/generate_204", "/hotspot-detect.html", "/connecttest.txt", "/ncsi.txt"}) {
            const httpd_uri_t handler{probe, HTTP_GET, redirectToPortal, this, false, false, nullptr};
            httpd_register_uri_handler(server, &handler);
        }
        return true;
    }
};

WebPortal::WebPortal(BridgeController& ui, ApiExchange& api) : ui_(ui), api_(api) {}

void WebPortal::begin(const std::string& ssid, const std::string& password, const std::string& apPassword,
                      bool https) {
    if (started_) return;
    started_ = true;
    https_ = https;
    secureWeb = https;
    impl_ = new Impl(*this);
    ssid_ = ssid;
    password_ = password;
    apPassword_ = apPassword;
    WiFi.onEvent([this](WiFiEvent_t event, WiFiEventInfo_t info) {
        if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) stationGotIp_ = true;
        if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
            stationDisconnectReason_ = info.wifi_sta_disconnected.reason;
            stationDisconnected_ = true;
        }
    });

    std::array<std::uint8_t, 6> mac{};
    WiFi.macAddress(mac.data());
    apSsid_ = softApSsid(mac);
    WiFi.persistent(false);  // credentials live in the bridge configuration (NVS), not the Wi-Fi driver
    WiFi.setHostname(kHostname);
    // Modem sleep must stay enabled while Bluetooth is active (coexistence).
    WiFi.setSleep(true);
    applyMode(policy_.begin(!ssid_.empty(), millis()));
    api_.publish(ApiExchange::Snapshot::WifiScan, web::wifiScanJson(wifiScan_));

    useTlsPsram();  // HTTPS server sessions and the firmware update's HTTPS client
    if (https_ && !impl_->startHttps()) {
        // Keep the web interface reachable (e.g. to switch HTTPS off) rather than losing it.
        DBG_SERIAL.println("[Web] HTTPS server start failed; falling back to plain HTTP");
        https_ = false;
        secureWeb = false;
    }
    if (https_) {
        if (!impl_->startHttpRedirect()) DBG_SERIAL.println("[Web] HTTP redirect server start failed");
    } else if (!impl_->startHttp()) {
        DBG_SERIAL.println("[Web] HTTP server start failed; web UI unavailable");
    }

    firmware_.begin();
    impl_->mdnsRunning = MDNS.begin(kHostname);
    if (impl_->mdnsRunning) {
        if (https_) MDNS.addService("https", "tcp", kHttpsPort);
        else MDNS.addService("http", "tcp", kHttpPort);
    }
    DBG_SERIAL.printf("[Web] %s%s.local/ (or the address shown above)%s\n", https_ ? "https://" : "http://", kHostname,
                  https_ ? "; self-signed certificate" : "; HTTPS is off");
    logMemory("web started");
}

void WebPortal::applyMode(WifiMode mode) {
    const WifiMode previous = applied_;
    const bool wantAp = mode == WifiMode::Ap || mode == WifiMode::ApSta;
    const bool wantSta = mode == WifiMode::Sta || mode == WifiMode::ApSta;
    WiFi.mode(wantAp && wantSta ? WIFI_AP_STA : wantAp ? WIFI_AP : WIFI_STA);
    if (wantAp) {
        if (!WiFi.softAP(apSsid_.c_str(), apPassword_.c_str())) {
            DBG_SERIAL.println("[WiFi] access point start failed; retrying with default password");
            apPassword_ = BridgeConfig{}.apPassword;
            if (!WiFi.softAP(apSsid_.c_str(), apPassword_.c_str()))
                DBG_SERIAL.println("[WiFi] access point retry failed");
        }
        if (impl_ && !impl_->dnsRunning) {
            impl_->dnsRunning = impl_->startDns();
            if (!impl_->dnsRunning) DBG_SERIAL.println("[WiFi] captive DNS start failed");
        }
        DBG_SERIAL.printf("[WiFi] access point \"%s\" (password configured) at %s%s/\n", apSsid_.c_str(),
                      https_ ? "https://" : "http://", WiFi.softAPIP().toString().c_str());
    } else if (impl_ && impl_->dnsRunning) {
        impl_->stopDns();
        impl_->dnsRunning = false;
    }
    applied_ = mode;
    if (mode != previous)
        DBG_SERIAL.printf("[WiFi] mode changed: %s\n", wifiModeName(mode));
    if (wantSta && !wifiScan_.scanning()) beginStation();
}

void WebPortal::beginStation() {
    if (WiFi.status() == WL_CONNECTED) return;
    WiFi.begin(ssid_.c_str(), password_.empty() ? nullptr : password_.c_str());
    WiFi.setAutoReconnect(true);
    DBG_SERIAL.printf("[WiFi] connecting to \"%s\"\n", ssid_.c_str());
}

void WebPortal::updateWifiScan(std::uint32_t now) {
    const bool connected = WiFi.status() == WL_CONNECTED;
    const unsigned apStations = applied_ != WifiMode::Sta ? WiFi.softAPgetStationNum() : 0;
    if (wifiScanRequested_.exchange(false) &&
        wifiScan_.start(now, WifiScan::singlePassFor(connected, apStations))) {
        // A station that is still connecting blocks scans; resume it afterwards.
        if (applied_ != WifiMode::Ap && !connected) WiFi.disconnect();
        WiFi.scanDelete();
        // Switch the station interface on first and let it start before the first pass.
        if (applied_ == WifiMode::Ap) WiFi.enableSTA(true);
        lastWifiScanAttemptMs_ = now;
        impl_->wifiScanPending = false;
        api_.publish(ApiExchange::Snapshot::WifiScan, web::wifiScanJson(wifiScan_));
        DBG_SERIAL.println("[WiFi] network scan started");
    }
    if (!wifiScan_.scanning()) return;
    const std::int16_t found = WiFi.scanComplete();
    if (found == WIFI_SCAN_RUNNING) return;
    if (found > 0) {
        for (std::int16_t index = 0; index < found; ++index)
            wifiScan_.add({WiFi.SSID(index).c_str(), static_cast<int>(WiFi.RSSI(index)),
                           WiFi.encryptionType(index) != WIFI_AUTH_OPEN});
        api_.publish(ApiExchange::Snapshot::WifiScan, web::wifiScanJson(wifiScan_));
    }
    if (found >= 0) {
        WiFi.scanDelete();
        wifiChannelScanPending_ = false;
        lastWifiScanAttemptMs_ = now;  // stay on the home channel for kWifiScanRetryMs
        if (wifiScan_.channelCompleted(static_cast<unsigned>(found)))
            DBG_SERIAL.printf("[WiFi] scan sweep: %u access point(s)\n", wifiScan_.lastSweepFound());
    } else if (wifiChannelScanPending_) {
        wifiChannelScanPending_ = false;  // retried below
        DBG_SERIAL.printf("[WiFi] scan of channel %u failed\n", static_cast<unsigned>(wifiScan_.channel()));
    }
    if (wifiScan_.windowOpen(now)) {
        if (now - lastWifiScanAttemptMs_ >= kWifiScanRetryMs) {
            lastWifiScanAttemptMs_ = now;
            wifiChannelScanPending_ =
                WiFi.scanNetworks(true, false, false, kWifiScanChannelMs, wifiScan_.channel()) == WIFI_SCAN_RUNNING;
        }
        return;
    }
    wifiScan_.finish();
    if (applied_ == WifiMode::Ap) WiFi.enableSTA(false);  // scanning switched the station interface on
    else beginStation();
    impl_->wifiScanJson = web::wifiScanJson(wifiScan_);
    api_.publish(ApiExchange::Snapshot::WifiScan, impl_->wifiScanJson);
    impl_->wifiScanPending = true;  // also pushed over the WebSocket in case polls stall
    DBG_SERIAL.printf("[WiFi] network scan finished: %u network(s)\n", static_cast<unsigned>(wifiScan_.networks().size()));
    logMemory("after Wi-Fi scan");
}

void WebPortal::processDns() {
    Impl& impl = *impl_;
    web::CaptiveDns& captive = impl.captiveDns;
    captive.hostname = kHostname;
    const IPAddress ip = WiFi.softAPIP();
    captive.address = {ip[0], ip[1], ip[2], ip[3]};
    captive.answerAll = !https_;
    std::uint8_t query[kMaxDnsQuery + 1];
    for (int packet = 0; packet < kDnsPacketsPerLoop; ++packet) {
        sockaddr_in from{};
        socklen_t fromLength = sizeof(from);
        const int length = recvfrom(impl.dnsSocket, query, sizeof(query), MSG_DONTWAIT,
                                    reinterpret_cast<sockaddr*>(&from), &fromLength);
        if (length <= 0) break;
        if (static_cast<std::size_t>(length) > kMaxDnsQuery) continue;  // oversized (possibly truncated)
        if (!captive.reply(query, static_cast<std::size_t>(length), impl.dnsReply)) continue;
        if (sendto(impl.dnsSocket, impl.dnsReply.data(), impl.dnsReply.size(), MSG_DONTWAIT,
                   reinterpret_cast<sockaddr*>(&from), fromLength) < 0) {
            ++impl.dnsDropped;
            impl.dnsLastErrno = errno;
        }
    }
    const std::uint32_t now = millis();
    if (impl.dnsDropped && now - impl.lastDnsDropLogMs >= kDnsDropLogMs) {
        impl.lastDnsDropLogMs = now;
        DBG_SERIAL.printf("[DNS] %u repl%s dropped (errno %d%s)\n", impl.dnsDropped, impl.dnsDropped == 1 ? "y" : "ies",
                          impl.dnsLastErrno, impl.dnsLastErrno == ENOMEM ? ": Wi-Fi TX buffers full" : "");
        impl.dnsDropped = 0;
        logMemory("DNS replies dropped");
    }
}

NetworkStatus WebPortal::networkStatus() const {
    NetworkStatus status;
    status.mode = wifiModeName(applied_);
    status.hostname = std::string(kHostname) + ".local";
    if (WiFi.status() == WL_CONNECTED) {
        status.ssid = ssid_;
        status.ip = WiFi.localIP().toString().c_str();
    } else if (applied_ != WifiMode::Sta) {
        status.ssid = apSsid_;
        status.ip = WiFi.softAPIP().toString().c_str();
    } else {
        status.ssid = ssid_;
    }
    if (applied_ != WifiMode::Sta) status.stations = WiFi.softAPgetStationNum();
    return status;
}

void WebPortal::publish(std::uint32_t now) {
    const std::uint32_t statusInterval = wifiScan_.scanning() ? kScanStatusIntervalMs : kStatusIntervalMs;
    if (now - lastStatusMs_ >= statusInterval) {
        lastStatusMs_ = now;
        const std::string status = web::statusJson(ui_.statusView(), networkStatus());
        api_.publish(ApiExchange::Snapshot::Status, status);
        impl_->broadcast(status);
    }
    if (now - lastScanMs_ >= kScanIntervalMs) {
        lastScanMs_ = now;
        std::string scan = web::scanResultsJson(ui_.scanView());
        if (scan != lastScanJson_) {
            api_.publish(ApiExchange::Snapshot::Scan, scan);
            lastScanJson_ = std::move(scan);
            impl_->scanPending = true;
        }
        std::string config = web::configJson(ui_.configView());
        if (config != lastConfigJson_) {
            api_.publish(ApiExchange::Snapshot::Config, config);
            lastConfigJson_ = std::move(config);
            impl_->configPending = true;
        }
    }
    if (impl_->scanPending && impl_->broadcast(lastScanJson_)) impl_->scanPending = false;
    if (impl_->configPending && impl_->broadcast(lastConfigJson_)) impl_->configPending = false;
    if (impl_->wifiScanPending && impl_->broadcast(impl_->wifiScanJson)) impl_->wifiScanPending = false;
}

void WebPortal::loop() {
    if (!started_) return;
    const std::uint32_t now = millis();
    if (stationGotIp_.exchange(false))
        DBG_SERIAL.printf("[WiFi] station connected: %s\n", WiFi.localIP().toString().c_str());
    if (stationDisconnected_.exchange(false))
        DBG_SERIAL.printf("[WiFi] station disconnected (reason=%d)\n", stationDisconnectReason_.exchange(-1));
    firmware_.loop(now, impl_->server != nullptr);
    if (ui_.restartRequested()) firmware_.confirm();  // the user reached the UI: the image works
    if (firmware_.takeRestartRequest()) {
        Command restart;
        restart.type = CommandType::Restart;
        ui_.execute(restart);
    }
    for (const std::string& message : api_.process(ui_)) {
        impl_->broadcast(message);  // Results remain available through GET /api/result if congested.
        lastStatusMs_ = now - kStatusIntervalMs;  // push the effect right away
        lastScanMs_ = now - kScanIntervalMs;
    }
    publish(now);
#ifdef DEBUG_WEB
    if (!wifiScan_.scanning()) impl_->publishDebug();  // the log catches up after the scan
#endif
    updateWifiScan(now);
    if (impl_->dnsRunning) processDns();
    if (now - lastPolicyMs_ >= kPolicyIntervalMs) {
        lastPolicyMs_ = now;
        const int stations = applied_ != WifiMode::Sta ? WiFi.softAPgetStationNum() : 0;
        if (stations != lastApStationCount_) {
            lastApStationCount_ = stations;
            DBG_SERIAL.printf("[WiFi] SoftAP clients: %d\n", stations);
        }
        const WifiMode mode = policy_.update(WiFi.status() == WL_CONNECTED, stations, now);
        if (mode != applied_) applyMode(mode);
    }
}

#endif  // ARDUINO
