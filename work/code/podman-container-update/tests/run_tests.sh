#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UPDATER="$ROOT_DIR/build/sat-container-updater"
ACTIVATOR="$ROOT_DIR/build/sat-container-activator"
TMPDIR="$(mktemp -d)"
SAT_MANIFEST_VERIFY_BIN="${SAT_MANIFEST_VERIFY_BIN:-sat-manifest-verify}"
SAT_MANIFEST_SIGN_BIN="${SAT_MANIFEST_SIGN_BIN:-sat-manifest-sign}"
SAT_MANIFEST_KEYGEN_BIN="${SAT_MANIFEST_KEYGEN_BIN:-sat-manifest-keygen}"
KEY_ID="${SAT_MANIFEST_KEY_ID:-container-smoke}"
TRUSTED_KEY_DIR="$TMPDIR/trusted.d"
SIGNING_KEY="$TMPDIR/${KEY_ID}.private.pem"

pass_count=0

cleanup() {
  rm -rf "$TMPDIR"
}
trap cleanup EXIT

pass() {
  pass_count=$((pass_count + 1))
  printf 'PASS: %s\n' "$*"
}

fail() {
  printf 'FAIL: %s\n' "$*" >&2
  exit 1
}

assert_file_contains() {
  local file="$1"
  local pattern="$2"

  grep -q "$pattern" "$file" || fail "expected $file to contain $pattern"
}

assert_equals() {
  local expected="$1"
  local actual="$2"
  local label="$3"

  [[ "$expected" == "$actual" ]] || fail "$label: expected '$expected' got '$actual'"
}

sha256_of() {
  sha256sum "$1" | awk '{print $1}'
}

size_of() {
  wc -c < "$1" | tr -d ' '
}

write_fake_podman() {
  local path="$1"

  cat > "$path" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

root="${PODMAN_FAKE_ROOT:?PODMAN_FAKE_ROOT is required}"
log="$root/podman.log"
mkdir -p "$root/containers"
printf '%s\n' "$*" >> "$log"

cmd="${1:-}"
shift || true

case "$cmd" in
  load)
    [[ "${1:-}" == "-i" ]] || exit 64
    [[ -f "${2:-}" ]] || exit 65
    [[ "${PODMAN_FAKE_FAIL_LOAD:-0}" == "1" ]] && exit 66
    printf 'Loaded image from %s\n' "$2"
    ;;
  run)
    name=""
    image=""
    network=""
    while [[ "$#" -gt 0 ]]; do
      case "$1" in
        -d) shift ;;
        --network) network="$2"; shift 2 ;;
        --name) name="$2"; shift 2 ;;
        *) image="$1"; shift ;;
      esac
    done
    [[ -n "$name" && -n "$image" && -n "$network" ]] || exit 67
    [[ "${PODMAN_FAKE_FAIL_RUN:-0}" == "1" ]] && exit 68
    mkdir -p "$root/containers/$name"
    printf '%s\n' "$image" > "$root/containers/$name/image"
    printf '%s\n' "$network" > "$root/containers/$name/network"
    printf 'fake-%s\n' "$name"
    ;;
  exec)
    name="${1:-}"
    shift || true
    [[ -d "$root/containers/$name" ]] || exit 69
    joined="$*"
    if [[ "${PODMAN_FAKE_FAIL_HEALTH:-0}" == "1" || "$joined" == *fail-health* ]]; then
      exit 70
    fi
    ;;
  inspect)
    name="${1:-}"
    [[ -d "$root/containers/$name" ]] || exit 71
    printf '{"Name":"%s","State":{"Running":true}}\n' "$name"
    ;;
  rm)
    [[ "${1:-}" == "-f" ]] || exit 72
    rm -rf "$root/containers/${2:-}"
    ;;
  rename)
    old="${1:-}"
    new="${2:-}"
    [[ -d "$root/containers/$old" ]] || exit 73
    rm -rf "$root/containers/$new"
    mv "$root/containers/$old" "$root/containers/$new"
    ;;
  *)
    exit 127
    ;;
esac
EOF
  chmod +x "$path"
}

make_bundle() {
  local dir="$1"
  local update_id="$2"
  local version="$3"
  local security_version="$4"
  local health_cmd="$5"
  local image_tar="payload-app.oci.tar"
  local image_path="$dir/$image_tar"

  mkdir -p "$dir"
  printf 'fake OCI image for %s version %s\n' "$update_id" "$version" > "$image_path"
  {
    printf 'UPDATE_ID=%s\n' "$update_id"
    printf 'VERSION=%s\n' "$version"
    printf 'IMAGE_NAME=localhost/payload-app\n'
    printf 'IMAGE_TAG=%s\n' "$version"
    printf 'IMAGE_TAR=%s\n' "$image_tar"
    printf 'IMAGE_SHA256=%s\n' "$(sha256_of "$image_path")"
    printf 'IMAGE_SIZE=%s\n' "$(size_of "$image_path")"
    printf 'IMAGE_DIGEST=sha256:test-%s\n' "$update_id"
    printf 'TARGET=qemux86-64\n'
    printf 'SECURITY_VERSION=%s\n' "$security_version"
    printf 'KEY_ID=%s\n' "$KEY_ID"
    printf 'SIGNATURE_ALG=ed25519\n'
    printf 'NETWORK_MODE=none\n'
    printf 'HEALTH_CMD=%s\n' "$health_cmd"
    printf 'HEALTH_TIMEOUT_SEC=1\n'
  } > "$dir/manifest"
  "$SAT_MANIFEST_SIGN_BIN" --private-key "$SIGNING_KEY" \
    "$dir/manifest" "$dir/manifest.sig" >/dev/null
}

setup_signature_keys() {
  mkdir -p "$TRUSTED_KEY_DIR"
  "$SAT_MANIFEST_KEYGEN_BIN" "$SIGNING_KEY" "$TRUSTED_KEY_DIR/${KEY_ID}.pub" >/dev/null
  export SAT_TRUSTED_KEY_DIR="$TRUSTED_KEY_DIR"
  export SAT_MANIFEST_VERIFY_BIN
}

STAGED_DIR="$TMPDIR/staged"
UPDATER_STATE="$TMPDIR/updater-state"
ACTIVATOR_STATE="$TMPDIR/activator-state"
FAKE_PODMAN="$TMPDIR/podman"
FAKE_ROOT="$TMPDIR/fake-podman-root"

write_fake_podman "$FAKE_PODMAN"
mkdir -p "$FAKE_ROOT"
setup_signature_keys

make_bundle "$TMPDIR/bundle-v1" "payload-app-001" "1.0.0" "1" "true"
"$UPDATER" inspect "$TMPDIR/bundle-v1" >/dev/null
"$UPDATER" stage "$TMPDIR/bundle-v1" \
  --staged-dir "$STAGED_DIR" \
  --state-dir "$UPDATER_STATE" >/dev/null

[[ -L "$STAGED_DIR/current" ]] || fail "current staged symlink was not created"
assert_file_contains "$STAGED_DIR/payload-app-001/metadata" "STATE=staged"
pass "updater inspects and stages a valid container bundle"

PODMAN_BIN="$FAKE_PODMAN" PODMAN_FAKE_ROOT="$FAKE_ROOT" \
  "$ACTIVATOR" activate current \
    --staged-dir "$STAGED_DIR" \
    --state-dir "$ACTIVATOR_STATE" \
    --active-name sat-payload-active >/dev/null

assert_file_contains "$ACTIVATOR_STATE/state" "STATE=active"
assert_file_contains "$ACTIVATOR_STATE/state" "ACTIVE_UPDATE_ID=payload-app-001"
assert_equals "localhost/payload-app:1.0.0" \
  "$(cat "$FAKE_ROOT/containers/sat-payload-active/image")" \
  "active v1 image"
assert_equals "none" \
  "$(cat "$FAKE_ROOT/containers/sat-payload-active/network")" \
  "active v1 network mode"
pass "activator imports, health-checks, and commits first candidate"

make_bundle "$TMPDIR/bundle-v2" "payload-app-002" "1.1.0" "2" "true"
"$UPDATER" stage "$TMPDIR/bundle-v2" \
  --staged-dir "$STAGED_DIR" \
  --state-dir "$UPDATER_STATE" >/dev/null
PODMAN_BIN="$FAKE_PODMAN" PODMAN_FAKE_ROOT="$FAKE_ROOT" \
  "$ACTIVATOR" activate current \
    --staged-dir "$STAGED_DIR" \
    --state-dir "$ACTIVATOR_STATE" \
    --active-name sat-payload-active >/dev/null

assert_file_contains "$ACTIVATOR_STATE/state" "ACTIVE_UPDATE_ID=payload-app-002"
assert_file_contains "$ACTIVATOR_STATE/state" "PREVIOUS_UPDATE_ID=payload-app-001"
assert_equals "localhost/payload-app:1.1.0" \
  "$(cat "$FAKE_ROOT/containers/sat-payload-active/image")" \
  "active v2 image"
pass "activator records previous version during second activation"

make_bundle "$TMPDIR/bundle-old" "payload-app-old" "0.9.0" "1" "true"
"$UPDATER" stage "$TMPDIR/bundle-old" \
  --staged-dir "$STAGED_DIR" \
  --state-dir "$UPDATER_STATE" >/dev/null
if PODMAN_BIN="$FAKE_PODMAN" PODMAN_FAKE_ROOT="$FAKE_ROOT" \
  "$ACTIVATOR" activate current \
    --staged-dir "$STAGED_DIR" \
    --state-dir "$ACTIVATOR_STATE" \
    --active-name sat-payload-active >/dev/null 2>&1; then
  fail "downgrade activation unexpectedly succeeded"
fi
assert_file_contains "$ACTIVATOR_STATE/state" "ACTIVE_UPDATE_ID=payload-app-002"
pass "activator rejects lower security-version updates by default"

make_bundle "$TMPDIR/bundle-bad" "payload-app-003" "1.2.0" "3" "fail-health"
"$UPDATER" stage "$TMPDIR/bundle-bad" \
  --staged-dir "$STAGED_DIR" \
  --state-dir "$UPDATER_STATE" >/dev/null
if PODMAN_BIN="$FAKE_PODMAN" PODMAN_FAKE_ROOT="$FAKE_ROOT" \
  "$ACTIVATOR" activate current \
    --staged-dir "$STAGED_DIR" \
    --state-dir "$ACTIVATOR_STATE" \
    --active-name sat-payload-active >/dev/null 2>&1; then
  fail "health-failing activation unexpectedly succeeded"
fi
assert_file_contains "$ACTIVATOR_STATE/state" "STATE=failed"
assert_equals "localhost/payload-app:1.1.0" \
  "$(cat "$FAKE_ROOT/containers/sat-payload-active/image")" \
  "active image after failed candidate"
pass "health failure leaves the old active container in place"

PODMAN_BIN="$FAKE_PODMAN" PODMAN_FAKE_ROOT="$FAKE_ROOT" \
  "$ACTIVATOR" rollback \
    --state-dir "$ACTIVATOR_STATE" \
    --active-name sat-payload-active >/dev/null

assert_file_contains "$ACTIVATOR_STATE/state" "ACTIVE_UPDATE_ID=payload-app-001"
assert_file_contains "$ACTIVATOR_STATE/state" "PREVIOUS_UPDATE_ID=payload-app-002"
assert_equals "localhost/payload-app:1.0.0" \
  "$(cat "$FAKE_ROOT/containers/sat-payload-active/image")" \
  "active image after rollback"
pass "rollback restores the previously recorded image"

printf '\n%d tests passed\n' "$pass_count"
