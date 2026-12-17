#pragma once

// Firmware information and A/B over-the-air updates (web variant), pure C++
// parts (host tested): version comparison, GitHub release parsing, the
// image marker that identifies web firmware images and the JSON view of
// GET /api/firmware. Flash access and HTTPS live in firmware_ota.h.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace web {
namespace firmware {

// GitHub repository whose latest (non-pre-)release is offered as update.
#ifndef SF_FIRMWARE_REPOSITORY
#define SF_FIRMWARE_REPOSITORY "hubwerk/smartfitness-bridge"
#endif
constexpr const char* kRepository = SF_FIRMWARE_REPOSITORY;

// Every web firmware image embeds "SFB-FW|web|<version>" (NUL terminated).
// Uploaded and downloaded images must contain it, so only web images that
// themselves support OTA updates and the rollback health check get installed.
constexpr const char* kMarkerPrefix = "SFB-FW|";
constexpr const char* kVariant = "web";

// Compares semantic versions ("1.2.3", "v1.2.3-rc.1"; a leading "v" is
// ignored, pre-releases sort before their release). False if one of them is
// not a version (e.g. CI builds "ci-abc1234").
bool compareVersions(std::string_view a, std::string_view b, int& result);

// Raw application image attached to each GitHub release:
// smartfitness-bridge-<tag>-esp32s3dev[-debug].bin
std::string assetName(std::string_view tag, bool debug);

struct Release {
    std::string tag;
    std::string url;          // release page
    std::string publishedAt;  // ISO 8601
    std::string assetUrl;     // empty: no image for this build
    std::uint32_t assetSize = 0;
};

// Parses GitHub's GET /repos/{owner}/{repo}/releases/latest response.
bool parseLatestRelease(const std::string& json, bool debug, Release& out, std::string& error);

// Finds the image marker in a byte stream fed in arbitrary pieces.
class MarkerScanner {
public:
    static constexpr std::size_t kMaxPayload = 48;
    void feed(const std::uint8_t* data, std::size_t size);
    bool found() const { return found_; }
    const std::string& variant() const { return variant_; }
    const std::string& version() const { return version_; }
    void reset() { *this = MarkerScanner{}; }

private:
    std::size_t matched_ = 0;  // prefix bytes matched so far
    bool collecting_ = false;
    std::string payload_;
    bool found_ = false;
    std::string variant_;
    std::string version_;
};

// Image check after a complete upload/download.
bool acceptImage(const MarkerScanner& scanner, std::string& error);

enum class OnlineState : std::uint8_t { Idle, Checking, Ok, Error };
enum class UpdateState : std::uint8_t { Idle, Preparing, Downloading, Uploading, Verifying, Rebooting, Error };

const char* onlineStateName(OnlineState state);
const char* updateStateName(UpdateState state);

struct SlotView {
    std::string label;    // "app0" / "app1"
    std::string state;    // valid, pending-verify, new, invalid, aborted, undefined, empty
    std::string version;  // from the image marker; empty if unknown
    std::string variant;
    bool bootable = false;  // holds a valid application image
};

struct FirmwareView {
    std::string version;
    bool debug = false;
    SlotView running;
    SlotView other;
    bool pendingVerify = false;
    std::uint32_t verifyRemainingMs = 0;
    bool rolledBack = false;  // the other slot failed its health check and was abandoned
    OnlineState online = OnlineState::Idle;
    Release release;
    std::string onlineMessage;
    UpdateState update = UpdateState::Idle;
    std::string updateSource;  // "online" or "upload"
    std::uint32_t received = 0;
    std::uint32_t total = 0;
    std::string updateMessage;
};

std::string firmwareJson(const FirmwareView& view);

}  // namespace firmware
}  // namespace web
