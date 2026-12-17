#ifdef ARDUINO

#include "firmware_ota.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_https_ota.h>
#include <esp_image_format.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>

#include "bridge_controller.h"
#include "debug_serial.h"
#include "github_root_ca.h"

namespace fw = web::firmware;

// Arduino-ESP32 marks a PENDING_VERIFY image valid during startup unless this
// returns true; FirmwareOta confirms it once the bridge is healthy instead.
extern "C" bool verifyRollbackLater() { return true; }

// Identifies web firmware images (see firmware_update.h); logged at startup so it is linked.
extern "C" const char kSfbFirmwareMarker[] = "SFB-FW|web|" SMARTFITNESS_VERSION;

namespace {
constexpr int kBootButtonPin = 0;  // DevKitC-1 BOOT button (strapping pin, pulled up)
constexpr std::uint32_t kTaskStack = 12 * 1024;
constexpr std::size_t kMaxReleaseJson = 512 * 1024;
constexpr std::size_t kChunk = 4096;
constexpr int kHttpTimeoutMs = 20000;

#ifdef DEBUG_WEB
constexpr bool kDebugBuild = true;
#else
constexpr bool kDebugBuild = false;
#endif

const char* imageStateName(esp_ota_img_states_t state) {
    switch (state) {
        case ESP_OTA_IMG_NEW: return "new";
        case ESP_OTA_IMG_PENDING_VERIFY: return "pending-verify";
        case ESP_OTA_IMG_VALID: return "valid";
        case ESP_OTA_IMG_INVALID: return "invalid";
        case ESP_OTA_IMG_ABORTED: return "aborted";
        default: return "undefined";
    }
}

bool runningPendingVerify() {
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

// Length of a valid application image in the partition (0: none or corrupt).
std::uint32_t imageLength(const esp_partition_t* partition) {
    if (!partition) return 0;
    const esp_partition_pos_t position{partition->address, partition->size};
    esp_image_metadata_t metadata{};
    return esp_image_get_metadata(&position, &metadata) == ESP_OK ? metadata.image_len : 0;
}

bool scanPartition(const esp_partition_t* partition, std::size_t length, fw::MarkerScanner& scanner) {
    auto* buffer = static_cast<std::uint8_t*>(heap_caps_malloc(kChunk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!buffer) return false;
    bool ok = true;
    for (std::size_t offset = 0; offset < length && !scanner.found(); offset += kChunk) {
        const std::size_t size = std::min(kChunk, length - offset);
        if (esp_partition_read(partition, offset, buffer, size) != ESP_OK) {
            ok = false;
            break;
        }
        scanner.feed(buffer, size);
    }
    heap_caps_free(buffer);
    return ok;
}

esp_timer_handle_t rollbackTimer = nullptr;

// Last resort if the new image never becomes healthy (e.g. hangs without resetting).
void rollbackDeadline(void*) {
    if (!runningPendingVerify()) return;
    DBG_SERIAL.println("[OTA] firmware not confirmed in time; rolling back");
    esp_ota_mark_app_invalid_rollback_and_reboot();
}

bool bootButtonPressed() { return digitalRead(kBootButtonPin) == LOW; }

void switchBootPartition() {
    const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
    if (!other || !imageLength(other)) {
        DBG_SERIAL.println("[OTA] boot button: the other slot holds no valid firmware");
        return;
    }
    // Validates the image again; the switched-to firmware boots on probation (rollback protected).
    const esp_err_t err = esp_ota_set_boot_partition(other);
    if (err != ESP_OK) {
        DBG_SERIAL.printf("[OTA] boot button: switching to %s failed: %s\n", other->label, esp_err_to_name(err));
        return;
    }
    DBG_SERIAL.printf("[OTA] boot button: switching to %s; release BOOT to restart\n", other->label);
    while (bootButtonPressed()) delay(10);
    delay(200);
    ESP.restart();
}

std::string httpError(const char* what, esp_err_t err) { return std::string(what) + ": " + esp_err_to_name(err); }
}  // namespace

void FirmwareOta::earlyBegin() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    esp_ota_get_state_partition(running, &state);
    DBG_SERIAL.printf("[OTA] %s running from %s (%s)\n", kSfbFirmwareMarker + std::strlen(fw::kMarkerPrefix),
                      running ? running->label : "?", imageStateName(state));

    pinMode(kBootButtonPin, INPUT_PULLUP);
    const std::uint32_t windowEnd = millis() + kBootWindowMs;
    while (!bootButtonPressed() && static_cast<std::int32_t>(millis() - windowEnd) < 0) delay(10);
    if (bootButtonPressed()) {
        DBG_SERIAL.println("[OTA] BOOT pressed: keep holding to switch the firmware slot");
        const std::uint32_t start = millis();
        while (bootButtonPressed() && millis() - start < kBootHoldMs) delay(10);
        if (bootButtonPressed()) switchBootPartition();
        else DBG_SERIAL.println("[OTA] BOOT released early; slot unchanged");
    }

    if (state == ESP_OTA_IMG_PENDING_VERIFY) {
        const esp_timer_create_args_t args{rollbackDeadline, nullptr, ESP_TIMER_TASK, "ota-rollback", false};
        if (esp_timer_create(&args, &rollbackTimer) == ESP_OK)
            esp_timer_start_once(rollbackTimer, static_cast<std::uint64_t>(kRollbackDeadlineMs) * 1000);
        DBG_SERIAL.printf("[OTA] new firmware on probation: confirmed after %u s of healthy operation\n",
                          static_cast<unsigned>(kHealthyAfterMs / 1000));
    }
}

void FirmwareOta::begin() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        view_.version = SMARTFITNESS_VERSION;
        view_.debug = kDebugBuild;
    }
    std::string error;
    if (!claim(error) || !spawn(inspectTask, "fw-inspect", error)) DBG_SERIAL.printf("[OTA] %s\n", error.c_str());
}

void FirmwareOta::loop(std::uint32_t now, bool serverRunning) {
    if (serverRunning && now >= kHealthyAfterMs && !healthChecked_) {
        healthChecked_ = true;
        confirm();
    }
}

void FirmwareOta::confirm() {
    // After esp_ota_set_boot_partition the active otadata entry is the staged image:
    // marking it valid here would disable its rollback protection.
    if (staged_ || !runningPendingVerify()) return;
    const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        if (rollbackTimer) esp_timer_stop(rollbackTimer);
        DBG_SERIAL.println("[OTA] firmware confirmed; rollback cancelled");
    } else {
        DBG_SERIAL.printf("[OTA] confirming firmware failed: %s\n", esp_err_to_name(err));
    }
}

std::string FirmwareOta::statusJson() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
    fw::FirmwareView view;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        view = view_;
        view.other.version = otherVersion_;
        view.other.variant = otherVariant_;
        view.other.bootable = otherBootable_;
    }
    esp_ota_img_states_t state;
    view.running.label = running ? running->label : "";
    view.running.state = running && esp_ota_get_state_partition(running, &state) == ESP_OK ? imageStateName(state) : "undefined";
    view.running.version = SMARTFITNESS_VERSION;
    view.running.variant = fw::kVariant;
    view.running.bootable = true;
    view.other.label = other ? other->label : "";
    const bool otherState = other && esp_ota_get_state_partition(other, &state) == ESP_OK;
    view.other.state = otherState ? imageStateName(state) : "unused";
    view.rolledBack = otherState && (state == ESP_OTA_IMG_ABORTED || state == ESP_OTA_IMG_INVALID);
    view.pendingVerify = !staged_ && view.running.state == "pending-verify";
    const std::uint32_t now = millis();
    view.verifyRemainingMs = now < kHealthyAfterMs ? kHealthyAfterMs - now : 0;
    return fw::firmwareJson(view);
}

bool FirmwareOta::claim(std::string& error) {
    if (!busy_.exchange(true)) return true;
    error = staged_ ? "an update is installed; the bridge is restarting" : "another firmware operation is running";
    return false;
}

bool FirmwareOta::spawn(void (*task)(void*), const char* name, std::string& error) {
    if (xTaskCreate(task, name, kTaskStack, this, 1, nullptr) != pdPASS) {
        busy_ = false;
        error = "not enough memory to start the firmware task";
        return false;
    }
    return true;
}

void FirmwareOta::inspectTask(void* argument) {
    auto* self = static_cast<FirmwareOta*>(argument);
    self->inspectOtherSlot();
    self->busy_ = false;
    vTaskDelete(nullptr);
}

void FirmwareOta::inspectOtherSlot() {
    const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
    const std::uint32_t length = imageLength(other);
    fw::MarkerScanner scanner;
    if (length) scanPartition(other, length, scanner);
    std::lock_guard<std::mutex> lock(mutex_);
    otherBootable_ = length > 0;
    otherVersion_ = scanner.found() ? scanner.version() : "";
    otherVariant_ = scanner.found() ? scanner.variant() : "";
}

int FirmwareOta::startCheck(std::string& error) {
    if (WiFi.status() != WL_CONNECTED) {
        error = "no internet connection: connect the bridge to a Wi-Fi network with internet access first";
        return 503;
    }
    if (!claim(error)) return 409;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        view_.online = fw::OnlineState::Checking;
        view_.onlineMessage.clear();
    }
    if (spawn(checkTask, "fw-check", error)) return 202;
    std::lock_guard<std::mutex> lock(mutex_);
    view_.online = fw::OnlineState::Error;
    view_.onlineMessage = error;
    return 500;
}

void FirmwareOta::checkTask(void* argument) {
    auto* self = static_cast<FirmwareOta*>(argument);
    self->runCheck();
    self->busy_ = false;
    vTaskDelete(nullptr);
}

void FirmwareOta::runCheck() {
    const std::string url = std::string("https://api.github.com/repos/") + fw::kRepository + "/releases/latest";
    esp_http_client_config_t config{};
    config.url = url.c_str();
    config.cert_pem = fw::kGithubRootCaPem;
    config.user_agent = "SmartFitness-Bridge/" SMARTFITNESS_VERSION;
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = kChunk;
    config.buffer_size_tx = 2048;
    std::string error;
    std::string body;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        error = "not enough memory for the update check";
    } else {
        esp_http_client_set_header(client, "Accept", "application/vnd.github+json");
        esp_http_client_set_header(client, "X-GitHub-Api-Version", "2022-11-28");
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            error = httpError("cannot reach GitHub", err);
        } else {
            esp_http_client_fetch_headers(client);
            const int status = esp_http_client_get_status_code(client);
            if (status == 403 || status == 429) {
                error = "GitHub rate limit reached; try again later";
            } else if (status == 404) {
                error = "no release published yet";
            } else if (status != 200) {
                error = "GitHub answered HTTP " + std::to_string(status);
            } else {
                char buffer[512];
                while (true) {
                    const int got = esp_http_client_read(client, buffer, sizeof(buffer));
                    if (got < 0) {
                        error = "reading the release information failed";
                        break;
                    }
                    if (got == 0) break;
                    if (body.size() + got > kMaxReleaseJson) {
                        error = "release information too large";
                        break;
                    }
                    body.append(buffer, got);
                }
            }
        }
        esp_http_client_cleanup(client);
    }
    fw::Release release;
    if (error.empty()) fw::parseLatestRelease(body, kDebugBuild, release, error);
    std::lock_guard<std::mutex> lock(mutex_);
    if (error.empty()) {
        view_.online = fw::OnlineState::Ok;
        view_.release = release;
        view_.onlineMessage = release.assetUrl.empty()
            ? "release " + release.tag + " has no " + fw::assetName(release.tag, kDebugBuild) + " image" : "";
        DBG_SERIAL.printf("[OTA] latest release %s%s\n", release.tag.c_str(), release.assetUrl.empty() ? " (no image)" : "");
    } else {
        view_.online = fw::OnlineState::Error;
        view_.onlineMessage = error;
        DBG_SERIAL.printf("[OTA] update check failed: %s\n", error.c_str());
    }
}

int FirmwareOta::startOnlineInstall(std::string& error) {
    if (WiFi.status() != WL_CONNECTED) {
        error = "no internet connection: connect the bridge to a Wi-Fi network with internet access first";
        return 503;
    }
    if (!claim(error)) return 409;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (view_.online != fw::OnlineState::Ok || view_.release.assetUrl.empty()) {
            busy_ = false;
            error = "check for updates first; no installable release image known";
            return 409;
        }
        view_.update = fw::UpdateState::Preparing;
        view_.updateSource = "online";
        view_.received = 0;
        view_.total = view_.release.assetSize;
        view_.updateMessage = "installing " + view_.release.tag;
    }
    if (spawn(installTask, "fw-install", error)) return 202;
    std::lock_guard<std::mutex> lock(mutex_);
    view_.update = fw::UpdateState::Error;
    view_.updateMessage = error;
    return 500;
}

void FirmwareOta::installTask(void* argument) {
    auto* self = static_cast<FirmwareOta*>(argument);
    self->runInstall();
    if (!self->staged_) self->busy_ = false;
    vTaskDelete(nullptr);
}

void FirmwareOta::runInstall() {
    confirm();  // esp_ota_begin refuses to write while the running image is on probation
    std::string url;
    std::string tag;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        url = view_.release.assetUrl;
        tag = view_.release.tag;
    }
    DBG_SERIAL.printf("[OTA] downloading %s\n", url.c_str());
    esp_http_client_config_t http{};
    http.url = url.c_str();
    http.cert_pem = fw::kGithubRootCaPem;
    http.user_agent = "SmartFitness-Bridge/" SMARTFITNESS_VERSION;
    http.timeout_ms = kHttpTimeoutMs;
    http.buffer_size = kChunk;
    http.buffer_size_tx = kChunk;  // signed asset redirect URLs are long
    http.keep_alive_enable = true;
    esp_https_ota_config_t config{};
    config.http_config = &http;
    esp_https_ota_handle_t handle = nullptr;
    esp_err_t err = esp_https_ota_begin(&config, &handle);
    if (err != ESP_OK) {
        fail(httpError("download failed", err));
        return;
    }
    const int size = esp_https_ota_get_image_size(handle);
    while ((err = esp_https_ota_perform(handle)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        const int read = esp_https_ota_get_image_len_read(handle);
        setProgress(fw::UpdateState::Downloading, read > 0 ? read : 0, size > 0 ? size : 0);
    }
    const int read = esp_https_ota_get_image_len_read(handle);
    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(handle) || read <= 0) {
        esp_https_ota_abort(handle);
        fail(err != ESP_OK ? httpError("download failed", err) : "download incomplete");
        return;
    }
    setProgress(fw::UpdateState::Verifying, read, read);
    fw::MarkerScanner scanner;
    std::string error;
    if (!scanPartition(esp_ota_get_next_update_partition(nullptr), read, scanner) || !fw::acceptImage(scanner, error)) {
        esp_https_ota_abort(handle);
        fail(error.empty() ? "reading back the image failed" : error);
        return;
    }
    err = esp_https_ota_finish(handle);  // validates the image and selects the slot for the next boot
    if (err != ESP_OK) {
        fail(httpError("image rejected", err));
        return;
    }
    staged(scanner.version());
    DBG_SERIAL.printf("[OTA] %s installed; restarting\n", tag.c_str());
}

std::size_t FirmwareOta::maxImageSize() const {
    const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
    return other ? other->size : 0;
}

int FirmwareOta::beginUpload(std::size_t length, std::string& error) {
    if (!claim(error)) return 409;
    confirm();
    const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
    if (!other || length > other->size) {
        busy_ = false;
        error = "image does not fit into the update slot";
        return 413;
    }
    // Erases sector by sector while writing instead of all at once up front.
    const esp_err_t err = esp_ota_begin(other, OTA_WITH_SEQUENTIAL_WRITES, &upload_);
    if (err != ESP_OK) {
        busy_ = false;
        error = httpError("cannot start the update", err);
        return 500;
    }
    scanner_.reset();
    std::lock_guard<std::mutex> lock(mutex_);
    view_.update = fw::UpdateState::Uploading;
    view_.updateSource = "upload";
    view_.received = 0;
    view_.total = length;
    view_.updateMessage.clear();
    DBG_SERIAL.printf("[OTA] receiving %u byte image into %s\n", static_cast<unsigned>(length), other->label);
    return 200;
}

bool FirmwareOta::writeUpload(const std::uint8_t* data, std::size_t length, std::string& error) {
    const esp_err_t err = esp_ota_write(upload_, data, length);
    if (err != ESP_OK) {
        error = httpError("writing the image failed", err);
        return false;
    }
    scanner_.feed(data, length);
    std::lock_guard<std::mutex> lock(mutex_);
    view_.received += length;
    return true;
}

int FirmwareOta::finishUpload(std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        view_.update = fw::UpdateState::Verifying;
    }
    if (!fw::acceptImage(scanner_, error)) {
        abortUpload(error);
        return 422;
    }
    esp_err_t err = esp_ota_end(upload_);  // validates the image (checksum/hash)
    upload_ = 0;
    if (err == ESP_OK) err = esp_ota_set_boot_partition(esp_ota_get_next_update_partition(nullptr));
    if (err != ESP_OK) {
        error = err == ESP_ERR_OTA_VALIDATE_FAILED ? "image is corrupt or incomplete" : httpError("image rejected", err);
        fail(error);
        return 422;
    }
    staged(scanner_.version());
    DBG_SERIAL.printf("[OTA] uploaded firmware %s installed; restarting\n", scanner_.version().c_str());
    return 200;
}

void FirmwareOta::abortUpload(const std::string& error) {
    if (upload_) esp_ota_abort(upload_);
    upload_ = 0;
    fail(error);
}

void FirmwareOta::fail(const std::string& error) {
    DBG_SERIAL.printf("[OTA] update failed: %s\n", error.c_str());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        view_.update = fw::UpdateState::Error;
        view_.updateMessage = error;
    }
    // The update slot may be partly overwritten now.
    inspectOtherSlot();
    busy_ = false;
}

void FirmwareOta::staged(const std::string& version) {
    staged_ = true;  // keeps busy_ set: no further operations until the restart
    {
        std::lock_guard<std::mutex> lock(mutex_);
        view_.update = fw::UpdateState::Rebooting;
        view_.updateMessage = "firmware " + version + " installed; restarting";
        otherVersion_ = version;
        otherVariant_ = fw::kVariant;
        otherBootable_ = true;
    }
    restartRequested_ = true;
}

void FirmwareOta::setProgress(fw::UpdateState state, std::uint32_t received, std::uint32_t total) {
    std::lock_guard<std::mutex> lock(mutex_);
    view_.update = state;
    view_.received = received;
    view_.total = total;
}

#endif  // ARDUINO
