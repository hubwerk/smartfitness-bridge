#!/usr/bin/env bash
set -euo pipefail

# Generate a local CA + iOS 13+ compatible server certificate (< 825 days, Apple HT210176),
# upload it to the SmartFitness Bridge (POST /api/tls-cert), and restart the bridge
# (POST /api/restart) without storing any private keys inside the Git repository.

IP=""
HOST="smartfitness.local"
OUT_DIR="${HOME}/.config/domyos-tb900-tls"
DAYS=800
SKIP_UPLOAD=0

usage() {
  cat <<'EOF'
Usage: ./scripts/setup_ios_tls.sh --ip <bridge-ip> [options]

Options:
  --ip <bridge-ip>  Bridge IP address on your local network (required)
  --host <mdns>     mDNS hostname (default: smartfitness.local)
  --out-dir <dir>   Private directory for keys/certs (default: ~/.config/domyos-tb900-tls)
  --days <n>        Server certificate validity in days (default: 800, max 820 for Apple iOS)
  --no-upload       Only generate files locally without uploading to the ESP32
  -h, --help        Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --ip)
      [[ $# -ge 2 ]] || { echo "Error: --ip requires an argument." >&2; usage >&2; exit 1; }
      IP="$2"; shift 2 ;;
    --host)
      [[ $# -ge 2 ]] || { echo "Error: --host requires an argument." >&2; usage >&2; exit 1; }
      HOST="$2"; shift 2 ;;
    --out-dir)
      [[ $# -ge 2 ]] || { echo "Error: --out-dir requires an argument." >&2; usage >&2; exit 1; }
      OUT_DIR="$2"; shift 2 ;;
    --days)
      [[ $# -ge 2 ]] || { echo "Error: --days requires an argument." >&2; usage >&2; exit 1; }
      DAYS="$2"; shift 2 ;;
    --no-upload) SKIP_UPLOAD=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
  esac
done

if [[ -z "${IP}" ]]; then
  echo "Error: --ip <bridge-ip> is required." >&2
  usage >&2
  exit 1
fi

if (( DAYS > 820 )); then
  echo "Warning: Apple iOS rejects certificates valid for more than 825 days; clamping to 820." >&2
  DAYS=820
fi
if (( DAYS < 1 )); then
  echo "Error: --days must be >= 1." >&2
  exit 1
fi

command -v openssl >/dev/null 2>&1 || { echo "Error: openssl not found." >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "Error: python3 not found." >&2; exit 1; }
command -v curl >/dev/null 2>&1 || { echo "Error: curl not found." >&2; exit 1; }

# Ensure private keys are never written inside the Git repository
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
mkdir -p "${OUT_DIR}"
chmod 700 "${OUT_DIR}"
OUT_REAL="$(cd "${OUT_DIR}" && pwd)"
if [[ "${OUT_REAL}" == "${REPO_ROOT}"* ]]; then
  echo "Security error: --out-dir cannot be inside the Git repository (${REPO_ROOT})." >&2
  exit 1
fi

CA_KEY="${OUT_DIR}/ca.key"
CA_CRT="${OUT_DIR}/ca.crt"
CA_CNF="${OUT_DIR}/ca.cnf"
SRV_KEY="${OUT_DIR}/server.key"
SRV_CSR="${OUT_DIR}/server.csr"
SRV_CRT="${OUT_DIR}/server.crt"
SRV_CNF="${OUT_DIR}/server.cnf"
PAYLOAD="${OUT_DIR}/payload.json"

cat > "${CA_CNF}" <<'EOF'
[req]
distinguished_name = dn
x509_extensions = v3_ca
prompt = no

[dn]
CN = Domyos TB900 Bridge Local CA
O = SmartFitness Local

[v3_ca]
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid:always,issuer
basicConstraints = critical, CA:true, pathlen:0
keyUsage = critical, digitalSignature, cRLSign, keyCertSign
EOF

if [[ ! -f "${CA_KEY}" || ! -f "${CA_CRT}" ]]; then
  echo "→ Generating new local CA in ${OUT_DIR} ..."
  openssl genrsa -out "${CA_KEY}" 2048 >/dev/null 2>&1
  chmod 600 "${CA_KEY}"
  openssl req -x509 -new -nodes -key "${CA_KEY}" -sha256 -days 3650 \
    -config "${CA_CNF}" -out "${CA_CRT}"
else
  echo "→ Reusing existing local CA at ${CA_CRT}"
fi

cat > "${SRV_CNF}" <<EOF
[req]
distinguished_name = dn
req_extensions = v3_req
prompt = no

[dn]
CN = ${HOST}

[v3_req]
basicConstraints = CA:FALSE
keyUsage = critical, digitalSignature, keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = @alt_names

[alt_names]
DNS.1 = ${HOST}
IP.1 = ${IP}
IP.2 = 192.168.4.1
EOF

echo "→ Generating server certificate (${DAYS} days) for ${HOST}, ${IP}, 192.168.4.1 ..."
openssl genrsa -out "${SRV_KEY}" 2048 >/dev/null 2>&1
chmod 600 "${SRV_KEY}"
openssl req -new -key "${SRV_KEY}" -config "${SRV_CNF}" -out "${SRV_CSR}"
openssl x509 -req -in "${SRV_CSR}" -CA "${CA_CRT}" -CAkey "${CA_KEY}" -CAcreateserial \
  -out "${SRV_CRT}" -days "${DAYS}" -sha256 -extfile "${SRV_CNF}" -extensions v3_req

echo "→ Validity and SANs:"
openssl x509 -in "${SRV_CRT}" -noout -dates -ext subjectAltName 2>/dev/null || \
  openssl x509 -in "${SRV_CRT}" -noout -dates -text | grep -A1 "Subject Alternative Name" || true

if (( SKIP_UPLOAD == 1 )); then
  echo "→ --no-upload enabled. Files ready in ${OUT_DIR}."
  exit 0
fi

python3 - "${SRV_CRT}" "${SRV_KEY}" "${CA_CRT}" "${PAYLOAD}" <<'PY'
import json, sys
cert_p, key_p, ca_p, out_p = sys.argv[1:5]
payload = {
    "cert": open(cert_p, "r", encoding="utf-8").read(),
    "key": open(key_p, "r", encoding="utf-8").read(),
    "ca": open(ca_p, "r", encoding="utf-8").read(),
}
with open(out_p, "w", encoding="utf-8") as f:
    json.dump(payload, f)
PY
chmod 600 "${PAYLOAD}"

echo "→ Uploading certificate to https://${IP}/api/tls-cert (or http://${IP}/api/tls-cert) ..."
UPLOADED=0
UPLOAD_BASE=""
for BASE in "https://${IP}" "http://${IP}"; do
  CODE="$(curl -k -s -o /tmp/sfb_tls_resp.json -w "%{http_code}" \
    -X POST -H "Content-Type: application/json" \
    --data-binary "@${PAYLOAD}" --max-time 20 "${BASE}/api/tls-cert" || true)"
  if [[ "${CODE}" == "200" ]]; then
    echo "✓ Certificate stored via ${BASE}/api/tls-cert"
    cat /tmp/sfb_tls_resp.json || true
    echo ""
    UPLOADED=1
    UPLOAD_BASE="${BASE}"
    break
  fi
done
rm -f "${PAYLOAD}" /tmp/sfb_tls_resp.json

if (( UPLOADED == 0 )); then
  echo "Error: could not upload to /api/tls-cert on ${IP}. Check that the bridge is powered on and reachable on the same network." >&2
  exit 1
fi

echo "→ Requesting bridge restart (${UPLOAD_BASE}/api/restart) to apply the new TLS certificate ..."
RESTART_CODE="$(curl -k -s -o /dev/null -w "%{http_code}" \
  -X POST -H "Content-Type: application/json" -d '{}' \
  --max-time 10 "${UPLOAD_BASE}/api/restart" || true)"
if [[ "${RESTART_CODE}" == "200" || "${RESTART_CODE}" == "202" ]]; then
  echo "✓ Restart accepted (HTTP ${RESTART_CODE}). Waiting 6 s for the bridge to reboot ..."
  sleep 6
else
  echo "Warning: POST ${UPLOAD_BASE}/api/restart returned HTTP ${RESTART_CODE:-err}. Restart the bridge manually (System → Restart) to apply the new certificate." >&2
  sleep 3
fi

echo -n "   HTTP /ca.crt: "
curl -s -o /dev/null -w "HTTP %{http_code}\n" --max-time 8 "http://${IP}/ca.crt" || true
echo -n "   HTTPS strict (${IP}): "
curl --cacert "${CA_CRT}" -s -o /dev/null -w "HTTP %{http_code}\n" --max-time 8 "https://${IP}/" || true
echo -n "   HTTPS strict (${HOST}): "
curl --cacert "${CA_CRT}" -s -o /dev/null -w "HTTP %{http_code}\n" --max-time 8 "https://${HOST}/" || true

cat <<EOF

✓ Done! Next 3 one-time steps on your iPhone:
  1. In Safari, open http://${IP}/ca.crt → Allow → Settings → Profile Downloaded → Install.
  2. Go to Settings → General → About → Certificate Trust Settings
     and enable full trust for "Domyos TB900 Bridge Local CA".
  3. Open https://${IP}/ (or https://${HOST}/) → Share → Add to Home Screen.
EOF
