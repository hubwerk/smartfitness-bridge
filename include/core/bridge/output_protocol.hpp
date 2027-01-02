#pragma once

#include <cstdint>
#include <string>

namespace smartfitness {

// Output protocol selection of the bridge. Persisted: append only.
enum class OutputProtocol : std::uint8_t { Off, BleFtms, AntFec, Both };
constexpr std::uint8_t kOutputProtocolCount = 4;

inline bool outputUsesBle(OutputProtocol protocol) {
    return protocol == OutputProtocol::BleFtms || protocol == OutputProtocol::Both;
}

inline bool outputUsesAnt(OutputProtocol protocol) {
    return protocol == OutputProtocol::AntFec || protocol == OutputProtocol::Both;
}

// Stable id (console, web API, persisted JSON).
inline const char* outputProtocolName(OutputProtocol protocol) {
    switch (protocol) {
        case OutputProtocol::BleFtms: return "ble-ftms";
        case OutputProtocol::AntFec: return "ant-fec";
        case OutputProtocol::Both: return "both";
        case OutputProtocol::Off: break;
    }
    return "off";
}

// Display label (web UI, HMI).
inline const char* outputProtocolLabel(OutputProtocol protocol) {
    switch (protocol) {
        case OutputProtocol::BleFtms: return "BLE FTMS";
        case OutputProtocol::AntFec: return "ANT+ FE-C";
        case OutputProtocol::Both: return "BLE FTMS + ANT+ FE-C";
        case OutputProtocol::Off: break;
    }
    return "Off";
}

inline bool parseOutputProtocol(const std::string& value, OutputProtocol& protocol) {
    for (std::uint8_t index = 0; index < kOutputProtocolCount; ++index) {
        const auto candidate = static_cast<OutputProtocol>(index);
        if (value == outputProtocolName(candidate)) {
            protocol = candidate;
            return true;
        }
    }
    return false;
}

}  // namespace smartfitness
