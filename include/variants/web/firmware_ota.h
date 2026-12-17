#pragma once

// A/B over-the-air firmware updates (web variant, firmware only).
//  * The 16 MB partition table has two application slots (app0/app1). An
//    update is always written to the slot that is not running; only a
//    complete, verified web image (firmware_update.h marker) is activated.
//  * Rollback: a freshly installed image boots in PENDING_VERIFY state. It is
//    confirmed once the web server has been running for kHealthyAfterMs (or
//    when the user restarts the bridge from the UI). If it crashes or resets
//    before that, the bootloader returns to the previous slot; if it is still
//    unconfirmed after kRollbackDeadlineMs, it rolls back itself.
//  * Online: the bridge asks GitHub for the latest release and downloads the
//    matching raw image asset over HTTPS (root CAs in github_root_ca.h).
//  * Upload: POST /api/firmware/upload streams the image into the slot.
//  * Boot button: press RESET, release it, then press and hold BOOT (GPIO0)
//    for kBootHoldMs right after: the bridge boots the other slot.
// Long-running work (online check and download) runs on its own task; only
// one operation runs at a time.

#ifdef ARDUINO

#include <esp_ota_ops.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

#include "firmware_update.h"

class FirmwareOta {
public:
    static constexpr std::uint32_t kHealthyAfterMs = 60000;
    static constexpr std::uint32_t kRollbackDeadlineMs = 5 * 60000;
    static constexpr std::uint32_t kBootWindowMs = 500;
    static constexpr std::uint32_t kBootHoldMs = 3000;

    // Early in setup(): boot button partition switch and the rollback deadline.
    static void earlyBegin();

    // Reads the other slot's firmware version in the background.
    void begin();
    // Main loop: confirms the running image once the bridge is healthy.
    void loop(std::uint32_t now, bool serverRunning);
    // Marks a PENDING_VERIFY running image valid (never a staged update).
    void confirm();
    std::string statusJson();

    // HTTP status (202 started, 409 busy, 503 offline) and an error message.
    int startCheck(std::string& error);
    int startOnlineInstall(std::string& error);

    // Upload on the HTTP server task: begin, write chunks, finish (or abort).
    std::size_t maxImageSize() const;
    int beginUpload(std::size_t length, std::string& error);
    bool writeUpload(const std::uint8_t* data, std::size_t length, std::string& error);
    int finishUpload(std::string& error);
    void abortUpload(const std::string& error);

    // True once after an update has been staged; the caller restarts the bridge.
    bool takeRestartRequest() { return restartRequested_.exchange(false); }

private:
    static void inspectTask(void* argument);
    static void checkTask(void* argument);
    static void installTask(void* argument);
    bool claim(std::string& error);  // reserves busy_ for one operation
    bool spawn(void (*task)(void*), const char* name, std::string& error);
    void inspectOtherSlot();
    void runCheck();
    void runInstall();
    void fail(const std::string& error);
    void staged(const std::string& version);
    void setProgress(web::firmware::UpdateState state, std::uint32_t received, std::uint32_t total);

    std::mutex mutex_;
    std::atomic<bool> busy_{false};
    std::atomic<bool> staged_{false};
    std::atomic<bool> restartRequested_{false};
    bool healthChecked_ = false;
    web::firmware::FirmwareView view_;  // online/update/other-slot fields, guarded by mutex_
    std::string otherVersion_;  // marker of the image in the other slot (read once, updated when staging)
    std::string otherVariant_;
    bool otherBootable_ = false;
    esp_ota_handle_t upload_ = 0;
    web::firmware::MarkerScanner scanner_;
};

#endif  // ARDUINO
