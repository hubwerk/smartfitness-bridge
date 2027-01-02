#pragma once

// Self-signed TLS identity of the HTTPS web UI.
//  * ECDSA P-256 key and X.509 v3 server certificate, generated on the device
//    (hardware RNG) on first boot, so every bridge has its own key.
//  * Valid from 2025-01-01 until 2027-03-01 23:59:59 UTC (790 days, < 825 days
//    per Apple HT210176 so iOS Safari/PWA accepts the certificate).
//  * Subject CN and SAN: smartfitness.local, plus the SoftAP address as SAN IP.
//  * Firmware: stored in NVS namespace "sftls", separate from the configuration
//    blob, so configuration changes and firmware updates keep the certificate (and
//    custom CA-signed identity). Factory reset erases all of NVS and thus
//    creates a new one. An unreadable or mismatching pair is replaced.

#include <array>
#include <cstdint>
#include <string>

namespace web {

struct TlsIdentity {
    std::string certificatePem;  // NUL-terminated PEM (esp_tls needs length incl. '\0')
    std::string privateKeyPem;
};

constexpr const char* kTlsNotBefore = "20250101000000";
constexpr const char* kTlsNotAfter = "20270301235959";

// Generates a new key pair and self-signed certificate. Pure mbedTLS.
bool generateTlsIdentity(const std::string& dnsName, const std::array<std::uint8_t, 4>& ipAddress,
                         TlsIdentity& identity, std::string& error);
// True if both PEMs parse and the key belongs to the certificate.
bool validTlsIdentity(const TlsIdentity& identity);

#ifdef ARDUINO
// Loads the stored identity or generates and stores a new one.
bool loadOrCreateTlsIdentity(const std::string& dnsName, const std::array<std::uint8_t, 4>& ipAddress,
                             TlsIdentity& identity);
// Validates and stores a custom TLS server certificate, private key, and optional CA cert in NVS.
bool storeTlsIdentity(const std::string& certPem, const std::string& keyPem,
                      const std::string& caPem, std::string& error);
// Loads the CA certificate (or server certificate if no CA was stored) for /ca.crt download.
bool loadTlsCaCert(std::string& caPem);
#endif

}  // namespace web
