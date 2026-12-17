#include "firmware_update.h"

#include <ArduinoJson.h>

#include <cstring>
#include <vector>

namespace web {
namespace firmware {

namespace {

struct Version {
    unsigned long parts[3] = {0, 0, 0};
    std::vector<std::string_view> prerelease;
};

bool digits(std::string_view text) {
    if (text.empty() || text.size() > 9) return false;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

bool parseVersion(std::string_view text, Version& out) {
    if (!text.empty() && (text.front() == 'v' || text.front() == 'V')) text.remove_prefix(1);
    text = text.substr(0, text.find('+'));  // build metadata does not affect precedence
    const std::size_t dash = text.find('-');
    std::string_view core = text.substr(0, dash);
    for (int index = 0; index < 3; ++index) {
        const std::size_t dot = core.find('.');
        if ((index < 2) == (dot == std::string_view::npos)) return false;
        const std::string_view part = core.substr(0, dot);
        if (!digits(part)) return false;
        out.parts[index] = std::stoul(std::string(part));
        core = dot == std::string_view::npos ? std::string_view() : core.substr(dot + 1);
    }
    out.prerelease.clear();
    if (dash == std::string_view::npos) return true;
    std::string_view rest = text.substr(dash + 1);
    if (rest.empty()) return false;
    while (true) {
        const std::size_t dot = rest.find('.');
        const std::string_view id = rest.substr(0, dot);
        if (id.empty()) return false;
        for (const char c : id) {
            const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-';
            if (!ok) return false;
        }
        out.prerelease.push_back(id);
        if (dot == std::string_view::npos) break;
        rest.remove_prefix(dot + 1);
    }
    return true;
}

int compareIdentifier(std::string_view a, std::string_view b) {
    const bool numA = digits(a), numB = digits(b);
    if (numA && numB) {
        const unsigned long x = std::stoul(std::string(a)), y = std::stoul(std::string(b));
        return x < y ? -1 : x > y ? 1 : 0;
    }
    if (numA != numB) return numA ? -1 : 1;  // numeric identifiers sort first
    const int order = a.compare(b);
    return order < 0 ? -1 : order > 0 ? 1 : 0;
}

}  // namespace

bool compareVersions(std::string_view a, std::string_view b, int& result) {
    Version x, y;
    if (!parseVersion(a, x) || !parseVersion(b, y)) return false;
    for (int index = 0; index < 3; ++index) {
        if (x.parts[index] != y.parts[index]) {
            result = x.parts[index] < y.parts[index] ? -1 : 1;
            return true;
        }
    }
    if (x.prerelease.empty() || y.prerelease.empty()) {
        result = x.prerelease.empty() == y.prerelease.empty() ? 0 : x.prerelease.empty() ? 1 : -1;
        return true;
    }
    for (std::size_t index = 0; index < x.prerelease.size() && index < y.prerelease.size(); ++index) {
        const int order = compareIdentifier(x.prerelease[index], y.prerelease[index]);
        if (order) {
            result = order;
            return true;
        }
    }
    result = x.prerelease.size() == y.prerelease.size() ? 0 : x.prerelease.size() < y.prerelease.size() ? -1 : 1;
    return true;
}

std::string assetName(std::string_view tag, bool debug) {
    return "smartfitness-bridge-" + std::string(tag) + "-esp32s3dev" + (debug ? "-debug" : "") + ".bin";
}

bool parseLatestRelease(const std::string& json, bool debug, Release& out, std::string& error) {
    JsonDocument filter;
    filter["tag_name"] = true;
    filter["html_url"] = true;
    filter["published_at"] = true;
    filter["draft"] = true;
    filter["prerelease"] = true;
    filter["assets"][0]["name"] = true;
    filter["assets"][0]["browser_download_url"] = true;
    filter["assets"][0]["size"] = true;
    JsonDocument document;
    const auto status = deserializeJson(document, json, DeserializationOption::Filter(filter),
                                        DeserializationOption::NestingLimit(10));
    if (status) {
        error = std::string("invalid release JSON: ") + status.c_str();
        return false;
    }
    const char* tag = document["tag_name"] | "";
    int ignored = 0;
    if (!compareVersions(tag, "0.0.0", ignored)) {
        error = "release has no version tag";
        return false;
    }
    if (document["draft"] | false || document["prerelease"] | false) {
        error = "latest release is not a final release";
        return false;
    }
    out = Release{};
    out.tag = tag;
    out.url = document["html_url"] | "";
    out.publishedAt = document["published_at"] | "";
    const std::string wanted = assetName(out.tag, debug);
    for (JsonObjectConst asset : document["assets"].as<JsonArrayConst>()) {
        const char* url = asset["browser_download_url"] | "";
        if (wanted != (asset["name"] | "") || std::strncmp(url, "https://", 8) != 0) continue;
        out.assetUrl = url;
        out.assetSize = asset["size"] | 0U;
        break;
    }
    return true;
}

void MarkerScanner::feed(const std::uint8_t* data, std::size_t size) {
    const std::size_t prefixLength = std::strlen(kMarkerPrefix);
    for (std::size_t index = 0; index < size && !found_; ++index) {
        const char c = static_cast<char>(data[index]);
        if (collecting_) {
            if (c == '\0') {
                const std::size_t bar = payload_.find('|');
                if (bar != std::string::npos && bar > 0 && bar + 1 < payload_.size() &&
                    payload_.find('|', bar + 1) == std::string::npos) {
                    variant_ = payload_.substr(0, bar);
                    version_ = payload_.substr(bar + 1);
                    found_ = true;
                }
                collecting_ = false;
                payload_.clear();
            } else if (c > ' ' && c < 0x7f && payload_.size() < kMaxPayload) {
                payload_.push_back(c);
                continue;
            } else {
                collecting_ = false;
                payload_.clear();
            }
            matched_ = 0;
            if (found_) break;
        }
        // The prefix starts with a byte that does not repeat in it, so a mismatch restarts the match.
        if (c == kMarkerPrefix[matched_]) {
            if (++matched_ == prefixLength) {
                collecting_ = true;
                matched_ = 0;
            }
        } else {
            matched_ = c == kMarkerPrefix[0] ? 1 : 0;
        }
    }
}

bool acceptImage(const MarkerScanner& scanner, std::string& error) {
    if (!scanner.found()) {
        error = "not a SmartFitness Bridge web firmware (or too old for web updates; flash it over USB)";
        return false;
    }
    if (scanner.variant() != kVariant) {
        error = "firmware is for the " + scanner.variant() + " variant, not for this web bridge";
        return false;
    }
    return true;
}

const char* onlineStateName(OnlineState state) {
    switch (state) {
        case OnlineState::Checking: return "checking";
        case OnlineState::Ok: return "ok";
        case OnlineState::Error: return "error";
        default: return "idle";
    }
}

const char* updateStateName(UpdateState state) {
    switch (state) {
        case UpdateState::Preparing: return "preparing";
        case UpdateState::Downloading: return "downloading";
        case UpdateState::Uploading: return "uploading";
        case UpdateState::Verifying: return "verifying";
        case UpdateState::Rebooting: return "rebooting";
        case UpdateState::Error: return "error";
        default: return "idle";
    }
}

namespace {
void slotJson(JsonObject object, const SlotView& slot) {
    object["slot"] = slot.label;
    object["state"] = slot.state;
    object["bootable"] = slot.bootable;
    if (!slot.version.empty()) object["version"] = slot.version;
    if (!slot.variant.empty()) object["variant"] = slot.variant;
}
}  // namespace

std::string firmwareJson(const FirmwareView& view) {
    JsonDocument document;
    document["type"] = "firmware";
    document["version"] = view.version;
    document["variant"] = kVariant;
    document["build"] = view.debug ? "debug" : "release";
    document["repository"] = kRepository;
    slotJson(document["running"].to<JsonObject>(), view.running);
    slotJson(document["other"].to<JsonObject>(), view.other);
    document["pendingVerify"] = view.pendingVerify;
    if (view.pendingVerify) document["verifyRemainingMs"] = view.verifyRemainingMs;
    document["rolledBack"] = view.rolledBack;

    JsonObject online = document["online"].to<JsonObject>();
    online["state"] = onlineStateName(view.online);
    if (view.online == OnlineState::Ok) {
        const Release& release = view.release;
        online["latest"] = release.tag;
        online["url"] = release.url;
        online["published"] = release.publishedAt;
        online["asset"] = assetName(release.tag, view.debug);
        online["assetAvailable"] = !release.assetUrl.empty();
        if (!release.assetUrl.empty()) online["assetSize"] = release.assetSize;
        int order = 0;
        const bool comparable = compareVersions(release.tag, view.version, order);
        // Development builds (e.g. "ci-abc1234") cannot be ordered; offer the release.
        online["newer"] = comparable ? order > 0 : true;
    }
    if (!view.onlineMessage.empty()) online["message"] = view.onlineMessage;

    JsonObject update = document["update"].to<JsonObject>();
    update["state"] = updateStateName(view.update);
    if (!view.updateSource.empty()) update["source"] = view.updateSource;
    update["received"] = view.received;
    update["total"] = view.total;
    if (!view.updateMessage.empty()) update["message"] = view.updateMessage;

    std::string out;
    serializeJson(document, out);
    return out;
}

}  // namespace firmware
}  // namespace web
