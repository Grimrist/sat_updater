#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TOOL="${TOOL:-$(command -v sat-rootfs-ab || printf '%s/sat-rootfs-ab' "$ROOT_DIR")}"
FIRSTBOOT="${FIRSTBOOT:-$(command -v sat-rootfs-ab-firstboot || printf '%s/sat-rootfs-ab-firstboot' "$ROOT_DIR")}"
UBOOT_BOOT_SCRIPT="${UBOOT_BOOT_SCRIPT:-}"
TMPDIR="$(mktemp -d)"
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

make_staged_update() {
  local dir="$1"
  local update_id="$2"
  local version="$3"
  local security_version="$4"
  local content="$5"

  mkdir -p "$dir"
  printf '%s\n' "$content" > "$dir/payload"
  {
    printf 'UPDATE_ID=%s\n' "$update_id"
    printf 'VERSION=%s\n' "$version"
    printf 'PAYLOAD=payload.img\n'
    printf 'SHA256=%s\n' "$(sha256_of "$dir/payload")"
    printf 'SIZE=%s\n' "$(size_of "$dir/payload")"
    printf 'TARGET=qemux86-64\n'
    printf 'SECURITY_VERSION=%s\n' "$security_version"
    printf 'INSTALL_KIND=rootfs\n'
  } > "$dir/manifest"
}

write_fake_fw_tools() {
  local dir="$1"
  local script="$dir/fake-fw-env"

  cat > "$script" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

env_file="${SAT_FAKE_FW_ENV:?SAT_FAKE_FW_ENV is required}"
cmd="$(basename "$0")"

if [[ "${1:-}" == "-c" ]]; then
  shift 2
fi

mkdir -p "$(dirname "$env_file")"
touch "$env_file"

get_value() {
  local key="$1"
  awk -F= -v key="$key" '$1 == key {sub(/^[^=]*=/, ""); print; found=1; exit} END {exit found ? 0 : 1}' "$env_file"
}

set_value() {
  local key="$1"
  local value="${2:-}"
  local tmp="$env_file.tmp.$$"

  awk -F= -v key="$key" '$1 != key' "$env_file" > "$tmp"
  if [[ "$#" -gt 1 && -n "$value" ]]; then
    printf '%s=%s\n' "$key" "$value" >> "$tmp"
  fi
  mv "$tmp" "$env_file"
}

case "$cmd" in
  fw_printenv)
    if [[ "${1:-}" == "-n" ]]; then
      get_value "${2:-}"
    else
      cat "$env_file"
    fi
    ;;
  fw_setenv)
    set_value "${1:-}" "${2:-}"
    ;;
  *)
    exit 127
    ;;
esac
EOF
  chmod +x "$script"
  ln -s "$script" "$dir/fw_printenv"
  ln -s "$script" "$dir/fw_setenv"
}

SLOT_A="$TMPDIR/rootfs-A.img"
SLOT_B="$TMPDIR/rootfs-B.img"
SLOTS="$TMPDIR/slots.conf"
STATE_DIR="$TMPDIR/state"

{
  printf 'SLOT_A=%s\n' "$SLOT_A"
  printf 'SLOT_B=%s\n' "$SLOT_B"
  printf 'INITIAL_ACTIVE_SLOT=A\n'
} > "$SLOTS"

printf 'rootfs A initial\n' > "$SLOT_A"
printf 'rootfs B initial\n' > "$SLOT_B"

make_staged_update "$TMPDIR/staged-v1" "rootfs-001" "1.0.0" "1" "rootfs image version one"
"$TOOL" inspect \
  --staged-dir "$TMPDIR/staged-v1" >/dev/null
"$TOOL" install \
  --staged-dir "$TMPDIR/staged-v1" \
  --slots-file "$SLOTS" \
  --state-dir "$STATE_DIR" \
  --max-attempts 2 >/dev/null

cmp "$TMPDIR/staged-v1/payload" "$SLOT_B"
assert_file_contains "$STATE_DIR/boot-state" "STATE=pending"
assert_file_contains "$STATE_DIR/boot-state" "ACTIVE_SLOT=A"
assert_file_contains "$STATE_DIR/boot-state" "BOOT_SLOT=B"
assert_file_contains "$STATE_DIR/boot-state" "PENDING_UPDATE_ID=rootfs-001"
assert_file_contains "$STATE_DIR/boot-state" "ATTEMPTS_REMAINING=2"
pass "install writes first candidate into inactive slot and arms boot state"

"$TOOL" mark-good \
  --state-dir "$STATE_DIR" >/dev/null
assert_file_contains "$STATE_DIR/boot-state" "STATE=active"
assert_file_contains "$STATE_DIR/boot-state" "ACTIVE_SLOT=B"
assert_file_contains "$STATE_DIR/boot-state" "GOOD_SLOT=B"
assert_file_contains "$STATE_DIR/boot-state" "ACTIVE_UPDATE_ID=rootfs-001"
pass "mark-good promotes the pending slot"

make_staged_update "$TMPDIR/staged-v2" "rootfs-002" "1.1.0" "2" "rootfs image version two"
"$TOOL" install \
  --staged-dir "$TMPDIR/staged-v2" \
  --slots-file "$SLOTS" \
  --state-dir "$STATE_DIR" >/dev/null

cmp "$TMPDIR/staged-v2/payload" "$SLOT_A"
assert_file_contains "$STATE_DIR/boot-state" "ACTIVE_SLOT=B"
assert_file_contains "$STATE_DIR/boot-state" "BOOT_SLOT=A"
assert_file_contains "$STATE_DIR/boot-state" "PREVIOUS_SLOT=B"
assert_file_contains "$STATE_DIR/boot-state" "PENDING_SECURITY_VERSION=2"
pass "second install targets the other inactive slot"

make_staged_update "$TMPDIR/staged-old" "rootfs-old" "0.9.0" "1" "old rootfs image"
if "$TOOL" install \
    --staged-dir "$TMPDIR/staged-old" \
    --slots-file "$SLOTS" \
    --state-dir "$STATE_DIR" >/dev/null 2>&1; then
  fail "downgrade install unexpectedly succeeded"
fi
assert_file_contains "$STATE_DIR/boot-state" "PENDING_UPDATE_ID=rootfs-002"
pass "install rejects lower security-version updates"

"$TOOL" rollback \
  --state-dir "$STATE_DIR" >/dev/null
assert_file_contains "$STATE_DIR/boot-state" "STATE=rolled_back"
assert_file_contains "$STATE_DIR/boot-state" "ACTIVE_SLOT=B"
assert_file_contains "$STATE_DIR/boot-state" "BOOT_SLOT=B"
pass "rollback returns boot selection to the last good slot"

"$TOOL" reset \
  --state-dir "$STATE_DIR" >/dev/null
[[ ! -f "$STATE_DIR/boot-state" ]] || fail "reset did not remove boot-state"
assert_file_contains "$STATE_DIR/state" "STATE=idle"
pass "reset clears boot metadata"

assert_equals "rootfs image version one" "$(head -n 1 "$SLOT_B")" "slot B contents"
assert_equals "rootfs image version two" "$(head -n 1 "$SLOT_A")" "slot A contents"
pass "slot files preserve installed rootfs images"

FIRSTBOOT_STATE="$TMPDIR/firstboot-state"
FIRSTBOOT_SLOTS="$TMPDIR/firstboot-slots.conf"
FIRSTBOOT_CMDLINE="$TMPDIR/cmdline"
FIRSTBOOT_DEFAULTS="$TMPDIR/firstboot-defaults"
{
  printf 'STATE_DIR=%s\n' "$TMPDIR/wrong-firstboot-state"
  printf 'BOOT_STATE=%s\n' "$TMPDIR/wrong-firstboot-state/boot-state"
  printf 'CMDLINE_FILE=%s\n' "$TMPDIR/wrong-cmdline"
} > "$FIRSTBOOT_DEFAULTS"
{
  printf 'SLOT_A=%s\n' "$TMPDIR/firstboot-rootfs-A.img"
  printf 'SLOT_B=%s\n' "$TMPDIR/firstboot-rootfs-B.img"
  printf 'INITIAL_ACTIVE_SLOT=A\n'
} > "$FIRSTBOOT_SLOTS"
printf 'firstboot rootfs A initial\n' > "$TMPDIR/firstboot-rootfs-A.img"
printf 'firstboot rootfs B initial\n' > "$TMPDIR/firstboot-rootfs-B.img"
make_staged_update "$TMPDIR/firstboot-staged-v1" "rootfs-firstboot-001" "3.0.0" "7" "rootfs firstboot one"
"$TOOL" install \
  --staged-dir "$TMPDIR/firstboot-staged-v1" \
  --slots-file "$FIRSTBOOT_SLOTS" \
  --state-dir "$FIRSTBOOT_STATE" >/dev/null
printf 'console=ttyS0 sat_boot_slot=B root=/dev/fake\n' > "$FIRSTBOOT_CMDLINE"
SAT_ROOTFS_AB_BIN="$TOOL" \
  STATE_DIR="$FIRSTBOOT_STATE" \
  CMDLINE_FILE="$FIRSTBOOT_CMDLINE" \
  DEFAULTS_FILE="$FIRSTBOOT_DEFAULTS" \
  "$FIRSTBOOT" >/dev/null
assert_file_contains "$FIRSTBOOT_STATE/boot-state" "STATE=active"
assert_file_contains "$FIRSTBOOT_STATE/boot-state" "ACTIVE_SLOT=B"
pass "first-boot validator marks matching pending slot good"

make_staged_update "$TMPDIR/firstboot-staged-v2" "rootfs-firstboot-002" "3.1.0" "8" "rootfs firstboot two"
"$TOOL" install \
  --staged-dir "$TMPDIR/firstboot-staged-v2" \
  --slots-file "$FIRSTBOOT_SLOTS" \
  --state-dir "$FIRSTBOOT_STATE" >/dev/null
printf 'console=ttyS0 sat_boot_slot=B root=/dev/fake\n' > "$FIRSTBOOT_CMDLINE"
if SAT_ROOTFS_AB_BIN="$TOOL" \
    STATE_DIR="$FIRSTBOOT_STATE" \
    CMDLINE_FILE="$FIRSTBOOT_CMDLINE" \
    DEFAULTS_FILE="$FIRSTBOOT_DEFAULTS" \
    ROLLBACK_ON_FAIL=1 \
    "$FIRSTBOOT" >/dev/null 2>&1; then
  fail "first-boot validator unexpectedly accepted mismatched slot"
fi
assert_file_contains "$FIRSTBOOT_STATE/boot-state" "STATE=rolled_back"
assert_file_contains "$FIRSTBOOT_STATE/boot-state" "BOOT_SLOT=B"
pass "first-boot validator rolls back mismatched boot slot when configured"

FW_DIR="$TMPDIR/fw-tools"
FW_ENV="$TMPDIR/fw.env"
FW_STATE="$TMPDIR/fw-state"
FW_SLOTS="$TMPDIR/fw-slots.conf"
mkdir -p "$FW_DIR"
write_fake_fw_tools "$FW_DIR"
{
  printf 'SLOT_A=%s\n' "$TMPDIR/fw-rootfs-A.img"
  printf 'SLOT_B=%s\n' "$TMPDIR/fw-rootfs-B.img"
  printf 'SLOT_A_ROOT=PARTUUID=fake-slot-a\n'
  printf 'SLOT_B_ROOT=PARTUUID=fake-slot-b\n'
  printf 'INITIAL_ACTIVE_SLOT=A\n'
} > "$FW_SLOTS"
printf 'fw rootfs A initial\n' > "$TMPDIR/fw-rootfs-A.img"
printf 'fw rootfs B initial\n' > "$TMPDIR/fw-rootfs-B.img"
make_staged_update "$TMPDIR/fw-staged-v1" "rootfs-fw-001" "2.0.0" "5" "rootfs image fw one"

SAT_FAKE_FW_ENV="$FW_ENV" "$TOOL" install \
  --staged-dir "$TMPDIR/fw-staged-v1" \
  --slots-file "$FW_SLOTS" \
  --state-dir "$FW_STATE" \
  --boot-backend uboot-env \
  --fw-printenv "$FW_DIR/fw_printenv" \
  --fw-setenv "$FW_DIR/fw_setenv" \
  --max-attempts 4 >/dev/null

assert_file_contains "$FW_ENV" "sat_ab_state=pending"
assert_file_contains "$FW_ENV" "sat_active_slot=A"
assert_file_contains "$FW_ENV" "sat_good_slot=A"
assert_file_contains "$FW_ENV" "sat_boot_slot=B"
assert_file_contains "$FW_ENV" "sat_pending_slot=B"
assert_file_contains "$FW_ENV" "sat_attempts_remaining=4"
assert_file_contains "$FW_ENV" "sat_pending_update_id=rootfs-fw-001"
assert_file_contains "$FW_ENV" "sat_pending_security_version=5"
assert_file_contains "$FW_ENV" "sat_slot_a_root=PARTUUID=fake-slot-a"
assert_file_contains "$FW_ENV" "sat_slot_b_root=PARTUUID=fake-slot-b"
pass "U-Boot backend writes pending candidate environment"

SAT_FAKE_FW_ENV="$FW_ENV" "$TOOL" status \
  --state-dir "$FW_STATE" \
  --boot-backend uboot-env \
  --fw-printenv "$FW_DIR/fw_printenv" \
  --fw-setenv "$FW_DIR/fw_setenv" > "$TMPDIR/fw-status"
assert_file_contains "$TMPDIR/fw-status" "STATE=pending"
assert_file_contains "$TMPDIR/fw-status" "PENDING_SLOT=B"
assert_file_contains "$TMPDIR/fw-status" "BOOT_BACKEND=uboot-env"
pass "U-Boot backend status reads pending candidate environment"

SAT_FAKE_FW_ENV="$FW_ENV" "$TOOL" mark-good \
  --state-dir "$FW_STATE" \
  --boot-backend uboot-env \
  --fw-printenv "$FW_DIR/fw_printenv" \
  --fw-setenv "$FW_DIR/fw_setenv" >/dev/null

assert_file_contains "$FW_ENV" "sat_ab_state=active"
assert_file_contains "$FW_ENV" "sat_active_slot=B"
assert_file_contains "$FW_ENV" "sat_good_slot=B"
assert_file_contains "$FW_ENV" "sat_active_update_id=rootfs-fw-001"
if grep -q '^sat_pending_update_id=' "$FW_ENV"; then
  fail "mark-good did not clear sat_pending_update_id"
fi
pass "U-Boot backend promotes candidate and clears pending env"

NO_PENDING_STATE="$TMPDIR/no-pending-state"
NO_PENDING_CMDLINE="$TMPDIR/no-pending-cmdline"
printf 'console=ttyS0 root=/dev/fake\n' > "$NO_PENDING_CMDLINE"
SAT_ROOTFS_AB_BIN="$TOOL" \
  STATE_DIR="$NO_PENDING_STATE" \
  BOOT_STATE="$NO_PENDING_STATE/boot-state" \
  CMDLINE_FILE="$NO_PENDING_CMDLINE" \
  DEFAULTS_FILE=/nonexistent \
  "$FIRSTBOOT" >/dev/null
pass "firstboot exits cleanly when no pending slot exists"

FW_FIRSTBOOT_ENV="$TMPDIR/fw-firstboot.env"
FW_FIRSTBOOT_STATE="$TMPDIR/fw-firstboot-state"
FW_FIRSTBOOT_DEFAULTS="$TMPDIR/fw-firstboot-defaults"
FW_FIRSTBOOT_CMDLINE="$TMPDIR/fw-firstboot-cmdline"
make_staged_update "$TMPDIR/fw-firstboot-staged" "rootfs-fw-firstboot" "2.0.1" "5" "rootfs image firstboot"
SAT_FAKE_FW_ENV="$FW_FIRSTBOOT_ENV" "$TOOL" install \
  --staged-dir "$TMPDIR/fw-firstboot-staged" \
  --slots-file "$FW_SLOTS" \
  --state-dir "$FW_FIRSTBOOT_STATE" \
  --boot-backend uboot-env \
  --fw-printenv "$FW_DIR/fw_printenv" \
  --fw-setenv "$FW_DIR/fw_setenv" >/dev/null
{
  printf 'SAT_ROOTFS_AB_BIN=%s\n' "$TOOL"
  printf 'STATE_DIR=%s\n' "$FW_FIRSTBOOT_STATE"
  printf 'BOOT_BACKEND=uboot-env\n'
  printf 'FW_PRINTENV=%s\n' "$FW_DIR/fw_printenv"
  printf 'FW_SETENV=%s\n' "$FW_DIR/fw_setenv"
} > "$FW_FIRSTBOOT_DEFAULTS"
printf 'console=ttyS0 root=/dev/fake sat_boot_slot=B\n' > "$FW_FIRSTBOOT_CMDLINE"
SAT_FAKE_FW_ENV="$FW_FIRSTBOOT_ENV" \
  DEFAULTS_FILE="$FW_FIRSTBOOT_DEFAULTS" \
  CMDLINE_FILE="$FW_FIRSTBOOT_CMDLINE" \
  "$FIRSTBOOT" >/dev/null
assert_file_contains "$FW_FIRSTBOOT_ENV" "sat_ab_state=active"
assert_file_contains "$FW_FIRSTBOOT_ENV" "sat_active_slot=B"
assert_file_contains "$FW_FIRSTBOOT_ENV" "sat_good_slot=B"
if grep -q '^sat_pending_slot=' "$FW_FIRSTBOOT_ENV"; then
  fail "firstboot did not clear sat_pending_slot"
fi
pass "first-boot validator promotes U-Boot env candidate from defaults"

make_staged_update "$TMPDIR/fw-staged-v2" "rootfs-fw-002" "2.1.0" "6" "rootfs image fw two"
SAT_FAKE_FW_ENV="$FW_ENV" "$TOOL" install \
  --staged-dir "$TMPDIR/fw-staged-v2" \
  --slots-file "$FW_SLOTS" \
  --state-dir "$FW_STATE" \
  --boot-backend uboot-env \
  --fw-printenv "$FW_DIR/fw_printenv" \
  --fw-setenv "$FW_DIR/fw_setenv" >/dev/null
assert_file_contains "$FW_ENV" "sat_pending_update_id=rootfs-fw-002"
assert_file_contains "$FW_ENV" "sat_boot_slot=A"

SAT_FAKE_FW_ENV="$FW_ENV" "$TOOL" rollback \
  --state-dir "$FW_STATE" \
  --boot-backend uboot-env \
  --fw-printenv "$FW_DIR/fw_printenv" \
  --fw-setenv "$FW_DIR/fw_setenv" >/dev/null
assert_file_contains "$FW_ENV" "sat_ab_state=rolled_back"
assert_file_contains "$FW_ENV" "sat_boot_slot=B"
pass "U-Boot backend rolls boot selection back to last good slot"

SAT_FAKE_FW_ENV="$FW_ENV" "$TOOL" reset \
  --state-dir "$FW_STATE" \
  --boot-backend uboot-env \
  --fw-printenv "$FW_DIR/fw_printenv" \
  --fw-setenv "$FW_DIR/fw_setenv" >/dev/null
if grep -q '^sat_' "$FW_ENV"; then
  fail "reset did not clear U-Boot env keys"
fi
pass "U-Boot backend reset clears managed environment keys"

if [[ -z "$UBOOT_BOOT_SCRIPT" ]]; then
  for candidate in \
    "$ROOT_DIR/examples/yocto-genericarm64-ab-boot.cmd" \
    "$ROOT_DIR/share/sat-uboot-ab/yocto-genericarm64-ab-boot.cmd" \
    "/usr/share/sat-uboot-ab/yocto-genericarm64-ab-boot.cmd"; do
    if [[ -f "$candidate" ]]; then
      UBOOT_BOOT_SCRIPT="$candidate"
      break
    fi
  done
fi

if [[ -n "$UBOOT_BOOT_SCRIPT" ]]; then
  assert_file_contains "$UBOOT_BOOT_SCRIPT" "sat_pending_slot"
  assert_file_contains "$UBOOT_BOOT_SCRIPT" "setexpr sat_attempts_remaining"
  assert_file_contains "$UBOOT_BOOT_SCRIPT" "env import -c"
  assert_file_contains "$UBOOT_BOOT_SCRIPT" "env export -c -s"
  assert_file_contains "$UBOOT_BOOT_SCRIPT" "fatwrite"
  assert_file_contains "$UBOOT_BOOT_SCRIPT" 'root=\${sat_root}'
  assert_file_contains "$UBOOT_BOOT_SCRIPT" 'sat_boot_slot=\${sat_boot_slot}'
  assert_file_contains "$UBOOT_BOOT_SCRIPT" 'booti \${kernel_addr_r}'
  pass "genericarm64 U-Boot boot script consumes A/B environment"
fi

FIRSTBOOT_SERVICE=""
for candidate in \
  "$ROOT_DIR/examples/sat-rootfs-ab-firstboot.service" \
  "$ROOT_DIR/share/sat-rootfs-ab/sat-rootfs-ab-firstboot.service" \
  "/usr/lib/systemd/system/sat-rootfs-ab-firstboot.service"; do
  if [[ -f "$candidate" ]]; then
    FIRSTBOOT_SERVICE="$candidate"
    break
  fi
done

if [[ -n "$FIRSTBOOT_SERVICE" ]]; then
  if grep -q '^ConditionPathExists=.*boot-state' "$FIRSTBOOT_SERVICE"; then
    fail "firstboot service must not require rootfs-local boot-state; U-Boot env may hold pending state"
  fi
  pass "firstboot service can validate U-Boot env without rootfs-local boot-state"
fi

printf '\n%d tests passed\n' "$pass_count"
