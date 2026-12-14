#!/usr/bin/env bash
set -euo pipefail

VERIFY_BIN="${VERIFY_BIN:-sat-manifest-verify}"
SIGN_BIN="${SIGN_BIN:-sat-manifest-sign}"
KEYGEN_BIN="${KEYGEN_BIN:-sat-manifest-keygen}"
TMPROOT="${TMPROOT:-/tmp/sat-manifest-signature-test.$$}"

cleanup() {
  rm -rf "$TMPROOT"
}
trap cleanup EXIT

fail() {
  printf 'FAIL: %s\n' "$*" >&2
  exit 1
}

pass() {
  printf 'PASS: %s\n' "$*"
}

mkdir -p "$TMPROOT/trusted.d"

"$KEYGEN_BIN" "$TMPROOT/mission-test.private.pem" "$TMPROOT/trusted.d/mission-test.pub" >/dev/null

cat > "$TMPROOT/manifest" <<'EOF'
# comments and input ordering are not signed as bytes
SIGNATURE_ALG=ed25519
UPDATE_ID=sig-demo-001
VERSION=1.0.0
PAYLOAD=payload.tar
SHA256=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
SIZE=123
TARGET=qemux86-64
SECURITY_VERSION=7
CHUNKS=1
KEY_ID=mission-test
EOF

"$SIGN_BIN" --private-key "$TMPROOT/mission-test.private.pem" \
  "$TMPROOT/manifest" "$TMPROOT/manifest.sig" >/dev/null
SAT_TRUSTED_KEY_DIR="$TMPROOT/trusted.d" \
  "$VERIFY_BIN" "$TMPROOT/manifest" "$TMPROOT/manifest.sig" >/dev/null
pass "valid Ed25519 manifest signature verifies"

cp "$TMPROOT/manifest" "$TMPROOT/reordered.manifest"
{
  printf 'KEY_ID=mission-test\n'
  printf 'CHUNKS=1\n'
  printf 'SECURITY_VERSION=7\n'
  printf 'TARGET=qemux86-64\n'
  printf 'SIZE=123\n'
  printf 'SHA256=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n'
  printf 'PAYLOAD=payload.tar\n'
  printf 'VERSION=1.0.0\n'
  printf 'UPDATE_ID=sig-demo-001\n'
  printf 'SIGNATURE_ALG=ed25519\n'
} > "$TMPROOT/reordered.manifest"
SAT_TRUSTED_KEY_DIR="$TMPROOT/trusted.d" \
  "$VERIFY_BIN" "$TMPROOT/reordered.manifest" "$TMPROOT/manifest.sig" >/dev/null
pass "canonicalization tolerates field reordering"

printf 'SIZE=124\n' >> "$TMPROOT/manifest"
if SAT_TRUSTED_KEY_DIR="$TMPROOT/trusted.d" \
  "$VERIFY_BIN" "$TMPROOT/manifest" "$TMPROOT/manifest.sig" >/dev/null 2>&1; then
  fail "duplicate/tampered manifest unexpectedly verified"
fi
pass "duplicate keys are rejected before verification"

cat > "$TMPROOT/tampered.manifest" <<'EOF'
KEY_ID=mission-test
SIGNATURE_ALG=ed25519
UPDATE_ID=sig-demo-001
VERSION=1.0.0
PAYLOAD=payload.tar
SHA256=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
SIZE=124
TARGET=qemux86-64
SECURITY_VERSION=7
CHUNKS=1
EOF
if SAT_TRUSTED_KEY_DIR="$TMPROOT/trusted.d" \
  "$VERIFY_BIN" "$TMPROOT/tampered.manifest" "$TMPROOT/manifest.sig" >/dev/null 2>&1; then
  fail "tampered manifest unexpectedly verified"
fi
pass "tampered signed fields are rejected"

printf '\n4 tests passed\n'
