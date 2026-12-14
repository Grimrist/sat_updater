#!/usr/bin/env bash
#
# Shape only a selected host-to-target UDP update path.
#
# For QEMU, user networking listens on 127.0.0.1:40500 and :40501. For HIL,
# the target is the Raspberry Pi's LAN address. A prio qdisc keeps all
# unselected traffic in an unshaped band; only packets matching the optional
# destination IPv4 address and selected UDP ports enter TBF + netem.

set -euo pipefail

ACTION="${1:-}"
if [[ -n "$ACTION" ]]; then
    shift
fi

IFACE="lo"
DESTINATION=""
PORTS="40500,40501"
RATE="9600bit"
BURST="1600b"
LATENCY="2500ms"
LOSS="0%"
DELAY="0ms"
JITTER="0ms"
SEED="424242"

ROOT_HANDLE="7100:"
SHAPED_CLASS="7100:3"
TBF_HANDLE="7110:"
NETEM_HANDLE="7120:"

usage() {
    cat <<'EOF'
Usage:
  sudo work/code/sim-tools/host_uplink_tc.sh start [options]
  sudo work/code/sim-tools/host_uplink_tc.sh stop [--iface IFACE]
  sudo work/code/sim-tools/host_uplink_tc.sh check [--iface IFACE]
  sudo work/code/sim-tools/host_uplink_tc.sh status [--iface IFACE]

Options:
  --iface IFACE       Host interface. Default: lo.
  --dst-ip ADDRESS    Match only this destination IPv4 address. Default: any.
  --ports LIST        Comma-separated UDP destination ports. Default: 40500,40501.
  --rate RATE         TBF rate. Default: 9600bit.
  --burst SIZE        TBF burst. Default: 1600b.
  --latency TIME      TBF maximum queueing latency. Default: 2500ms.
  --loss PERCENT      Independent random packet loss. Default: 0%.
  --delay TIME        Fixed netem delay. Default: 0ms.
  --jitter TIME       Delay variation. Default: 0ms.
  --seed INTEGER      netem random seed. Default: 424242.
  -h, --help          Show this help.

The script refuses to replace an existing non-default root qdisc. It records
ownership under /run and removes only a qdisc installed by this script.
EOF
}

die() {
    echo "error: $*" >&2
    exit 2
}

require_value() {
    local option="$1"
    local value="${2:-}"
    [[ -n "$value" ]] || die "$option requires a value"
}

while (($#)); do
    case "$1" in
        --iface)
            require_value "$1" "${2:-}"
            IFACE="$2"
            shift 2
            ;;
        --dst-ip)
            require_value "$1" "${2:-}"
            DESTINATION="$2"
            shift 2
            ;;
        --ports)
            require_value "$1" "${2:-}"
            PORTS="$2"
            shift 2
            ;;
        --rate)
            require_value "$1" "${2:-}"
            RATE="$2"
            shift 2
            ;;
        --burst)
            require_value "$1" "${2:-}"
            BURST="$2"
            shift 2
            ;;
        --latency)
            require_value "$1" "${2:-}"
            LATENCY="$2"
            shift 2
            ;;
        --loss)
            require_value "$1" "${2:-}"
            LOSS="$2"
            shift 2
            ;;
        --delay)
            require_value "$1" "${2:-}"
            DELAY="$2"
            shift 2
            ;;
        --jitter)
            require_value "$1" "${2:-}"
            JITTER="$2"
            shift 2
            ;;
        --seed)
            require_value "$1" "${2:-}"
            SEED="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die "unknown option '$1'"
            ;;
    esac
done

case "$ACTION" in
    start|stop|check|status) ;;
    -h|--help|"")
        usage
        [[ -n "$ACTION" ]] || exit 2
        exit 0
        ;;
    *) die "unknown action '$ACTION'" ;;
esac

[[ "$IFACE" =~ ^[[:alnum:]_.:-]+$ ]] || die "invalid interface name '$IFACE'"
[[ "$SEED" =~ ^[0-9]+$ ]] || die "--seed must be a non-negative integer"

validate_ipv4() {
    local address="$1"
    local -a octets=()
    local octet
    IFS='.' read -r -a octets <<< "$address"
    (( ${#octets[@]} == 4 )) || return 1
    for octet in "${octets[@]}"; do
        [[ "$octet" =~ ^[0-9]{1,3}$ ]] || return 1
        (( 10#$octet <= 255 )) || return 1
    done
}

if [[ -n "$DESTINATION" ]] && ! validate_ipv4 "$DESTINATION"; then
    die "invalid destination IPv4 address '$DESTINATION'"
fi

command -v tc >/dev/null 2>&1 || die "tc is not installed"
command -v ip >/dev/null 2>&1 || die "ip is not installed"
ip link show dev "$IFACE" >/dev/null 2>&1 || die "interface '$IFACE' does not exist"

STATE_IFACE="${IFACE//[^[:alnum:]_.-]/_}"
STATE_FILE="/run/sat-updater-host-tc.${STATE_IFACE}.state"

root_qdisc() {
    tc qdisc show dev "$IFACE" | awk '$0 ~ / root / {print; exit}'
}

is_default_root() {
    local root
    root="$(root_qdisc)"
    [[ -z "$root" || "$root" == qdisc\ noqueue\ * ]]
}

is_owned_root() {
    local root
    root="$(root_qdisc)"
    [[ -f "$STATE_FILE" && "$root" == "qdisc prio $ROOT_HANDLE "* ]]
}

show_status() {
    if [[ -f "$STATE_FILE" ]]; then
        echo "owner_state=$STATE_FILE"
        sed 's/^/  /' "$STATE_FILE"
    else
        echo "owner_state=absent"
    fi
    tc -s qdisc show dev "$IFACE"
    tc -s filter show dev "$IFACE" parent "$ROOT_HANDLE" 2>/dev/null || true
}

remove_owned_qdisc() {
    if is_owned_root; then
        tc qdisc del dev "$IFACE" root
        rm -f "$STATE_FILE"
        echo "removed host uplink shaping from $IFACE"
        return
    fi

    if [[ -f "$STATE_FILE" ]]; then
        die "state file exists but qdisc $ROOT_HANDLE is not active on $IFACE; refusing cleanup"
    fi
    echo "no host uplink shaping owned by this script on $IFACE"
}

if [[ "$ACTION" == "status" ]]; then
    show_status
    exit 0
fi

if [[ "$ACTION" == "check" ]]; then
    if [[ -f "$STATE_FILE" ]]; then
        die "owned host shaping is still active on $IFACE; run '$0 stop --iface $IFACE'"
    fi
    if ! is_default_root; then
        die "interface $IFACE already has a non-default root qdisc: $(root_qdisc)"
    fi
    echo "host interface $IFACE is unshaped"
    exit 0
fi

[[ "$(id -u)" -eq 0 ]] || die "$ACTION requires root; run with sudo"

if [[ "$ACTION" == "stop" ]]; then
    remove_owned_qdisc
    exit 0
fi

IFS=',' read -r -a PORT_LIST <<< "$PORTS"
(( ${#PORT_LIST[@]} > 0 )) || die "--ports must contain at least one UDP port"
for port in "${PORT_LIST[@]}"; do
    [[ "$port" =~ ^[0-9]+$ ]] || die "invalid UDP port '$port'"
    (( port >= 1 && port <= 65535 )) || die "UDP port out of range: $port"
done

if [[ -f "$STATE_FILE" ]]; then
    remove_owned_qdisc
fi
if ! is_default_root; then
    die "interface $IFACE already has a non-default root qdisc: $(root_qdisc)"
fi

for module in sch_prio sch_tbf sch_netem cls_u32; do
    modprobe "$module" 2>/dev/null || true
done

APPLYING=1
cleanup_failed_start() {
    local status=$?
    if [[ "$status" -ne 0 && "$APPLYING" -eq 1 ]]; then
        tc qdisc del dev "$IFACE" root 2>/dev/null || true
        rm -f "$STATE_FILE"
    fi
    exit "$status"
}
trap cleanup_failed_start EXIT

# Map every ordinary skb priority to band 1. Only explicit filters below send
# traffic to band 3, so SSH and all other traffic remain unshaped.
tc qdisc add dev "$IFACE" root handle "$ROOT_HANDLE" prio bands 3 \
    priomap 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0
tc qdisc add dev "$IFACE" parent "$SHAPED_CLASS" handle "$TBF_HANDLE" tbf \
    rate "$RATE" burst "$BURST" latency "$LATENCY"

NETEM_ARGS=(delay "$DELAY")
if [[ "$JITTER" != "0" && "$JITTER" != "0ms" && "$JITTER" != "0s" ]]; then
    NETEM_ARGS+=("$JITTER")
fi
NETEM_ARGS+=(loss random "$LOSS" seed "$SEED")
tc qdisc add dev "$IFACE" parent "${TBF_HANDLE}1" handle "$NETEM_HANDLE" netem "${NETEM_ARGS[@]}"

for port in "${PORT_LIST[@]}"; do
    filter_matches=(
        match ip protocol 17 0xff
    )
    if [[ -n "$DESTINATION" ]]; then
        filter_matches+=(
            match ip dst "$DESTINATION/32"
        )
    fi
    filter_matches+=(
        match ip dport "$port" 0xffff
    )
    tc filter add dev "$IFACE" protocol ip parent "$ROOT_HANDLE" prio 10 u32 \
        "${filter_matches[@]}" flowid "$SHAPED_CLASS"
done

{
    printf 'iface=%s\n' "$IFACE"
    printf 'destination=%s\n' "${DESTINATION:-any}"
    printf 'ports=%s\n' "$PORTS"
    printf 'rate=%s\n' "$RATE"
    printf 'burst=%s\n' "$BURST"
    printf 'latency=%s\n' "$LATENCY"
    printf 'loss=random %s\n' "$LOSS"
    printf 'delay=%s\n' "$DELAY"
    printf 'jitter=%s\n' "$JITTER"
    printf 'seed=%s\n' "$SEED"
} > "$STATE_FILE"

APPLYING=0
trap - EXIT
echo "host uplink shaping active on $IFACE: dst=${DESTINATION:-any}, udp dport {$PORTS}, rate=$RATE, loss=$LOSS, delay=$DELAY, jitter=$JITTER, seed=$SEED"
show_status
