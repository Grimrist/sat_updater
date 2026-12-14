#!/usr/bin/env bash
#
# Satellite uplink traffic-control emulator.
#
# This models a direct-to-Earth satellite uplink as:
#   - limited bandwidth during a ground-station pass
#   - propagation/processing jitter
#   - bursty packet loss from fades, low elevation, pointing, interference, etc.
#   - complete link outage outside scheduled contact windows
#
# It applies impairment to egress traffic on one Linux interface. Run this on
# the sender side of the simulated uplink, or on a router/bridge in the path.
#
# Examples:
#   sudo bash work/code/sim-tools/satellite_uplink_tc.sh eth0 start
#   sudo RATE=9.6kbit PASS_SEC=600 OUTAGE_SEC=5100 bash work/code/sim-tools/satellite_uplink_tc.sh eth0 cycle
#   sudo bash work/code/sim-tools/satellite_uplink_tc.sh eth0 outage
#   sudo bash work/code/sim-tools/satellite_uplink_tc.sh eth0 stop

set -euo pipefail

IFACE="${1:-}"
ACTION="${2:-start}"

if [[ "$IFACE" == "auto" || -z "$IFACE" ]]; then
  IFACE="$(ip -o link show | awk -F': ' '$2 != "lo" {print $2; exit}' | cut -d@ -f1)"
fi

if [[ -z "$IFACE" ]]; then
  echo "usage: sudo $0 <iface|auto> {start|pass|outage|cycle|stop|status}" >&2
  exit 2
fi

# Uplink profile. Override these in the environment.
#
# Useful starting rates:
#   RATE=9.6kbit    conservative UHF/VHF CubeSat-like command uplink
#   RATE=96kbit     faster narrowband uplink
#   RATE=1mbit      modest S-band test case
#   RATE=3mbit      higher direct-to-Earth SmallSat test case
RATE="${RATE:-96kbit}"
BURST="${BURST:-1600b}"
LATENCY="${LATENCY:-2500ms}"

# Delay is not just free-space propagation. It is a crude end-to-end uplink
# budget for radio framing, modem queues, ground routing, and application stack.
DELAY="${DELAY:-80ms}"
JITTER="${JITTER:-30ms}"
DELAY_CORRELATION="${DELAY_CORRELATION:-25%}"

# netem Gilbert-Elliot burst loss:
#   P        probability of entering bad state
#   R        probability of leaving bad state
#   1-H      loss probability while bad
#   1-K      loss probability while good
#
# Defaults: low background loss with short fades.
GE_P="${GE_P:-0.20%}"
GE_R="${GE_R:-40%}"
GE_LOSS_BAD="${GE_LOSS_BAD:-95%}"
GE_LOSS_GOOD="${GE_LOSS_GOOD:-0.05%}"

CORRUPT="${CORRUPT:-0.01%}"
DUPLICATE="${DUPLICATE:-0.00%}"
REORDER="${REORDER:-0.00%}"
SEED="${SEED:-424242}"

# Contact-window model. Default is a simple "one pass per LEO orbit" lab model:
# 10 minutes available, 85 minutes unavailable.
# Real single-station access is usually more clustered and mission-specific.
PASS_SEC="${PASS_SEC:-600}"
OUTAGE_SEC="${OUTAGE_SEC:-5100}"

ensure_qdisc_support() {
  local missing=0

  for module in sch_tbf sch_netem; do
    if ! modprobe "$module" 2>/dev/null; then
      echo "warning: could not load kernel module $module" >&2
      missing=1
    fi
  done

  if [[ "$missing" -ne 0 ]]; then
    echo "tc may fail unless the kernel has sch_tbf and sch_netem built in or installed as modules." >&2
  fi
}

delete_qdisc() {
  tc qdisc del dev "$IFACE" root 2>/dev/null || true
}

apply_pass() {
  ensure_qdisc_support
  delete_qdisc

  # TBF shapes sustained bandwidth. netem is attached below it for impairments.
  tc qdisc add dev "$IFACE" root handle 1: tbf \
    rate "$RATE" burst "$BURST" latency "$LATENCY"

  tc qdisc add dev "$IFACE" parent 1:1 handle 10: netem \
    delay "$DELAY" "$JITTER" "$DELAY_CORRELATION" \
    loss gemodel "$GE_P" "$GE_R" "$GE_LOSS_BAD" "$GE_LOSS_GOOD" \
    corrupt "$CORRUPT" duplicate "$DUPLICATE" reorder "$REORDER" \
    seed "$SEED"

  echo "satellite uplink pass open on $IFACE: rate=$RATE delay=$DELAY jitter=$JITTER loss=gemodel($GE_P,$GE_R,$GE_LOSS_BAD,$GE_LOSS_GOOD)"
}

apply_outage() {
  ensure_qdisc_support
  delete_qdisc

  # Outside AOS/LOS, emulate no RF path by dropping all egress packets.
  tc qdisc add dev "$IFACE" root netem loss 100%

  echo "satellite uplink outage on $IFACE: loss=100%"
}

show_status() {
  tc -s qdisc show dev "$IFACE"
}

run_cycle() {
  while true; do
    apply_pass
    sleep "$PASS_SEC"
    apply_outage
    sleep "$OUTAGE_SEC"
  done
}

case "$ACTION" in
  start|pass)
    apply_pass
    ;;
  outage)
    apply_outage
    ;;
  cycle)
    run_cycle
    ;;
  stop)
    delete_qdisc
    echo "removed traffic-control satellite uplink model from $IFACE"
    ;;
  status)
    show_status
    ;;
  *)
    echo "unknown action: $ACTION" >&2
    echo "usage: sudo $0 <iface> {start|pass|outage|cycle|stop|status}" >&2
    exit 2
    ;;
esac
