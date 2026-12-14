#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
MEASURE="$SCRIPT_DIR/measure_updater_metrics.py"
PLOT="$SCRIPT_DIR/plot_updater_metrics.py"
HOST_TC="$SCRIPT_DIR/../sim-tools/host_uplink_tc.sh"

PYTHON="${PYTHON:-python3}"
ITERATIONS=""
OUTPUT_ROOT=""
PROFILES="p0,p1,p2"
STRATEGIES="full,delta"
COMPRESSIONS="gzip,xz,none"
COMMAND_TIMEOUT="420"
MIN_TARGET_FREE_KB="32768"
KEEP_ARTIFACTS=0
DRY_RUN=0
FORCE=0
USE_HOST_TC=1
HOST_TC_IFACE="lo"
HOST_TC_DESTINATION="127.0.0.1"
HOST_TC_PORTS="40500,40501"
HOST_TC_BURST="1600b"
HOST_TC_LATENCY="2500ms"
HOST_TC_DELAY="0ms"
HOST_TC_JITTER="0ms"
HOST_TC_SEED="424242"
SUDO_BIN="${SUDO_BIN:-sudo}"
HOST_TC_ACTIVE=0
EXTRA_ARGS=()

usage() {
    cat <<'EOF'
Usage:
  work/code/metrics/run_metrics_link_profiles.sh --iterations N [options] [-- extra measurement args]

Runs the updater metrics harness once for each selected link profile. By
default, P1 and P2 use host-side tc on the QEMU UDP forwarding ports while the
Python senders run with --rate-bps 0 --loss 0:
  p0  Baseline lab:               no qdisc, 2.0 s timeout, 20 retries
  p1  Nominal constrained uplink: 9600 bit/s, 2% random loss, 3.0 s, 60 retries
  p2  Degraded contact:           9600 bit/s, 8% random loss, 4.0 s, 100 retries

Options:
  --iterations N        Iterations per selected profile. Required.
  --output-root DIR     Campaign output root. Defaults under work/local-artifacts/.
  --profiles LIST       Comma-separated profile IDs: p0,p1,p2. Default: p0,p1,p2.
  --strategies LIST     Measurement strategies. Default: full,delta.
  --compressions LIST   Delta compression modes. Default: gzip,xz,none.
  --command-timeout S   Per-command timeout passed to the harness. Default: 420.
  --min-target-free-kb N
                        Abort before a scenario below this target free space.
                        Default: 32768.
  --keep-artifacts      Keep per-scenario iter-* directories.
  --force               Allow writing over an existing profile result CSV.
  --dry-run             Print commands and write the campaign index, but do not run.
  --sender-impairment   Use the legacy Python sender pacing/loss instead of host tc.
  --host-tc-iface DEV   Host interface carrying target traffic. Default: lo.
  --host-tc-dst-ip ADDR Destination IPv4 address to shape. Default: 127.0.0.1.
  --host-tc-ports LIST  UDP destination ports to shape. Default: 40500,40501.
  --host-tc-burst SIZE  TBF burst. Default: 1600b.
  --host-tc-latency T   TBF latency. Default: 2500ms.
  --host-tc-delay T     netem delay. Default: 0ms.
  --host-tc-jitter T    netem jitter. Default: 0ms.
  --host-tc-seed N      netem random seed. Default: 424242.
  --sudo-bin PATH       Privilege command used for host tc. Default: sudo.
  -h, --help            Show this help.

Examples:
  work/code/metrics/run_metrics_link_profiles.sh --iterations 30

  work/code/metrics/run_metrics_link_profiles.sh \
    --iterations 30 \
    --output-root work/local-artifacts/metrics-link-profiles-finalize15-30

  work/code/metrics/run_metrics_link_profiles.sh --iterations 10 --profiles p1,p2 -- --seed 9001
EOF
}

die() {
    echo "error: $*" >&2
    exit 2
}

require_value() {
    local opt="$1"
    local value="${2:-}"
    [[ -n "$value" ]] || die "$opt requires a value"
}

quote_command() {
    local sep=""
    local arg
    for arg in "$@"; do
        printf '%s%q' "$sep" "$arg"
        sep=" "
    done
    printf '\n'
}

host_tc_privileged_command() {
    if [[ "$(id -u)" -eq 0 ]]; then
        printf '%s\0' "$@"
    else
        printf '%s\0' "$SUDO_BIN" "$@"
    fi
}

run_host_tc() {
    local -a command=()
    mapfile -d '' -t command < <(host_tc_privileged_command "$HOST_TC" "$@")
    "${command[@]}"
}

cleanup_host_tc() {
    if [[ "$HOST_TC_ACTIVE" -eq 1 ]]; then
        echo "[cleanup] removing host tc profile from $HOST_TC_IFACE"
        run_host_tc stop --iface "$HOST_TC_IFACE" || \
            echo "warning: host tc cleanup failed; run sudo $HOST_TC stop --iface $HOST_TC_IFACE" >&2
        HOST_TC_ACTIVE=0
    fi
}
trap cleanup_host_tc EXIT

profile_label() {
    case "$1" in
        p0) echo "p0-baseline-lab" ;;
        p1) echo "p1-nominal-9600bps-2pct-loss" ;;
        p2) echo "p2-degraded-9600bps-8pct-loss" ;;
        *) die "unknown profile '$1'; expected p0, p1, or p2" ;;
    esac
}

profile_description() {
    case "$1" in
        p0) echo "Baseline lab" ;;
        p1) echo "Nominal constrained uplink" ;;
        p2) echo "Degraded contact" ;;
        *) die "unknown profile '$1'; expected p0, p1, or p2" ;;
    esac
}

profile_rate() {
    case "$1" in
        p0) echo "0" ;;
        p1|p2) echo "9600" ;;
        *) die "unknown profile '$1'; expected p0, p1, or p2" ;;
    esac
}

profile_loss() {
    case "$1" in
        p0) echo "0.0" ;;
        p1) echo "0.02" ;;
        p2) echo "0.08" ;;
        *) die "unknown profile '$1'; expected p0, p1, or p2" ;;
    esac
}

profile_tc_loss() {
    case "$1" in
        p0) echo "0%" ;;
        p1) echo "2%" ;;
        p2) echo "8%" ;;
        *) die "unknown profile '$1'; expected p0, p1, or p2" ;;
    esac
}

profile_timeout() {
    case "$1" in
        p0) echo "2.0" ;;
        p1) echo "3.0" ;;
        p2) echo "4.0" ;;
        *) die "unknown profile '$1'; expected p0, p1, or p2" ;;
    esac
}

profile_retries() {
    case "$1" in
        p0) echo "20" ;;
        p1) echo "60" ;;
        p2) echo "100" ;;
        *) die "unknown profile '$1'; expected p0, p1, or p2" ;;
    esac
}

append_index_command() {
    local index_file="$1"
    local heading="$2"
    shift 2
    {
        echo
        echo "### $heading"
        echo
        echo '```sh'
        quote_command "$@"
        echo '```'
    } >> "$index_file"
}

while (($#)); do
    case "$1" in
        --iterations)
            require_value "$1" "${2:-}"
            ITERATIONS="$2"
            shift 2
            ;;
        --output-root)
            require_value "$1" "${2:-}"
            OUTPUT_ROOT="$2"
            shift 2
            ;;
        --profiles)
            require_value "$1" "${2:-}"
            PROFILES="$2"
            shift 2
            ;;
        --strategies)
            require_value "$1" "${2:-}"
            STRATEGIES="$2"
            shift 2
            ;;
        --compressions)
            require_value "$1" "${2:-}"
            COMPRESSIONS="$2"
            shift 2
            ;;
        --command-timeout)
            require_value "$1" "${2:-}"
            COMMAND_TIMEOUT="$2"
            shift 2
            ;;
        --min-target-free-kb)
            require_value "$1" "${2:-}"
            MIN_TARGET_FREE_KB="$2"
            shift 2
            ;;
        --keep-artifacts)
            KEEP_ARTIFACTS=1
            shift
            ;;
        --force)
            FORCE=1
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --sender-impairment)
            USE_HOST_TC=0
            shift
            ;;
        --host-tc-iface)
            require_value "$1" "${2:-}"
            HOST_TC_IFACE="$2"
            shift 2
            ;;
        --host-tc-dst-ip)
            require_value "$1" "${2:-}"
            HOST_TC_DESTINATION="$2"
            shift 2
            ;;
        --host-tc-ports)
            require_value "$1" "${2:-}"
            HOST_TC_PORTS="$2"
            shift 2
            ;;
        --host-tc-burst)
            require_value "$1" "${2:-}"
            HOST_TC_BURST="$2"
            shift 2
            ;;
        --host-tc-latency)
            require_value "$1" "${2:-}"
            HOST_TC_LATENCY="$2"
            shift 2
            ;;
        --host-tc-delay)
            require_value "$1" "${2:-}"
            HOST_TC_DELAY="$2"
            shift 2
            ;;
        --host-tc-jitter)
            require_value "$1" "${2:-}"
            HOST_TC_JITTER="$2"
            shift 2
            ;;
        --host-tc-seed)
            require_value "$1" "${2:-}"
            HOST_TC_SEED="$2"
            shift 2
            ;;
        --sudo-bin)
            require_value "$1" "${2:-}"
            SUDO_BIN="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        --)
            shift
            EXTRA_ARGS+=("$@")
            break
            ;;
        *)
            die "unknown option '$1'"
            ;;
    esac
done

[[ -n "$ITERATIONS" ]] || die "--iterations is required"
[[ "$ITERATIONS" =~ ^[1-9][0-9]*$ ]] || die "--iterations must be a positive integer"
[[ "$MIN_TARGET_FREE_KB" =~ ^[0-9]+$ ]] || die "--min-target-free-kb must be a non-negative integer"
[[ -x "$MEASURE" || -f "$MEASURE" ]] || die "measurement tool not found: $MEASURE"
[[ -x "$PLOT" || -f "$PLOT" ]] || die "plot tool not found: $PLOT"

if [[ -z "$OUTPUT_ROOT" ]]; then
    OUTPUT_ROOT="work/local-artifacts/metrics-link-profiles-$(date -u +%Y%m%dT%H%M%SZ)"
fi

cd "$REPO_ROOT"
mkdir -p "$OUTPUT_ROOT"

INDEX_FILE="$OUTPUT_ROOT/campaign_index.md"
STARTED_UTC="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
IFS=',' read -r -a SELECTED_PROFILES <<< "$PROFILES"

{
    echo "# Metrics Link Profile Campaign"
    echo
    echo "- Started UTC: $STARTED_UTC"
    echo "- Iterations per profile: $ITERATIONS"
    echo "- Strategies: $STRATEGIES"
    echo "- Delta compressions: $COMPRESSIONS"
    echo "- Output root: $OUTPUT_ROOT"
    echo "- Dry run: $DRY_RUN"
    echo "- Target minimum free space: $MIN_TARGET_FREE_KB KiB"
    echo "- Impairment engine: $([[ "$USE_HOST_TC" -eq 1 ]] && echo 'host tc' || echo 'Python sender')"
    if [[ "$USE_HOST_TC" -eq 1 ]]; then
        echo "- Host tc interface: $HOST_TC_IFACE"
        echo "- Host tc destination IPv4: $HOST_TC_DESTINATION"
        echo "- Host tc UDP destination ports: $HOST_TC_PORTS"
        echo "- Host tc TBF burst / latency: $HOST_TC_BURST / $HOST_TC_LATENCY"
        echo "- Host tc delay / jitter / seed: $HOST_TC_DELAY / $HOST_TC_JITTER / $HOST_TC_SEED"
    fi
    echo
    echo "## Profiles"
    echo
    echo "| Profile | Description | impairment | rate_bps | loss | timeout | retries | Output |"
    echo "| --- | --- | --- | ---: | ---: | ---: | ---: | --- |"
} > "$INDEX_FILE"

VALIDATED_PROFILES=()
for profile in "${SELECTED_PROFILES[@]}"; do
    profile="${profile//[[:space:]]/}"
    [[ -n "$profile" ]] || continue

    label="$(profile_label "$profile")"
    description="$(profile_description "$profile")"
    rate_bps="$(profile_rate "$profile")"
    loss="$(profile_loss "$profile")"
    tc_loss="$(profile_tc_loss "$profile")"
    timeout="$(profile_timeout "$profile")"
    retries="$(profile_retries "$profile")"
    out_dir="$OUTPUT_ROOT/$label"

    if [[ -e "$out_dir/updater_metrics.csv" && "$FORCE" -ne 1 ]]; then
        die "$out_dir/updater_metrics.csv already exists; choose a new --output-root or pass --force"
    fi

    if [[ "$rate_bps" == "0" ]]; then
        impairment="none"
    elif [[ "$USE_HOST_TC" -eq 1 ]]; then
        impairment="host tc"
    else
        impairment="Python sender"
    fi
    echo "| $profile | $description | $impairment | $rate_bps | $tc_loss | $timeout | $retries | $out_dir |" >> "$INDEX_FILE"
    VALIDATED_PROFILES+=("$profile")
done
(( ${#VALIDATED_PROFILES[@]} > 0 )) || die "no profiles selected"

NEEDS_HOST_TC=0
if [[ "$USE_HOST_TC" -eq 1 ]]; then
    for profile in "${VALIDATED_PROFILES[@]}"; do
        if [[ "$(profile_rate "$profile")" != "0" ]]; then
            NEEDS_HOST_TC=1
            break
        fi
    done
fi

if [[ "$NEEDS_HOST_TC" -eq 1 ]]; then
    [[ -x "$HOST_TC" ]] || die "host tc helper is not executable: $HOST_TC"
    if [[ "$DRY_RUN" -eq 0 ]]; then
        if [[ "$(id -u)" -ne 0 ]]; then
            command -v "$SUDO_BIN" >/dev/null 2>&1 || die "sudo command not found: $SUDO_BIN"
            "$SUDO_BIN" -v
        fi
        # Remove only a stale qdisc previously owned by our helper, then verify
        # that the baseline does not inherit any unrelated root shaping.
        run_host_tc stop --iface "$HOST_TC_IFACE"
        run_host_tc check --iface "$HOST_TC_IFACE"
    fi
fi

{
    echo
    echo "## Commands"
} >> "$INDEX_FILE"

for profile in "${VALIDATED_PROFILES[@]}"; do
    label="$(profile_label "$profile")"
    rate_bps="$(profile_rate "$profile")"
    loss="$(profile_loss "$profile")"
    tc_loss="$(profile_tc_loss "$profile")"
    timeout="$(profile_timeout "$profile")"
    retries="$(profile_retries "$profile")"
    out_dir="$OUTPUT_ROOT/$label"

    sender_rate_bps="$rate_bps"
    sender_loss="$loss"
    tc_start_cmd=()
    tc_status_cmd=()
    tc_stop_cmd=()

    if [[ "$USE_HOST_TC" -eq 1 && "$rate_bps" != "0" ]]; then
        sender_rate_bps="0"
        sender_loss="0"
        mapfile -d '' -t tc_start_cmd < <(host_tc_privileged_command \
            "$HOST_TC" start \
            --iface "$HOST_TC_IFACE" \
            --dst-ip "$HOST_TC_DESTINATION" \
            --ports "$HOST_TC_PORTS" \
            --rate "${rate_bps}bit" \
            --burst "$HOST_TC_BURST" \
            --latency "$HOST_TC_LATENCY" \
            --loss "$tc_loss" \
            --delay "$HOST_TC_DELAY" \
            --jitter "$HOST_TC_JITTER" \
            --seed "$HOST_TC_SEED")
        mapfile -d '' -t tc_status_cmd < <(host_tc_privileged_command \
            "$HOST_TC" status --iface "$HOST_TC_IFACE")
        mapfile -d '' -t tc_stop_cmd < <(host_tc_privileged_command \
            "$HOST_TC" stop --iface "$HOST_TC_IFACE")

        append_index_command "$INDEX_FILE" "$label host tc start command" "${tc_start_cmd[@]}"
        append_index_command "$INDEX_FILE" "$label host tc stop command" "${tc_stop_cmd[@]}"
    fi

    cmd=(
        "$PYTHON" -u "$MEASURE"
        --iterations "$ITERATIONS"
        --strategies "$STRATEGIES"
        --compressions "$COMPRESSIONS"
        --rate-bps "$sender_rate_bps"
        --loss "$sender_loss"
        --timeout "$timeout"
        --retries "$retries"
        --command-timeout "$COMMAND_TIMEOUT"
        --min-target-free-kb "$MIN_TARGET_FREE_KB"
        --output-dir "$out_dir"
    )
    if [[ "$USE_HOST_TC" -eq 1 && "$rate_bps" != "0" ]]; then
        cmd+=(
            --record-host-tc
            --tc-iface "$HOST_TC_IFACE"
            --tc-destination "$HOST_TC_DESTINATION"
            --tc-ports "$HOST_TC_PORTS"
            --tc-rate "${rate_bps}bit"
            --tc-burst "$HOST_TC_BURST"
            --tc-latency "$HOST_TC_LATENCY"
            --tc-delay "$HOST_TC_DELAY"
            --tc-jitter "$HOST_TC_JITTER"
            --tc-random-loss "$tc_loss"
            --tc-seed "$HOST_TC_SEED"
        )
    fi
    if [[ "$KEEP_ARTIFACTS" -eq 1 ]]; then
        cmd+=(--keep-artifacts)
    fi
    cmd+=("${EXTRA_ARGS[@]}")

    append_index_command "$INDEX_FILE" "$label measurement command" "${cmd[@]}"

    echo "[profile] $label"
    if (( ${#tc_start_cmd[@]} > 0 )); then
        echo "[tc] $(quote_command "${tc_start_cmd[@]}")"
    fi
    echo "[cmd] $(quote_command "${cmd[@]}")"
    if [[ "$DRY_RUN" -eq 0 ]]; then
        mkdir -p "$out_dir"
        if (( ${#tc_start_cmd[@]} > 0 )); then
            HOST_TC_ACTIVE=1
            "${tc_start_cmd[@]}" | tee "$out_dir/host_tc_status_before.txt"
        fi

        "${cmd[@]}"

        if (( ${#tc_status_cmd[@]} > 0 )); then
            "${tc_status_cmd[@]}" > "$out_dir/host_tc_status_after.txt"
        fi

        plot_cmd=("$PYTHON" "$PLOT" "$out_dir/updater_metrics.csv" --out-dir "$out_dir/graphs")
        append_index_command "$INDEX_FILE" "$label plot command" "${plot_cmd[@]}"
        echo "[cmd] $(quote_command "${plot_cmd[@]}")"
        "${plot_cmd[@]}"

        if (( ${#tc_stop_cmd[@]} > 0 )); then
            "${tc_stop_cmd[@]}"
            HOST_TC_ACTIVE=0
        fi
    fi
done

if [[ "$DRY_RUN" -eq 0 ]]; then
    {
        echo
        echo "## Completed"
        echo
        echo "- Finished UTC: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    } >> "$INDEX_FILE"
fi

echo "[done] campaign index: $INDEX_FILE"
