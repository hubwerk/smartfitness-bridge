#pragma once

// Wi-Fi + HTTPS/WebSocket front end (firmware only).
//  * Wi-Fi: SoftAP "SmartFitness-XXXX" (WPA2) with captive portal when no
//    credentials are stored, station mode otherwise with AP fallback
//    (WifiPolicy). mDNS "smartfitness.local".
//  * HTTPS (setting "https", default on): ESP-IDF esp_https_server on port
//    443 with the device's self-signed, never-expiring certificate
//    (tls_cert.h) serves the UI, REST API and wss://.../ws; port 80 only
//    redirects to HTTPS (captive portal included). If HTTPS is off, or the
//    certificate/TLS server cannot start, the same handlers run over plain
//    HTTP on port 80 (ws://.../ws).
//  * Handlers run on the HTTPS server task and only read snapshots or
//    enqueue requests in ApiExchange; the main loop executes them through
//    BridgeController and publishes fresh snapshots via loop(). WebSocket
//    broadcasts are queued onto the server task (httpd_queue_work).
//  * Wi-Fi network scan (POST /api/wifi-scan): the main loop runs async scan
//    sweeps for WifiScan::kDurationMs (a single sweep while the station is
//    connected or the access point has clients) and publishes the merged
//    networks. Each async scan covers one channel with a short dwell, so the
//    access point stays reachable between them.
//  * Firmware (GET /api/firmware, POST /api/firmware/check|install|upload):
//    A/B over-the-air updates through FirmwareOta (firmware_ota.h).

#ifdef ARDUINO

#include <atomic>
#include <cstdint>
#include <string>

#include "web_api.h"
#include "bridge_controller.h"
#include "firmware_ota.h"
#include "web_json.h"
#include "wifi_policy.h"

class WebPortal {
public:
    static constexpr const char* kHostname = "smartfitness";
    static constexpr std::uint16_t kHttpsPort = 443;
    static constexpr std::uint16_t kHttpPort = 80;  // redirects to HTTPS
    static constexpr std::uint32_t kStatusIntervalMs = 250;  // WebSocket push <= 4 Hz
    static constexpr std::uint32_t kScanIntervalMs = 1000;
    // Time on the home channel between two channel scans (and before retrying a failed one).
    static constexpr std::uint32_t kWifiScanRetryMs = 250;
    // Off-channel time per scanned channel. Arduino-ESP32 also derives the scan
    // timeout from it (20x, i.e. 2 s): far too short for an all-channel scan,
    // which then gets reported as failed and aborted by the next start.
    static constexpr std::uint32_t kWifiScanChannelMs = 100;

    WebPortal(BridgeController& ui, ApiExchange& api);
    // Starts Wi-Fi and the server; credentials come from the configuration.
    void begin(const std::string& ssid, const std::string& password, const std::string& apPassword, bool https);
    // Main loop: run queued API jobs, publish snapshots, Wi-Fi policy, DNS.
    void loop();

private:
    struct Impl;
    void applyMode(WifiMode mode);
    void publish(std::uint32_t now);
    NetworkStatus networkStatus() const;
    void beginStation();
    void updateWifiScan(std::uint32_t now);
    void processDns();

    BridgeController& ui_;
    ApiExchange& api_;
    FirmwareOta firmware_;
    Impl* impl_ = nullptr;
    WifiPolicy policy_;
    WifiMode applied_ = WifiMode::Ap;
    bool started_ = false;
    bool https_ = true;  // scheme actually served
    std::string ssid_;
    std::string password_;
    std::string apSsid_;
    std::string apPassword_;
    std::uint32_t lastStatusMs_ = 0;
    std::uint32_t lastScanMs_ = 0;
    std::uint32_t lastPolicyMs_ = 0;
    std::string lastScanJson_;
    std::string lastConfigJson_;
    std::atomic<bool> wifiScanRequested_{false};
    std::atomic<bool> stationGotIp_{false};
    std::atomic<bool> stationDisconnected_{false};
    std::atomic<int> stationDisconnectReason_{-1};
    WifiScan wifiScan_;
    std::uint32_t lastWifiScanAttemptMs_ = 0;
    bool wifiChannelScanPending_ = false;
    int lastApStationCount_ = -1;
};

#endif  // ARDUINO
