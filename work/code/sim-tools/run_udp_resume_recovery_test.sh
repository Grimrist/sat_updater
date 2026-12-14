#!/usr/bin/env bash
# QEMU recovery test for full and differential UDP updates.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"

DEST="${DEST:-127.0.0.1}"
SSH_HOST="${SSH_HOST:-127.0.0.1}"
SSH_PORT="${SSH_PORT:-2222}"
SSH_USER="${SSH_USER:-root}"
UPDATE_PORT="${UPDATE_PORT:-40500}"
DELTA_PORT="${DELTA_PORT:-40501}"
TARGET="${TARGET:-qemux86-64}"
PARTIAL_CHUNKS="${PARTIAL_CHUNKS:-4}"
CHUNK_SIZE="${CHUNK_SIZE:-256}"
DELTA_CHUNK_SIZE="${DELTA_CHUNK_SIZE:-64}"
ACK_TIMEOUT="${ACK_TIMEOUT:-2}"
FINALIZE_TIMEOUT="${FINALIZE_TIMEOUT:-60}"
ITERATIONS="${ITERATIONS:-1}"
RANDOMIZE_FAULTS="${RANDOMIZE_FAULTS:-0}"
FAULT_SEED="${FAULT_SEED:-424242}"
OUTPUT_DIR=""

usage() {
  cat <<EOF
Usage: work/code/sim-tools/run_udp_resume_recovery_test.sh [options]

Runs both full and delta recovery tests against an already-running QEMU VM.
Each first contact stops after a selected number of acknowledged chunks. While
the receiver is stopped, one persisted chunk is corrupted. The receiver is
then restarted and a new sender process must skip every valid chunk, retransmit
the corrupted and missing chunks, finalize, and pass integrity checks.

Options:
  --iterations N             Independent full+delta recovery pairs (default: $ITERATIONS)
  --randomize-faults         Seeded-random interruption point and corrupt chunk
  --seed N                   Base seed for randomized faults (default: $FAULT_SEED)
  --output-dir DIR           Results directory (default: timestamped local-artifacts dir)
  --partial-chunks N         Chunks sent in deterministic first contacts (default: $PARTIAL_CHUNKS)
  --chunk-size N             Full-update chunk size (default: $CHUNK_SIZE)
  --delta-chunk-size N       Delta file chunk size (default: $DELTA_CHUNK_SIZE)
  --finalize-timeout SEC     Finalization ACK timeout (default: $FINALIZE_TIMEOUT)
  --ssh-host HOST            QEMU SSH host (default: $SSH_HOST)
  --ssh-port PORT            QEMU forwarded SSH port (default: $SSH_PORT)
  --ssh-user USER            QEMU SSH user (default: $SSH_USER)
  --dest HOST                UDP destination (default: $DEST)
  --target MACHINE           Manifest target (default: $TARGET)
  -h, --help                 Show this help
EOF
}

while [[ "$#" -gt 0 ]]; do
  case "$1" in
    --iterations) ITERATIONS="$2"; shift 2 ;;
    --randomize-faults) RANDOMIZE_FAULTS=1; shift ;;
    --seed) FAULT_SEED="$2"; shift 2 ;;
    --output-dir) OUTPUT_DIR="$2"; shift 2 ;;
    --partial-chunks) PARTIAL_CHUNKS="$2"; shift 2 ;;
    --chunk-size) CHUNK_SIZE="$2"; shift 2 ;;
    --delta-chunk-size) DELTA_CHUNK_SIZE="$2"; shift 2 ;;
    --finalize-timeout) FINALIZE_TIMEOUT="$2"; shift 2 ;;
    --ssh-host) SSH_HOST="$2"; shift 2 ;;
    --ssh-port) SSH_PORT="$2"; shift 2 ;;
    --ssh-user) SSH_USER="$2"; shift 2 ;;
    --dest) DEST="$2"; shift 2 ;;
    --target) TARGET="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

case "$ITERATIONS" in
  ''|*[!0-9]*) echo "--iterations must be an integer" >&2; exit 2 ;;
esac
case "$PARTIAL_CHUNKS" in
  ''|*[!0-9]*) echo "--partial-chunks must be an integer" >&2; exit 2 ;;
esac
case "$FAULT_SEED" in
  ''|*[!0-9]*) echo "--seed must be a non-negative integer" >&2; exit 2 ;;
esac
if (( ITERATIONS < 1 )); then
  echo "--iterations must be at least 1" >&2
  exit 2
fi
if (( PARTIAL_CHUNKS < 2 )); then
  echo "--partial-chunks must be at least 2 so one valid and one corrupted chunk remain" >&2
  exit 2
fi

RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)-$$"
if [[ -z "$OUTPUT_DIR" ]]; then
  if (( ITERATIONS > 1 )); then
    OUTPUT_DIR="$REPO_ROOT/work/local-artifacts/resume-recovery-campaign-$RUN_ID"
  else
    OUTPUT_DIR="$REPO_ROOT/work/local-artifacts/resume-recovery-$RUN_ID"
  fi
fi
mkdir -p "$OUTPUT_DIR"

if (( ITERATIONS > 1 )); then
  printf '[campaign] iterations=%s output_dir=%s\n' "$ITERATIONS" "$OUTPUT_DIR"
  for ((iteration = 1; iteration <= ITERATIONS; iteration++)); do
    run_dir="$OUTPUT_DIR/run-$(printf '%03d' "$iteration")"
    iteration_seed=$((FAULT_SEED + iteration - 1))
    child_fault_args=(--seed "$iteration_seed")
    if (( RANDOMIZE_FAULTS == 1 )); then
      child_fault_args+=(--randomize-faults)
    fi
    mkdir -p "$run_dir"
    printf '[campaign] starting iteration %s/%s seed=%s randomized=%s\n' \
      "$iteration" "$ITERATIONS" "$iteration_seed" "$RANDOMIZE_FAULTS"
    "$0" \
      --iterations 1 \
      "${child_fault_args[@]}" \
      --output-dir "$run_dir" \
      --partial-chunks "$PARTIAL_CHUNKS" \
      --chunk-size "$CHUNK_SIZE" \
      --delta-chunk-size "$DELTA_CHUNK_SIZE" \
      --finalize-timeout "$FINALIZE_TIMEOUT" \
      --ssh-host "$SSH_HOST" \
      --ssh-port "$SSH_PORT" \
      --ssh-user "$SSH_USER" \
      --dest "$DEST" \
      --target "$TARGET" \
      2>&1 | tee "$run_dir/console.log"
  done

  python3 - "$OUTPUT_DIR" "$ITERATIONS" "$RANDOMIZE_FAULTS" "$FAULT_SEED" <<'PY'
import json
import statistics
import sys
from pathlib import Path

root = Path(sys.argv[1])
expected_runs = int(sys.argv[2])
randomized_faults = bool(int(sys.argv[3]))
base_seed = int(sys.argv[4])
summaries = [
    json.loads(path.read_text(encoding="utf-8"))
    for path in sorted(root.glob("run-*/summary.json"))
]
if len(summaries) != expected_runs:
    raise SystemExit(
        f"expected {expected_runs} run summaries, found {len(summaries)}"
    )

def aggregate(strategy: str) -> dict[str, float | int]:
    records = [summary[strategy] for summary in summaries]
    total_key = (
        "total_payload_chunks" if strategy == "full" else "total_bundle_data_chunks"
    )
    return {
        "runs": len(records),
        "successes": sum(summary["result"] == "PASS" for summary in summaries),
        "data_chunks": records[0][total_key],
        "first_contact_chunks_mean": statistics.fmean(
            record["first_contact_chunks"] for record in records
        ),
        "first_contact_chunks_min": min(
            record["first_contact_chunks"] for record in records
        ),
        "first_contact_chunks_max": max(
            record["first_contact_chunks"] for record in records
        ),
        "verified_chunks_reused_mean": statistics.fmean(
            record["verified_chunks_reused"] for record in records
        ),
        "verified_chunks_reused_min": min(
            record["verified_chunks_reused"] for record in records
        ),
        "verified_chunks_reused_max": max(
            record["verified_chunks_reused"] for record in records
        ),
        "second_contact_chunks_sent_mean": statistics.fmean(
            record["second_contact_chunks_sent"] for record in records
        ),
        "second_contact_chunks_sent_min": min(
            record["second_contact_chunks_sent"] for record in records
        ),
        "second_contact_chunks_sent_max": max(
            record["second_contact_chunks_sent"] for record in records
        ),
        "total_packet_bytes_sent_mean": statistics.fmean(
            record["total_packet_bytes_sent"] for record in records
        ),
        "second_contact_duration_sec_mean": statistics.fmean(
            record["second_contact_duration_sec"] for record in records
        ),
    }

campaign = {
    "result": "PASS",
    "iterations": expected_runs,
    "recovery_trials": expected_runs * 2,
    "randomized_faults": randomized_faults,
    "base_seed": base_seed,
    "run_seeds": [summary["fault_seed"] for summary in summaries],
    "faults_per_trial": [
        "sender session interrupted",
        "receiver restarted",
        "one persisted chunk corrupted",
    ],
    "full": aggregate("full"),
    "delta": aggregate("delta"),
}
(root / "campaign_summary.json").write_text(
    json.dumps(campaign, indent=2, sort_keys=True) + "\n", encoding="utf-8"
)
print(json.dumps(campaign, indent=2, sort_keys=True))
PY

  printf '[done] recovery campaign passed: %s full + %s delta trials\n' \
    "$ITERATIONS" "$ITERATIONS"
  printf '[done] campaign summary: %s/campaign_summary.json\n' "$OUTPUT_DIR"
  exit 0
fi

FULL_ID="resume-full-$RUN_ID"
DELTA_ID="resume-delta-$RUN_ID"
KEY_ID="resume-recovery-test"
PRIVATE_KEY="$OUTPUT_DIR/$KEY_ID.private.pem"
PUBLIC_KEY="$OUTPUT_DIR/$KEY_ID.pub"
BASE_PAYLOAD="$OUTPUT_DIR/base.payload"
TARGET_PAYLOAD="$OUTPUT_DIR/target.payload"
BUNDLE_DIR="$OUTPUT_DIR/delta-bundle"

KEYGEN="$REPO_ROOT/work/code/manifest-signature/build/sat-manifest-keygen"
SIGN="$REPO_ROOT/work/code/manifest-signature/build/sat-manifest-sign"
FULL_SENDER="$REPO_ROOT/work/code/host-tools/host_sat_update_send.py"
DELTA_SENDER="$REPO_ROOT/work/code/host-tools/host_sat_delta_bundle_send.py"
DELTA_BUILD="$REPO_ROOT/work/code/delta-update/tools/sat-delta-build.py"

SSH_OPTS=(
  -F /dev/null
  -o BatchMode=yes
  -o ConnectTimeout=10
  -o StrictHostKeyChecking=no
  -o UserKnownHostsFile=/dev/null
  -o LogLevel=ERROR
  -p "$SSH_PORT"
)

ssh_vm() {
  ssh "${SSH_OPTS[@]}" "$SSH_USER@$SSH_HOST" "$@"
}

require_file() {
  [[ -x "$1" ]] || { echo "required executable not found: $1" >&2; exit 1; }
}

seeded_randint() {
  local label="$1"
  local minimum="$2"
  local maximum="$3"
  python3 - "$FAULT_SEED" "$label" "$minimum" "$maximum" <<'PY'
import random
import sys

seed, label = sys.argv[1], sys.argv[2]
minimum, maximum = int(sys.argv[3]), int(sys.argv[4])
if minimum > maximum:
    raise SystemExit(f"invalid random range: {minimum}..{maximum}")
print(random.Random(f"{seed}:{label}").randint(minimum, maximum))
PY
}

printf '[info] checking QEMU SSH at %s@%s:%s\n' "$SSH_USER" "$SSH_HOST" "$SSH_PORT"
ssh_vm true

make -C "$REPO_ROOT/work/code/manifest-signature" all >/dev/null
require_file "$KEYGEN"
require_file "$SIGN"
require_file "$FULL_SENDER"
require_file "$DELTA_SENDER"
require_file "$DELTA_BUILD"

"$KEYGEN" "$PRIVATE_KEY" "$PUBLIC_KEY" >/dev/null

# Deterministic payloads: the delta target changes a sparse subset of records.
awk 'BEGIN { for (i = 1; i <= 512; i++) printf "record-%04d calibration=baseline telemetry=%08d padding=abcdefghijklmnopqrstuvwxyz0123456789\n", i, i * 17 }' \
  > "$BASE_PAYLOAD"
awk 'BEGIN { for (i = 1; i <= 512; i++) { value = i * 17; if (i % 37 == 0) value += 9000; printf "record-%04d calibration=baseline telemetry=%08d padding=abcdefghijklmnopqrstuvwxyz0123456789\n", i, value } }' \
  > "$TARGET_PAYLOAD"

payload_bytes="$(wc -c < "$BASE_PAYLOAD")"
FULL_TOTAL_CHUNKS=$(((payload_bytes + CHUNK_SIZE - 1) / CHUNK_SIZE))
FULL_FIRST_CHUNKS="$PARTIAL_CHUNKS"
FULL_CORRUPT_INDEX=1
if (( RANDOMIZE_FAULTS == 1 )); then
  full_min=$(((FULL_TOTAL_CHUNKS + 9) / 10))
  full_max=$((FULL_TOTAL_CHUNKS * 9 / 10))
  if (( full_min < 2 )); then full_min=2; fi
  if (( full_max >= FULL_TOTAL_CHUNKS )); then full_max=$((FULL_TOTAL_CHUNKS - 1)); fi
  FULL_FIRST_CHUNKS="$(seeded_randint full-stop "$full_min" "$full_max")"
  FULL_CORRUPT_INDEX="$(seeded_randint full-corrupt 0 $((FULL_FIRST_CHUNKS - 1)))"
fi
if (( FULL_FIRST_CHUNKS >= FULL_TOTAL_CHUNKS )); then
  echo "full first contact must stop before all $FULL_TOTAL_CHUNKS chunks are sent" >&2
  exit 2
fi
printf -v FULL_CORRUPT_PART '%06d.part' "$FULL_CORRUPT_INDEX"
printf '[info] fault_seed=%s randomized=%s full_stop=%s/%s full_corrupt_index=%s\n' \
  "$FAULT_SEED" "$RANDOMIZE_FAULTS" "$FULL_FIRST_CHUNKS" "$FULL_TOTAL_CHUNKS" \
  "$FULL_CORRUPT_INDEX"

printf '[step] installing disposable trusted key in QEMU\n'
ssh_vm "mkdir -p /etc/sat-updater/trusted.d && cat > /etc/sat-updater/trusted.d/$KEY_ID.pub && chmod 0644 /etc/sat-updater/trusted.d/$KEY_ID.pub" \
  < "$PUBLIC_KEY"

printf '[step] starting clean receiver processes\n'
ssh_vm "rm -rf /var/spool/sat-updater/network/$FULL_ID /var/spool/sat-updater/incoming/chunks/$FULL_ID /var/spool/sat-delta-updater/network/$DELTA_ID; systemctl restart sat-updater.service; systemctl restart sat-net-update-receiver.service sat-delta-bundle-receiver.service"

FULL_COMMON=(
  python3 "$FULL_SENDER"
  --payload "$BASE_PAYLOAD"
  --update-id "$FULL_ID"
  --version 1.0.0
  --target "$TARGET"
  --key-id "$KEY_ID"
  --signing-key "$PRIVATE_KEY"
  --sign-tool "$SIGN"
  --dest "$DEST"
  --port "$UPDATE_PORT"
  --chunk-size "$CHUNK_SIZE"
  --rate-bps 0
  --timeout "$ACK_TIMEOUT"
  --finalize-timeout "$FINALIZE_TIMEOUT"
  --resume
)

printf '[step] full update: first contact, stop after %s chunks\n' "$FULL_FIRST_CHUNKS"
"${FULL_COMMON[@]}" \
  --stop-after-chunks "$FULL_FIRST_CHUNKS" \
  --metrics-json "$OUTPUT_DIR/full-partial.json" \
  | tee "$OUTPUT_DIR/full-partial.log"

python3 - "$OUTPUT_DIR/full-partial.json" "$FULL_FIRST_CHUNKS" <<'PY'
import json
import sys
from pathlib import Path

metrics = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
expected = int(sys.argv[2])
assert metrics["stopped_early"] is True, metrics
assert metrics["chunks_sent"] == expected, metrics
assert metrics["chunks"] > expected, metrics
PY

printf '[step] full update: stop receiver, corrupt persisted chunk %s, restart\n' \
  "$FULL_CORRUPT_INDEX"
ssh_vm "systemctl stop sat-net-update-receiver.service; test -f /var/spool/sat-updater/incoming/chunks/$FULL_ID/$FULL_CORRUPT_PART; printf 'corrupted-full-chunk\n' > /var/spool/sat-updater/incoming/chunks/$FULL_ID/$FULL_CORRUPT_PART; systemctl start sat-net-update-receiver.service"

printf '[step] full update: second contact resumes and finalizes\n'
"${FULL_COMMON[@]}" \
  --metrics-json "$OUTPUT_DIR/full-resumed.json" \
  | tee "$OUTPUT_DIR/full-resumed.log"

expected_base_sha="$(sha256sum "$BASE_PAYLOAD" | cut -d ' ' -f 1)"
actual_base_sha="$(ssh_vm "sha256sum /var/lib/sat-updater/staged/current/payload | cut -d ' ' -f 1" | tr -d '\r')"
[[ "$actual_base_sha" == "$expected_base_sha" ]] || {
  echo "full recovery SHA-256 mismatch: expected=$expected_base_sha actual=$actual_base_sha" >&2
  exit 1
}
ssh_vm "sat-updater validate current" | tee "$OUTPUT_DIR/full-validation.log"

printf '[step] building signed delta bundle from recovered full payload\n'
python3 "$DELTA_BUILD" \
  --base "$BASE_PAYLOAD" \
  --target-payload "$TARGET_PAYLOAD" \
  --bundle-dir "$BUNDLE_DIR" \
  --update-id "$DELTA_ID" \
  --version 2.0.0 \
  --target "$TARGET" \
  --security-version 2 \
  --compression gzip \
  --block-size 256 \
  --key-id "$KEY_ID" \
  --signing-key "$PRIVATE_KEY" \
  --sign-tool "$SIGN" \
  | tee "$OUTPUT_DIR/delta-build.log"

DELTA_TOTAL_CHUNKS="$(python3 - "$BUNDLE_DIR" "$DELTA_CHUNK_SIZE" <<'PY'
import sys
from pathlib import Path

bundle = Path(sys.argv[1])
chunk_size = int(sys.argv[2])
values = {}
for line in (bundle / "manifest").read_text(encoding="ascii").splitlines():
    if "=" in line:
        key, value = line.split("=", 1)
        values[key] = value
names = [
    values.get("PAYLOAD_MANIFEST", "payload.manifest"),
    values.get("PAYLOAD_MANIFEST", "payload.manifest") + ".sig",
    values["PATCH"],
]
print(sum(max(1, (path.stat().st_size + chunk_size - 1) // chunk_size)
          for path in (bundle / name for name in names)))
PY
)"
DELTA_FIRST_CHUNKS="$PARTIAL_CHUNKS"
if (( RANDOMIZE_FAULTS == 1 )); then
  delta_min=$(((DELTA_TOTAL_CHUNKS + 9) / 10))
  delta_max=$((DELTA_TOTAL_CHUNKS * 9 / 10))
  if (( delta_min < 2 )); then delta_min=2; fi
  if (( delta_max >= DELTA_TOTAL_CHUNKS )); then delta_max=$((DELTA_TOTAL_CHUNKS - 1)); fi
  DELTA_FIRST_CHUNKS="$(seeded_randint delta-stop "$delta_min" "$delta_max")"
fi
if (( DELTA_FIRST_CHUNKS >= DELTA_TOTAL_CHUNKS )); then
  echo "delta first contact must stop before all $DELTA_TOTAL_CHUNKS chunks are sent" >&2
  exit 2
fi
printf '[info] fault_seed=%s randomized=%s delta_stop=%s/%s\n' \
  "$FAULT_SEED" "$RANDOMIZE_FAULTS" "$DELTA_FIRST_CHUNKS" "$DELTA_TOTAL_CHUNKS"

DELTA_COMMON=(
  python3 "$DELTA_SENDER"
  --bundle-dir "$BUNDLE_DIR"
  --dest "$DEST"
  --port "$DELTA_PORT"
  --chunk-size "$DELTA_CHUNK_SIZE"
  --rate-bps 0
  --timeout "$ACK_TIMEOUT"
  --finalize-timeout "$FINALIZE_TIMEOUT"
  --resume
)

printf '[step] delta update: first contact, stop after %s chunks\n' "$DELTA_FIRST_CHUNKS"
"${DELTA_COMMON[@]}" \
  --stop-after-chunks "$DELTA_FIRST_CHUNKS" \
  --metrics-json "$OUTPUT_DIR/delta-partial.json" \
  | tee "$OUTPUT_DIR/delta-partial.log"

python3 - "$OUTPUT_DIR/delta-partial.json" "$DELTA_FIRST_CHUNKS" <<'PY'
import json
import sys
from pathlib import Path

metrics = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
expected = int(sys.argv[2])
assert metrics["stopped_early"] is True, metrics
assert metrics["chunks_sent"] == expected, metrics
assert metrics["chunks"] - 2 > expected, metrics
PY

mapfile -t delta_persisted_parts < <(
  ssh_vm "find /var/spool/sat-delta-updater/network/$DELTA_ID/chunks -type f -name '*.part' | sort"
)
if (( ${#delta_persisted_parts[@]} != DELTA_FIRST_CHUNKS )); then
  echo "expected $DELTA_FIRST_CHUNKS persisted delta chunks, found ${#delta_persisted_parts[@]}" >&2
  exit 1
fi
DELTA_CORRUPT_ORDINAL=1
if (( RANDOMIZE_FAULTS == 1 )); then
  DELTA_CORRUPT_ORDINAL="$(seeded_randint delta-corrupt 0 $((DELTA_FIRST_CHUNKS - 1)))"
fi
DELTA_CORRUPT_PATH="${delta_persisted_parts[$DELTA_CORRUPT_ORDINAL]}"
DELTA_CORRUPT_RELATIVE="${DELTA_CORRUPT_PATH#*/chunks/}"
printf '[step] delta update: stop receiver, corrupt persisted chunk %s, restart\n' \
  "$DELTA_CORRUPT_RELATIVE"
ssh_vm "systemctl stop sat-delta-bundle-receiver.service; test -f '$DELTA_CORRUPT_PATH'; printf 'corrupted-delta-chunk\n' > '$DELTA_CORRUPT_PATH'; systemctl start sat-delta-bundle-receiver.service"

printf '[step] delta update: second contact resumes and finalizes\n'
"${DELTA_COMMON[@]}" \
  --metrics-json "$OUTPUT_DIR/delta-resumed.json" \
  | tee "$OUTPUT_DIR/delta-resumed.log"

expected_target_sha="$(sha256sum "$TARGET_PAYLOAD" | cut -d ' ' -f 1)"
actual_target_sha="$(ssh_vm "sha256sum /var/lib/sat-updater/staged/current/payload | cut -d ' ' -f 1" | tr -d '\r')"
[[ "$actual_target_sha" == "$expected_target_sha" ]] || {
  echo "delta recovery SHA-256 mismatch: expected=$expected_target_sha actual=$actual_target_sha" >&2
  exit 1
}
ssh_vm "sat-updater validate current" | tee "$OUTPUT_DIR/delta-validation.log"

python3 - \
  "$OUTPUT_DIR/full-partial.json" "$OUTPUT_DIR/full-resumed.json" \
  "$OUTPUT_DIR/delta-partial.json" "$OUTPUT_DIR/delta-resumed.json" \
  "$OUTPUT_DIR/summary.json" "$FULL_FIRST_CHUNKS" "$DELTA_FIRST_CHUNKS" \
  "$FAULT_SEED" "$RANDOMIZE_FAULTS" "$FULL_CORRUPT_INDEX" \
  "$DELTA_CORRUPT_RELATIVE" <<'PY'
import json
import sys
from pathlib import Path

full_partial, full_resumed, delta_partial, delta_resumed = [
    json.loads(Path(path).read_text(encoding="utf-8")) for path in sys.argv[1:5]
]
summary_path = Path(sys.argv[5])
full_first_chunks = int(sys.argv[6])
delta_first_chunks = int(sys.argv[7])
fault_seed = int(sys.argv[8])
randomized_faults = bool(int(sys.argv[9]))
full_corrupt_index = int(sys.argv[10])
delta_corrupt_chunk = sys.argv[11]
full_expected_resumed = full_first_chunks - 1
delta_expected_resumed = delta_first_chunks - 1

assert full_resumed["resumed_chunks"] == full_expected_resumed, full_resumed
assert full_resumed["chunks_sent"] == full_resumed["chunks"] - full_expected_resumed, full_resumed
assert delta_resumed["resumed_chunks"] == delta_expected_resumed, delta_resumed
assert delta_resumed["chunks_sent"] == delta_resumed["chunks"] - 2 - delta_expected_resumed, delta_resumed

summary = {
    "result": "PASS",
    "fault_seed": fault_seed,
    "randomized_faults": randomized_faults,
    "faults": ["sender session interrupted", "receiver restarted", "one persisted chunk corrupted"],
    "full": {
        "first_contact_chunks": full_partial["chunks_sent"],
        "corrupted_chunk_index": full_corrupt_index,
        "verified_chunks_reused": full_resumed["resumed_chunks"],
        "second_contact_chunks_sent": full_resumed["chunks_sent"],
        "total_payload_chunks": full_resumed["chunks"],
        "total_packet_bytes_sent": (
            full_partial["packet_bytes_sent"] + full_resumed["packet_bytes_sent"]
        ),
        "second_contact_duration_sec": full_resumed["duration_sec"],
    },
    "delta": {
        "first_contact_chunks": delta_partial["chunks_sent"],
        "corrupted_chunk": delta_corrupt_chunk,
        "verified_chunks_reused": delta_resumed["resumed_chunks"],
        "second_contact_chunks_sent": delta_resumed["chunks_sent"],
        "total_bundle_data_chunks": delta_resumed["chunks"] - 2,
        "total_packet_bytes_sent": (
            delta_partial["packet_bytes_sent"] + delta_resumed["packet_bytes_sent"]
        ),
        "second_contact_duration_sec": delta_resumed["duration_sec"],
    },
}
summary_path.write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print(json.dumps(summary, indent=2, sort_keys=True))
PY

printf '[done] full and delta interrupted-session recovery tests passed\n'
printf '[done] results: %s\n' "$OUTPUT_DIR"
