#!/usr/bin/env bash
#
# End-to-end host test for the QEMU differential update path.
#
# It:
#   1. creates base and target executable payload programs,
#   2. sends the base payload over the regular UDP updater on port 40500,
#   3. activates the base program after a readiness handshake,
#   4. builds a delta bundle from base -> target,
#   5. sends the bundle over the delta UDP receiver on port 40501,
#   6. lets the running base program acknowledge the pending update at a safe point,
#   7. activates the target program after its readiness handshake.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"

DEST="${DEST:-127.0.0.1}"
SSH_HOST="${SSH_HOST:-127.0.0.1}"
SSH_PORT="${SSH_PORT:-2222}"
SSH_USER="${SSH_USER:-root}"
SSH_KNOWN_HOSTS="${SSH_KNOWN_HOSTS:-/dev/null}"
SSH_CONTROL_PATH="${SSH_CONTROL_PATH:-/tmp/sat-updater-udp-test-ssh-%r@%h:%p}"
SSH_CONTROL_PERSIST="${SSH_CONTROL_PERSIST:-10m}"
SSH_MULTIPLEX=1
REMOTE_SUDO="${REMOTE_SUDO:-}"
SUDO_VALIDATE_CMD="${SUDO_VALIDATE_CMD:-sudo -v}"
UPDATE_PORT="${UPDATE_PORT:-40500}"
DELTA_PORT="${DELTA_PORT:-40501}"
CHUNK_SIZE="${CHUNK_SIZE:-512}"
DELTA_CHUNK_SIZE="${DELTA_CHUNK_SIZE:-512}"
if [[ -n "${RATE_BPS+x}" ]]; then
  RATE_BPS_WAS_SET=1
else
  RATE_BPS_WAS_SET=0
fi
RATE_BPS="${RATE_BPS:-9600}"
ACK_TIMEOUT="${ACK_TIMEOUT:-2}"
FINALIZE_TIMEOUT="${FINALIZE_TIMEOUT:-15}"
TARGET="${TARGET:-qemux86-64}"
COMPRESSION="${COMPRESSION:-gzip}"
ACTIVATE_PAYLOAD=1
INSTALL_ROOT="${INSTALL_ROOT:-/opt/sat-firmware-demo}"
PID_FILE="${PID_FILE:-/run/sat-firmware-demo.pid}"
CONTROL_DIR="${CONTROL_DIR:-/run/sat-payload-demo}"
if [[ -n "${PENDING_FILE+x}" ]]; then
  PENDING_FILE_WAS_SET=1
else
  PENDING_FILE_WAS_SET=0
fi
PENDING_FILE="${PENDING_FILE:-$CONTROL_DIR/update_pending}"
if [[ -n "${READY_FILE+x}" ]]; then
  READY_FILE_WAS_SET=1
else
  READY_FILE_WAS_SET=0
fi
READY_FILE="${READY_FILE:-$CONTROL_DIR/ready_for_handoff}"
HEALTH_TIMEOUT="${HEALTH_TIMEOUT:-15}"
HANDOFF_TIMEOUT="${HANDOFF_TIMEOUT:-30}"
FORCE_ACTIVATE=0
USE_VM_TC=0
TC_IFACE="${TC_IFACE:-auto}"
TC_RATE="${TC_RATE:-96kbit}"
TC_BURST="${TC_BURST:-1600b}"
TC_LATENCY="${TC_LATENCY:-2500ms}"
TC_DELAY="${TC_DELAY:-80ms}"
TC_JITTER="${TC_JITTER:-30ms}"
TC_GE_P="${TC_GE_P:-0.20%}"
TC_GE_R="${TC_GE_R:-40%}"
TC_GE_LOSS_BAD="${TC_GE_LOSS_BAD:-95%}"
TC_GE_LOSS_GOOD="${TC_GE_LOSS_GOOD:-0.05%}"
TC_KEEP=0
TC_APPLIED=0
KEEP_ARTIFACTS=0
USE_SSH=1
WORK_DIR=""
KEY_ID="${SAT_MANIFEST_KEY_ID:-}"
TRUSTED_KEY_DIR_VM="${SAT_TRUSTED_KEY_DIR_VM:-/etc/sat-updater/trusted.d}"
SAT_MANIFEST_KEYGEN_BIN="${SAT_MANIFEST_KEYGEN_BIN:-}"
SAT_MANIFEST_SIGN_BIN="${SAT_MANIFEST_SIGN_BIN:-}"
SIGNING_KEY="${SAT_MANIFEST_SIGNING_KEY:-}"
PUBLIC_KEY="${SAT_MANIFEST_PUBLIC_KEY:-}"

usage() {
  cat <<EOF
Usage:
  work/code/sim-tools/run_delta_udp_update_test.sh [options]

Options:
  --dest HOST             UDP destination, default: $DEST
  --ssh-host HOST         SSH host for VM checks, default: $SSH_HOST
  --ssh-port PORT         SSH forwarded port, default: $SSH_PORT
  --ssh-known-hosts PATH  SSH known-hosts file, default: $SSH_KNOWN_HOSTS
  --ssh-control-path PATH Reuse SSH sessions through this ControlPath, default: $SSH_CONTROL_PATH
  --ssh-control-persist T Keep the reusable SSH session alive, default: $SSH_CONTROL_PERSIST
  --no-ssh-multiplex      Disable SSH session reuse
  --remote-sudo CMD       Prefix remote root commands, default: sudo -n for non-root SSH users
  --sudo-validate-cmd CMD Command used once to validate sudo, default: $SUDO_VALIDATE_CMD
  --no-sudo-validate      Do not pre-authenticate sudo
  --target MACHINE        Manifest target, default: $TARGET
  --rate-bps BPS          Simulated uplink rate, default: $RATE_BPS
  --timeout SEC           ACK timeout for ordinary packets, default: $ACK_TIMEOUT
  --finalize-timeout SEC  ACK timeout for target-side finalization, default: $FINALIZE_TIMEOUT
  --chunk-size BYTES      Base update chunk size, default: $CHUNK_SIZE
  --delta-chunk-size N    Delta bundle chunk size, default: $DELTA_CHUNK_SIZE
  --compression ALG       Delta compression: none, gzip, xz. Default: $COMPRESSION
  --no-activate           Stage updates but do not run firmware-handoff
  --install-root DIR      VM install root, default: $INSTALL_ROOT
  --pid-file PATH         VM active payload PID file, default: $PID_FILE
  --control-dir DIR       VM payload control dir, default: $CONTROL_DIR
  --pending-file PATH     VM pending marker, default: $PENDING_FILE
  --ready-file PATH       VM safe-handoff marker, default: $READY_FILE
  --health-timeout SEC    Candidate readiness timeout, default: $HEALTH_TIMEOUT
  --handoff-timeout SEC   Old-payload acknowledgement timeout, default: $HANDOFF_TIMEOUT
  --force-activate        Skip old-payload handoff acknowledgement
  --use-vm-tc             Apply satellite-uplink-tc inside the VM
  --tc-iface IFACE        VM interface for tc, default: $TC_IFACE
  --tc-rate RATE          VM tc rate, default: $TC_RATE
  --tc-delay DELAY        VM tc delay, default: $TC_DELAY
  --tc-jitter JITTER      VM tc jitter, default: $TC_JITTER
  --tc-ge-p PERCENT       VM tc Gilbert-Elliot P, default: $TC_GE_P
  --tc-ge-r PERCENT       VM tc Gilbert-Elliot R, default: $TC_GE_R
  --tc-loss-bad PERCENT   VM tc bad-state loss, default: $TC_GE_LOSS_BAD
  --tc-loss-good PERCENT  VM tc good-state loss, default: $TC_GE_LOSS_GOOD
  --tc-keep               Leave VM tc qdisc in place after the test
  --work-dir DIR          Artifact directory, default: /tmp/sat-delta-udp-test.XXXXXX
  --no-ssh               Do not start services, apply tc, or validate over SSH
  --keep-artifacts        Leave generated files in place
  -h, --help              Show this help

Before running, boot QEMU with ./run_qemu_cubesat.sh. If using --no-ssh, start
these inside the VM first:

  systemctl start sat-updater.service
  systemctl start sat-net-update-receiver.service
  systemctl start sat-delta-bundle-receiver.service

By default this script generates a temporary Ed25519 manifest-signing key and,
when SSH is enabled, installs the public key into $TRUSTED_KEY_DIR_VM in the VM.
The image must include firmware-handoff for activation tests.
EOF
}

while [[ "$#" -gt 0 ]]; do
  case "$1" in
    --dest) DEST="$2"; shift 2 ;;
    --ssh-host) SSH_HOST="$2"; shift 2 ;;
    --ssh-port) SSH_PORT="$2"; shift 2 ;;
    --ssh-known-hosts) SSH_KNOWN_HOSTS="$2"; shift 2 ;;
    --ssh-control-path) SSH_CONTROL_PATH="$2"; shift 2 ;;
    --ssh-control-persist) SSH_CONTROL_PERSIST="$2"; shift 2 ;;
    --no-ssh-multiplex) SSH_MULTIPLEX=0; shift ;;
    --remote-sudo) REMOTE_SUDO="$2"; shift 2 ;;
    --sudo-validate-cmd) SUDO_VALIDATE_CMD="$2"; shift 2 ;;
    --no-sudo-validate) SUDO_VALIDATE_CMD=""; shift ;;
    --target) TARGET="$2"; shift 2 ;;
    --rate-bps) RATE_BPS="$2"; RATE_BPS_WAS_SET=1; shift 2 ;;
    --timeout) ACK_TIMEOUT="$2"; shift 2 ;;
    --finalize-timeout) FINALIZE_TIMEOUT="$2"; shift 2 ;;
    --chunk-size) CHUNK_SIZE="$2"; shift 2 ;;
    --delta-chunk-size) DELTA_CHUNK_SIZE="$2"; shift 2 ;;
    --compression) COMPRESSION="$2"; shift 2 ;;
    --no-activate) ACTIVATE_PAYLOAD=0; shift ;;
    --install-root) INSTALL_ROOT="$2"; shift 2 ;;
    --pid-file) PID_FILE="$2"; shift 2 ;;
    --control-dir)
      CONTROL_DIR="$2"
      if [[ "$PENDING_FILE_WAS_SET" -eq 0 ]]; then
        PENDING_FILE="$CONTROL_DIR/update_pending"
      fi
      if [[ "$READY_FILE_WAS_SET" -eq 0 ]]; then
        READY_FILE="$CONTROL_DIR/ready_for_handoff"
      fi
      shift 2
      ;;
    --pending-file) PENDING_FILE="$2"; PENDING_FILE_WAS_SET=1; shift 2 ;;
    --ready-file) READY_FILE="$2"; READY_FILE_WAS_SET=1; shift 2 ;;
    --health-timeout) HEALTH_TIMEOUT="$2"; shift 2 ;;
    --handoff-timeout) HANDOFF_TIMEOUT="$2"; shift 2 ;;
    --force-activate) FORCE_ACTIVATE=1; shift ;;
    --use-vm-tc) USE_VM_TC=1; shift ;;
    --tc-iface) TC_IFACE="$2"; shift 2 ;;
    --tc-rate) TC_RATE="$2"; shift 2 ;;
    --tc-delay) TC_DELAY="$2"; shift 2 ;;
    --tc-jitter) TC_JITTER="$2"; shift 2 ;;
    --tc-ge-p) TC_GE_P="$2"; shift 2 ;;
    --tc-ge-r) TC_GE_R="$2"; shift 2 ;;
    --tc-loss-bad) TC_GE_LOSS_BAD="$2"; shift 2 ;;
    --tc-loss-good) TC_GE_LOSS_GOOD="$2"; shift 2 ;;
    --tc-keep) TC_KEEP=1; shift ;;
    --work-dir) WORK_DIR="$2"; shift 2 ;;
    --no-ssh) USE_SSH=0; shift ;;
    --keep-artifacts) KEEP_ARTIFACTS=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

require_cmd() {
  command -v "$1" >/dev/null 2>&1 || {
    echo "missing required command: $1" >&2
    exit 1
  }
}

sha256_of() {
  sha256sum "$1" | awk '{print $1}'
}

ssh_common_opts() {
  printf '%s\n' \
    -o StrictHostKeyChecking=no \
    -o UserKnownHostsFile="$SSH_KNOWN_HOSTS" \
    -o GlobalKnownHostsFile=/dev/null \
    -o LogLevel=ERROR \
    -o ConnectTimeout=5
  if [[ "$SSH_MULTIPLEX" -eq 1 ]]; then
    printf '%s\n' \
      -o ControlMaster=auto \
      -o ControlPersist="$SSH_CONTROL_PERSIST" \
      -o ControlPath="$SSH_CONTROL_PATH"
  fi
}

ssh_vm() {
  ssh \
    $(ssh_common_opts) \
    -p "$SSH_PORT" \
    "$SSH_USER@$SSH_HOST" \
    "$@"
}

ssh_vm_tty() {
  ssh \
    -tt \
    $(ssh_common_opts) \
    -p "$SSH_PORT" \
    "$SSH_USER@$SSH_HOST" \
    "$@"
}

remote_privileged() {
  local cmd="$1"

  if [[ -n "$REMOTE_SUDO" ]]; then
    printf "%s sh -c %q" "$REMOTE_SUDO" "$cmd"
  else
    printf '%s' "$cmd"
  fi
}

validate_remote_sudo() {
  if [[ -n "$REMOTE_SUDO" && -n "$SUDO_VALIDATE_CMD" ]]; then
    printf '[step] validating remote sudo credentials\n'
    ssh_vm_tty "$SUDO_VALIDATE_CMD"
  fi
}

copy_to_vm() {
  local src="$1"
  local dst="$2"
  local dst_dir
  local tmp_dst
  local cmd

  dst_dir="$(dirname "$dst")"
  if [[ -n "$REMOTE_SUDO" ]]; then
    tmp_dst="/tmp/sat-updater-copy-$(basename "$dst").$$"
    printf -v cmd "cat > %q" "$tmp_dst"
    ssh \
      $(ssh_common_opts) \
      -p "$SSH_PORT" \
      "$SSH_USER@$SSH_HOST" \
      "$cmd" < "$src"
    printf -v cmd "mkdir -p %q && cp %q %q && rm -f %q && chmod 644 %q" \
      "$dst_dir" "$tmp_dst" "$dst" "$tmp_dst" "$dst"
    ssh_vm "$(remote_privileged "$cmd")"
    return
  fi

  printf -v cmd "mkdir -p %q && cat > %q" "$dst_dir" "$dst"
  ssh \
    $(ssh_common_opts) \
    -p "$SSH_PORT" \
    "$SSH_USER@$SSH_HOST" \
    "$cmd" < "$src"
}

resolve_signature_tool() {
  local env_value="$1"
  local build_name="$2"
  local build_path="$REPO_ROOT/work/code/manifest-signature/build/$build_name"

  if [[ -n "$env_value" ]]; then
    printf '%s\n' "$env_value"
    return
  fi
  if [[ -x "$build_path" ]]; then
    printf '%s\n' "$build_path"
    return
  fi
  require_cmd make
  make -C "$REPO_ROOT/work/code/manifest-signature" all >/dev/null
  if [[ -x "$build_path" ]]; then
    printf '%s\n' "$build_path"
    return
  fi
  printf '%s\n' "$build_name"
}

ensure_executable_tool() {
  local tool="$1"

  if [[ "$tool" == */* ]]; then
    [[ -x "$tool" ]] || {
      echo "signature tool is not executable: $tool" >&2
      exit 1
    }
  else
    require_cmd "$tool"
  fi
}

firmware_handoff_cmd() {
  local require_ack="${1:-0}"
  local cmd

  printf -v cmd "mkdir -p %q %q && firmware-handoff --install-root %q --old-pid-file %q --pid-file %q --health-timeout %q" \
    "$CONTROL_DIR" "$(dirname "$PID_FILE")" "$INSTALL_ROOT" "$PID_FILE" "$PID_FILE" "$HEALTH_TIMEOUT"
  if [[ "$require_ack" -eq 1 ]]; then
    printf -v cmd "%s --handoff-pending-file %q --handoff-ready-file %q --handoff-timeout %q" \
      "$cmd" "$PENDING_FILE" "$READY_FILE" "$HANDOFF_TIMEOUT"
    if [[ "$FORCE_ACTIVATE" -eq 1 ]]; then
      printf -v cmd "%s --force" "$cmd"
    fi
  fi
  printf '%s' "$cmd"
}

activate_staged_payload() {
  local label="$1"
  local require_ack="${2:-0}"
  printf '[step] activating %s with firmware-handoff\n' "$label"
  ssh_vm "$(remote_privileged "$(firmware_handoff_cmd "$require_ack")")"
  ssh_vm "$(remote_privileged "test -x '$INSTALL_ROOT/current/firmware' && '$INSTALL_ROOT/current/firmware' --version")"
}

reset_demo_payload_state() {
  printf '[step] resetting previous demo payload state\n'
  ssh_vm "$(remote_privileged "if [ -f '$PID_FILE' ]; then old_pid=\$(cat '$PID_FILE' 2>/dev/null || true); if [ -n \"\$old_pid\" ] && [ \"\$old_pid\" -gt 1 ] 2>/dev/null; then kill \"\$old_pid\" 2>/dev/null || true; sleep 1; kill -9 \"\$old_pid\" 2>/dev/null || true; fi; fi; rm -f '$PID_FILE' '$PENDING_FILE' '$READY_FILE'; mkdir -p '$CONTROL_DIR'; rm -f '$CONTROL_DIR'/status '$CONTROL_DIR'/status.*")"
}

clear_handoff_markers() {
  ssh_vm "$(remote_privileged "rm -f '$PENDING_FILE' '$READY_FILE'")" >/dev/null 2>&1 || true
}

wait_for_active_payload() {
  local version="$1"
  printf '[step] waiting for active payload version %s to report RUNNING\n' "$version"
  ssh_vm "$(remote_privileged "status_file='$CONTROL_DIR/status.$version'; i=0; while [ \$i -lt 20 ]; do if grep -q '^VERSION=$version$' \"\$status_file\" 2>/dev/null && grep -q '^STATE=RUNNING$' \"\$status_file\" 2>/dev/null; then cat \"\$status_file\"; exit 0; fi; i=\$((i + 1)); sleep 1; done; echo 'active payload did not settle to RUNNING version $version' >&2; cat \"\$status_file\" 2>/dev/null || true; echo '--- shared status ---' >&2; cat '$CONTROL_DIR/status' 2>/dev/null || true; exit 1")"
}

vm_tc_cmd() {
  local action="$1"
  printf "RATE=%q BURST=%q LATENCY=%q DELAY=%q JITTER=%q GE_P=%q GE_R=%q GE_LOSS_BAD=%q GE_LOSS_GOOD=%q satellite-uplink-tc %q %q" \
    "$TC_RATE" "$TC_BURST" "$TC_LATENCY" "$TC_DELAY" "$TC_JITTER" \
    "$TC_GE_P" "$TC_GE_R" "$TC_GE_LOSS_BAD" "$TC_GE_LOSS_GOOD" \
    "$TC_IFACE" "$action"
}

cleanup() {
  if [[ "$USE_SSH" -eq 1 && "$ACTIVATE_PAYLOAD" -eq 1 ]]; then
    clear_handoff_markers
  fi
  if [[ "$USE_SSH" -eq 1 && "$USE_VM_TC" -eq 1 && "$TC_APPLIED" -eq 1 && "$TC_KEEP" -eq 0 ]]; then
    printf '[step] removing VM tc profile\n'
    ssh_vm "$(remote_privileged "$(vm_tc_cmd stop)")" >/dev/null 2>&1 || true
  fi
  if [[ "$KEEP_ARTIFACTS" -eq 0 && -n "$WORK_DIR" ]]; then
    rm -rf "$WORK_DIR"
  elif [[ -n "$WORK_DIR" ]]; then
    printf '[info] kept artifacts: %s\n' "$WORK_DIR"
  fi
}
trap cleanup EXIT

require_cmd python3
require_cmd tar
require_cmd sha256sum
if [[ "$USE_SSH" -eq 1 ]]; then
  require_cmd ssh
  if [[ "$SSH_USER" != "root" && -z "$REMOTE_SUDO" ]]; then
    REMOTE_SUDO="sudo -n"
  fi
fi

if [[ "$USE_VM_TC" -eq 1 && "$USE_SSH" -eq 0 ]]; then
  echo "--use-vm-tc requires SSH; remove --no-ssh or apply tc manually inside the VM" >&2
  exit 2
fi

if [[ "$ACTIVATE_PAYLOAD" -eq 1 && "$USE_SSH" -eq 0 ]]; then
  echo "--no-ssh requires --no-activate; activation negotiation runs inside the VM" >&2
  exit 2
fi

if [[ "$USE_VM_TC" -eq 1 && "$RATE_BPS_WAS_SET" -eq 0 ]]; then
  RATE_BPS=0
fi

case "$COMPRESSION" in
  none|gzip|xz) ;;
  *) echo "unsupported compression: $COMPRESSION" >&2; exit 2 ;;
esac

if [[ -z "$WORK_DIR" ]]; then
  WORK_DIR="$(mktemp -d /tmp/sat-delta-udp-test.XXXXXX)"
else
  mkdir -p "$WORK_DIR"
fi

BASE_ROOT="$WORK_DIR/base-root"
TARGET_ROOT="$WORK_DIR/target-root"
BASE_PAYLOAD="$WORK_DIR/base.payload"
TARGET_PAYLOAD="$WORK_DIR/target.payload"
BUNDLE_DIR="$WORK_DIR/delta-bundle"
RUN_ID="$(date +%s)"
BASE_ID="base-demo-$RUN_ID"
DELTA_ID="delta-demo-$RUN_ID"
KEY_ID="${KEY_ID:-udp-demo-$RUN_ID}"
SIGNING_KEY="${SIGNING_KEY:-$WORK_DIR/$KEY_ID.private.pem}"
PUBLIC_KEY="${PUBLIC_KEY:-$WORK_DIR/$KEY_ID.pub}"

mkdir -p "$BASE_ROOT" "$TARGET_ROOT"

write_payload_program() {
  local path="$1"
  local version="$2"
  local calibration="$3"

  cat > "$path" <<EOF
#!/usr/bin/env sh
set -eu

VERSION="$version"
CALIBRATION="$calibration"
CONTROL_DIR="\${CONTROL_DIR:-$CONTROL_DIR}"
PENDING_FILE="\${PENDING_FILE:-$PENDING_FILE}"
READY_FILE="\${READY_FILE:-$READY_FILE}"
STATUS_FILE="\$CONTROL_DIR/status.\$VERSION"
HEALTH_FD=""

while [ "\$#" -gt 0 ]; do
  case "\$1" in
    --health-fd) HEALTH_FD="\$2"; shift 2 ;;
    --version) printf '%s\n' "\$VERSION"; exit 0 ;;
    *) shift ;;
  esac
done

mkdir -p "\$CONTROL_DIR"

write_status() {
  state="\$1"
  {
    printf 'VERSION=%s\n' "\$VERSION"
    printf 'PID=%s\n' "\$\$"
    printf 'STATE=%s\n' "\$state"
    printf 'CALIBRATION=%s\n' "\$CALIBRATION"
    date -u '+UPDATED_AT=%Y-%m-%dT%H:%M:%SZ'
  } > "\$STATUS_FILE.tmp"
  mv "\$STATUS_FILE.tmp" "\$STATUS_FILE"
  cp "\$STATUS_FILE" "\$CONTROL_DIR/status"
}

trap 'write_status STOPPING; exit 0' TERM INT

write_status STARTING
if [ -n "\$HEALTH_FD" ]; then
  eval "printf 'READY\\\\n' >&\$HEALTH_FD"
fi
write_status RUNNING

while true; do
  if [ -f "\$PENDING_FILE" ]; then
    write_status DRAINING
    sleep 2
    write_status READY_FOR_HANDOFF
    {
      printf 'VERSION=%s\n' "\$VERSION"
      printf 'PID=%s\n' "\$\$"
      date -u '+ACKED_AT=%Y-%m-%dT%H:%M:%SZ'
    } > "\$READY_FILE.tmp"
    mv "\$READY_FILE.tmp" "\$READY_FILE"
    while [ -f "\$PENDING_FILE" ]; do sleep 1; done
    rm -f "\$READY_FILE"
    write_status RUNNING
  fi
  sleep 1
done
EOF
  chmod +x "$path"
}

write_payload_program "$BASE_PAYLOAD" "1.0.0" "base-only calibration value"
write_payload_program "$TARGET_PAYLOAD" "2.0.0" "new differential calibration value"

printf '[info] work_dir=%s\n' "$WORK_DIR"
printf '[info] base_payload=%s sha256=%s\n' "$BASE_PAYLOAD" "$(sha256_of "$BASE_PAYLOAD")"
printf '[info] target_payload=%s sha256=%s\n' "$TARGET_PAYLOAD" "$(sha256_of "$TARGET_PAYLOAD")"

SAT_MANIFEST_KEYGEN_BIN="$(resolve_signature_tool "$SAT_MANIFEST_KEYGEN_BIN" sat-manifest-keygen)"
SAT_MANIFEST_SIGN_BIN="$(resolve_signature_tool "$SAT_MANIFEST_SIGN_BIN" sat-manifest-sign)"
ensure_executable_tool "$SAT_MANIFEST_KEYGEN_BIN"
ensure_executable_tool "$SAT_MANIFEST_SIGN_BIN"

if [[ ! -f "$SIGNING_KEY" || ! -f "$PUBLIC_KEY" ]]; then
  printf '[step] generating manifest signing key key_id=%s\n' "$KEY_ID"
  "$SAT_MANIFEST_KEYGEN_BIN" "$SIGNING_KEY" "$PUBLIC_KEY" >/dev/null
fi
printf '[info] signing_key=%s public_key=%s key_id=%s\n' "$SIGNING_KEY" "$PUBLIC_KEY" "$KEY_ID"

if [[ "$USE_SSH" -eq 1 ]]; then
  validate_remote_sudo
  printf '[step] installing trusted manifest public key in VM\n'
  copy_to_vm "$PUBLIC_KEY" "$TRUSTED_KEY_DIR_VM/$KEY_ID.pub"
  printf '[step] starting receiver services in VM over ssh %s@%s:%s\n' "$SSH_USER" "$SSH_HOST" "$SSH_PORT"
  ssh_vm "$(remote_privileged "systemctl restart sat-updater.service sat-net-update-receiver.service sat-delta-bundle-receiver.service")"
  if [[ "$ACTIVATE_PAYLOAD" -eq 1 ]]; then
    ssh_vm "command -v firmware-handoff >/dev/null"
    reset_demo_payload_state
  fi
else
  printf '[info] SSH disabled; ensure the VM already trusts public key %s as %s/%s.pub\n' \
    "$PUBLIC_KEY" "$TRUSTED_KEY_DIR_VM" "$KEY_ID"
fi

if [[ "$USE_VM_TC" -eq 1 ]]; then
  printf '[step] applying VM tc profile iface=%s rate=%s delay=%s jitter=%s loss=gemodel(%s,%s,%s,%s)\n' \
    "$TC_IFACE" "$TC_RATE" "$TC_DELAY" "$TC_JITTER" \
    "$TC_GE_P" "$TC_GE_R" "$TC_GE_LOSS_BAD" "$TC_GE_LOSS_GOOD"
  ssh_vm "$(remote_privileged "$(vm_tc_cmd pass)")"
  TC_APPLIED=1
  printf '[step] VM tc status\n'
  ssh_vm "$(remote_privileged "$(vm_tc_cmd status)")"
fi

printf '[step] sending base payload over UDP %s:%s\n' "$DEST" "$UPDATE_PORT"
python3 "$SCRIPT_DIR/../host-tools/host_sat_update_send.py" \
  --payload "$BASE_PAYLOAD" \
  --update-id "$BASE_ID" \
  --version 1.0.0 \
  --target "$TARGET" \
  --dest "$DEST" \
  --port "$UPDATE_PORT" \
  --chunk-size "$CHUNK_SIZE" \
  --rate-bps "$RATE_BPS" \
  --timeout "$ACK_TIMEOUT" \
  --finalize-timeout "$FINALIZE_TIMEOUT" \
  --key-id "$KEY_ID" \
  --signing-key "$SIGNING_KEY" \
  --sign-tool "$SAT_MANIFEST_SIGN_BIN"

if [[ "$USE_SSH" -eq 1 ]]; then
  printf '[step] validating base payload in VM\n'
  ssh_vm "$(remote_privileged "sat-updater validate current")"
  if [[ "$ACTIVATE_PAYLOAD" -eq 1 ]]; then
    base_version="$(activate_staged_payload "base payload" 0 | tail -1)"
    if [[ "$base_version" != "1.0.0" ]]; then
      echo "base activation version mismatch: expected 1.0.0 got $base_version" >&2
      exit 1
    fi
    wait_for_active_payload "1.0.0"
  fi
fi

printf '[step] building delta bundle %s\n' "$BUNDLE_DIR"
rm -rf "$BUNDLE_DIR"
"$SCRIPT_DIR/../delta-update/tools/sat-delta-build.py" \
  --base "$BASE_PAYLOAD" \
  --target-payload "$TARGET_PAYLOAD" \
  --bundle-dir "$BUNDLE_DIR" \
  --update-id "$DELTA_ID" \
  --version 2.0.0 \
  --target "$TARGET" \
  --compression "$COMPRESSION" \
  --key-id "$KEY_ID" \
  --signing-key "$SIGNING_KEY" \
  --sign-tool "$SAT_MANIFEST_SIGN_BIN"

printf '[step] sending delta bundle over UDP %s:%s\n' "$DEST" "$DELTA_PORT"
python3 "$SCRIPT_DIR/../host-tools/host_sat_delta_bundle_send.py" \
  --bundle-dir "$BUNDLE_DIR" \
  --dest "$DEST" \
  --port "$DELTA_PORT" \
  --chunk-size "$DELTA_CHUNK_SIZE" \
  --rate-bps "$RATE_BPS" \
  --timeout "$ACK_TIMEOUT" \
  --finalize-timeout "$FINALIZE_TIMEOUT"

if [[ "$USE_SSH" -eq 1 ]]; then
  printf '[step] validating final delta payload in VM\n'
  ssh_vm "$(remote_privileged "sat-updater validate current")"
  vm_sha="$(ssh_vm "$(remote_privileged "sha256sum /var/lib/sat-updater/staged/current/payload | cut -d ' ' -f 1")")"
  expected_sha="$(sha256_of "$TARGET_PAYLOAD")"
  if [[ "$vm_sha" != "$expected_sha" ]]; then
    echo "final payload sha mismatch: expected $expected_sha got $vm_sha" >&2
    exit 1
  fi
  if [[ "$ACTIVATE_PAYLOAD" -eq 1 ]]; then
    target_version="$(activate_staged_payload "delta payload" 1 | tail -1)"
    if [[ "$target_version" != "2.0.0" ]]; then
      echo "target activation version mismatch: expected 2.0.0 got $target_version" >&2
      exit 1
    fi
    wait_for_active_payload "2.0.0"
  fi
  ssh_vm "$(remote_privileged "sat-updater status")"
fi

printf '[done] delta UDP update test passed update_id=%s\n' "$DELTA_ID"
