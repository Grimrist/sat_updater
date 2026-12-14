#!/usr/bin/env python3
"""Measure CubeSat updater options against a running QEMU VM.

The script compares:

- full target payload over the existing UDP chunk receiver,
- delta bundle over the UDP bundle receiver, for one or more compression modes.

It emits JSONL and CSV records suitable for plotting.
"""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import hashlib
import json
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any


SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent.parent
UPDATE_SENDER = SCRIPT_DIR.parent / "host-tools" / "host_sat_update_send.py"
DELTA_SENDER = SCRIPT_DIR.parent / "host-tools" / "host_sat_delta_bundle_send.py"
DELTA_BUILDER = SCRIPT_DIR.parent / "delta-update" / "tools" / "sat-delta-build.py"
SIGNATURE_DIR = SCRIPT_DIR.parent / "manifest-signature"
DEFAULT_SIGN_TOOL = SIGNATURE_DIR / "build" / "sat-manifest-sign"
DEFAULT_KEYGEN_TOOL = SIGNATURE_DIR / "build" / "sat-manifest-keygen"
COMMAND_TIMEOUT_SEC: float | None = None


class CampaignPreflightError(RuntimeError):
    """Abort the campaign before recording cascading scenario failures."""


class TerminalStatusBar:
    """Keep one status row visible above normal terminal output."""

    def __init__(self, enabled: bool, profile: str) -> None:
        term = os.environ.get("TERM", "")
        self.enabled = enabled and sys.stdout.isatty() and term.lower() != "dumb"
        self.profile = profile
        self.rows = 0
        self.active = False

    def __enter__(self) -> TerminalStatusBar:
        if not self.enabled:
            return self

        self.rows = max(3, shutil.get_terminal_size(fallback=(80, 24)).lines)
        # Reserve row 1 for status and constrain normal terminal scrolling to
        # rows 2..N. The bar is updated with save/restore cursor sequences so
        # command output continues at its previous position.
        sys.stdout.write(f"\033[2;{self.rows}r\033[2;1H")
        sys.stdout.flush()
        self.active = True
        self.update_text("preparing measurements")
        return self

    def __exit__(self, _exc_type: object, _exc: object, _traceback: object) -> None:
        if not self.active:
            return

        # Clear the reserved row, restore normal full-screen scrolling, and
        # leave the cursor below the measurement log.
        sys.stdout.write(f"\0337\033[1;1H\033[2K\0338\033[r\033[{self.rows};1H\n")
        sys.stdout.flush()
        self.active = False

    def update_text(self, status: str) -> None:
        if not self.active:
            return

        columns = max(20, shutil.get_terminal_size(fallback=(80, self.rows)).columns)
        text = f" updater metrics | {self.profile} | {status} "
        rendered = text[:columns].ljust(columns)
        sys.stdout.write(f"\0337\033[1;1H\033[2K\033[7m{rendered}\033[0m\0338")
        sys.stdout.flush()

    def update_scenario(
        self,
        *,
        iteration: int,
        iterations: int,
        scenario: int,
        scenarios: int,
        mode: str,
        result: str = "running",
    ) -> None:
        self.update_text(
            f"iteration {iteration}/{iterations} | "
            f"scenario {scenario}/{scenarios} | {mode} | {result}"
        )


CSV_FIELDS = [
    "run_id",
    "iteration",
    "strategy",
    "compression",
    "success",
    "error",
    "tc_enabled",
    "tc_location",
    "tc_iface",
    "tc_destination",
    "tc_ports",
    "tc_rate",
    "tc_burst",
    "tc_latency",
    "tc_delay",
    "tc_jitter",
    "tc_loss_model",
    "tc_random_loss",
    "tc_ge_p",
    "tc_ge_r",
    "tc_loss_bad",
    "tc_loss_good",
    "tc_seed",
    "seed",
    "simulated_loss",
    "signed_manifests",
    "base_payload_bytes",
    "target_payload_bytes",
    "patch_bytes",
    "bundle_file_bytes",
    "transfer_packet_bytes_sent",
    "transfer_payload_bytes",
    "transfer_duration_sec",
    "transfer_attempts",
    "transfer_retries",
    "transfer_ack_timeouts",
    "transfer_ignored_acks",
    "transfer_status_queries",
    "transfer_resumed_chunks",
    "transfer_chunks_sent",
    "validate_duration_sec",
    "activation_duration_sec",
    "scenario_duration_sec",
    "patch_to_target_ratio",
    "wire_to_target_ratio",
    "target_sample_count",
    "target_min_mem_available_kb",
    "target_max_load1",
    "target_max_process_rss_kb",
    "target_process_cpu_jiffies",
]


SUMMARY_METRICS = [
    "transfer_packet_bytes_sent",
    "transfer_payload_bytes",
    "transfer_duration_sec",
    "transfer_attempts",
    "transfer_retries",
    "transfer_ack_timeouts",
    "transfer_ignored_acks",
    "transfer_status_queries",
    "transfer_resumed_chunks",
    "transfer_chunks_sent",
    "validate_duration_sec",
    "activation_duration_sec",
    "scenario_duration_sec",
    "patch_to_target_ratio",
    "wire_to_target_ratio",
    "target_min_mem_available_kb",
    "target_max_load1",
    "target_max_process_rss_kb",
    "target_process_cpu_jiffies",
]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def run_cmd(cmd: list[str], *, cwd: Path = REPO_ROOT, check: bool = True) -> subprocess.CompletedProcess[str]:
    print(f"[cmd] {' '.join(cmd)}", flush=True)
    try:
        result = subprocess.run(
            cmd,
            cwd=cwd,
            check=False,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=COMMAND_TIMEOUT_SEC,
        )
    except subprocess.TimeoutExpired as exc:
        if exc.stdout:
            output = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else exc.stdout
            print(output, end="", flush=True)
        raise RuntimeError(f"command timed out after {COMMAND_TIMEOUT_SEC}s: {' '.join(cmd)}") from exc

    if result.stdout:
        print(result.stdout, end="", flush=True)
    if check and result.returncode != 0:
        raise RuntimeError(f"command failed with exit {result.returncode}: {' '.join(cmd)}")
    return result


def run_interactive_cmd(
    cmd: list[str], *, cwd: Path = REPO_ROOT, check: bool = True
) -> subprocess.CompletedProcess[str]:
    """Run a command attached to the current terminal for password prompts."""
    print(f"[cmd] {' '.join(cmd)}", flush=True)
    try:
        result = subprocess.run(
            cmd,
            cwd=cwd,
            check=False,
            text=True,
            timeout=COMMAND_TIMEOUT_SEC,
        )
    except subprocess.TimeoutExpired as exc:
        raise RuntimeError(
            f"interactive command timed out after {COMMAND_TIMEOUT_SEC}s: {' '.join(cmd)}"
        ) from exc

    if check and result.returncode != 0:
        raise RuntimeError(
            f"interactive command failed with exit {result.returncode}: {' '.join(cmd)}"
        )
    return result


def shell_quote(value: str) -> str:
    return "'" + value.replace("'", "'\"'\"'") + "'"


def ssh_common_options(args: argparse.Namespace) -> list[str]:
    options = [
        "-F",
        args.ssh_config,
        "-o",
        "StrictHostKeyChecking=no",
        "-o",
        f"UserKnownHostsFile={args.ssh_known_hosts}",
        "-o",
        "GlobalKnownHostsFile=/dev/null",
        "-o",
        "LogLevel=ERROR",
        "-o",
        "ConnectTimeout=5",
    ]
    if args.ssh_multiplex:
        options.extend(
            [
                "-o",
                "ControlMaster=auto",
                "-o",
                f"ControlPersist={args.ssh_control_persist}",
                "-o",
                f"ControlPath={args.ssh_control_path}",
            ]
        )
    return options


def ssh_cmd(args: argparse.Namespace, remote: str, *, check: bool = True) -> subprocess.CompletedProcess[str]:
    cmd = [
        "ssh",
        *ssh_common_options(args),
        "-p",
        str(args.ssh_port),
        f"{args.ssh_user}@{args.ssh_host}",
        remote,
    ]
    return run_cmd(cmd, check=check)


def ssh_tty_cmd(args: argparse.Namespace, remote: str) -> subprocess.CompletedProcess[str]:
    cmd = [
        "ssh",
        "-tt",
        *ssh_common_options(args),
        "-p",
        str(args.ssh_port),
        f"{args.ssh_user}@{args.ssh_host}",
        remote,
    ]
    return run_interactive_cmd(cmd)


def privileged_cmd(args: argparse.Namespace, remote: str) -> str:
    if not args.remote_sudo:
        return remote
    return f"{args.remote_sudo} sh -c {shell_quote(remote)}"


def validate_remote_sudo(args: argparse.Namespace) -> None:
    if not args.remote_sudo or not args.sudo_validate_command:
        return
    print("[step] validating remote sudo credentials", flush=True)
    ssh_tty_cmd(args, args.sudo_validate_command)


def scp_to_target(args: argparse.Namespace, local: Path, remote: str) -> None:
    cmd = [
        "scp",
        "-O",
        *ssh_common_options(args),
        "-P",
        str(args.ssh_port),
        str(local),
        f"{args.ssh_user}@{args.ssh_host}:{remote}",
    ]
    run_cmd(cmd)


def parse_key_values(text: str) -> dict[str, str]:
    values: dict[str, str] = {}
    for raw in text.splitlines():
        line = raw.strip()
        for token in line.split():
            if "=" not in token:
                continue
            key, value = token.split("=", 1)
            values[key.strip()] = value.strip()
    return values


def safe_key_id(key_id: str) -> str:
    allowed = set("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")
    if not key_id or any(ch not in allowed for ch in key_id):
        raise ValueError("--key-id may contain only letters, digits, '.', '_', and '-'")
    return key_id


def ensure_signature_tool(path: Path) -> None:
    if path.exists():
        return
    run_cmd(["make", "-C", str(SIGNATURE_DIR), "all"])
    if not path.exists():
        raise RuntimeError(f"signature tool was not built: {path}")


def prepare_signature_keys(args: argparse.Namespace, output_dir: Path) -> None:
    if args.no_signatures:
        return

    args.key_id = safe_key_id(args.key_id)
    args.sign_tool = str(Path(args.sign_tool))
    args.keygen_tool = str(Path(args.keygen_tool))
    ensure_signature_tool(Path(args.sign_tool))
    ensure_signature_tool(Path(args.keygen_tool))

    if args.signing_key:
        signing_key = Path(args.signing_key)
        if args.public_key:
            public_key = Path(args.public_key)
        else:
            public_key = signing_key.with_suffix(".pub")
            if not public_key.exists():
                raise RuntimeError("--public-key is required when --signing-key has no sibling .pub")
    else:
        key_dir = output_dir / "keys"
        key_dir.mkdir(parents=True, exist_ok=True)
        signing_key = key_dir / f"{args.key_id}.private.pem"
        public_key = key_dir / f"{args.key_id}.pub"
        if not signing_key.exists() or not public_key.exists():
            run_cmd([args.keygen_tool, str(signing_key), str(public_key)])
        args.signing_key = str(signing_key)
        args.public_key = str(public_key)

    if not signing_key.exists():
        raise RuntimeError(f"signing key not found: {signing_key}")
    if not public_key.exists():
        raise RuntimeError(f"public key not found: {public_key}")

    remote_dir = "/etc/sat-updater/trusted.d"
    remote_path = f"{remote_dir}/{args.key_id}.pub"
    if args.remote_sudo:
        remote_tmp = f"/tmp/sat-updater-{args.key_id}.pub"
        scp_to_target(args, public_key, remote_tmp)
        ssh_cmd(
            args,
            privileged_cmd(
                args,
                f"mkdir -p {shell_quote(remote_dir)} && "
                f"cp {shell_quote(remote_tmp)} {shell_quote(remote_path)} && "
                f"chmod 644 {shell_quote(remote_path)} && "
                f"rm -f {shell_quote(remote_tmp)}",
            ),
        )
    else:
        ssh_cmd(args, f"mkdir -p {shell_quote(remote_dir)}")
        scp_to_target(args, public_key, remote_path)


def collect_resource_snapshot(args: argparse.Namespace) -> dict[str, float]:
    remote = r"""
mem_available=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
load1=$(cut -d' ' -f1 /proc/loadavg)
max_rss=0
cpu_jiffies=0
proc_count=0
for proc in /proc/[0-9]*; do
  [ -r "$proc/cmdline" ] || continue
  cmdline=$(tr '\000' ' ' < "$proc/cmdline" 2>/dev/null || true)
  case "$cmdline" in
    *sat-updater*|*sat-net-update-receiver*|*sat-delta*|*firmware-handoff*|*sat-firmware-metrics*|*firmware*)
      rss=$(awk '/^VmRSS:/ {print $2}' "$proc/status" 2>/dev/null || echo 0)
      cpu=$(awk '{print $14 + $15}' "$proc/stat" 2>/dev/null || echo 0)
      [ -n "$rss" ] || rss=0
      [ -n "$cpu" ] || cpu=0
      if [ "$rss" -gt "$max_rss" ] 2>/dev/null; then max_rss="$rss"; fi
      cpu_jiffies=$((cpu_jiffies + cpu))
      proc_count=$((proc_count + 1))
      ;;
  esac
done
printf 'target_mem_available_kb=%s target_load1=%s target_max_process_rss_kb=%s target_process_cpu_jiffies=%s target_process_count=%s\n' \
  "${mem_available:-0}" "${load1:-0}" "$max_rss" "$cpu_jiffies" "$proc_count"
"""
    result = ssh_cmd(args, remote, check=False)
    if result.returncode != 0:
        print("[warn] target resource snapshot failed", file=sys.stderr)
        return {}
    values = parse_key_values(result.stdout)
    snapshot: dict[str, float] = {}
    for key, value in values.items():
        try:
            snapshot[key] = float(value)
        except ValueError:
            continue
    return snapshot


def aggregate_resource_snapshots(snapshots: list[dict[str, float]]) -> dict[str, Any]:
    usable = [sample for sample in snapshots if sample]
    if not usable:
        return {
            "target_sample_count": 0,
            "target_min_mem_available_kb": "",
            "target_max_load1": "",
            "target_max_process_rss_kb": "",
            "target_process_cpu_jiffies": "",
        }

    cpu_values = [sample.get("target_process_cpu_jiffies", 0.0) for sample in usable]
    cpu_delta = max(cpu_values) - min(cpu_values) if cpu_values else 0.0
    return {
        "target_sample_count": len(usable),
        "target_min_mem_available_kb": int(min(sample.get("target_mem_available_kb", 0.0) for sample in usable)),
        "target_max_load1": round(max(sample.get("target_load1", 0.0) for sample in usable), 3),
        "target_max_process_rss_kb": int(max(sample.get("target_max_process_rss_kb", 0.0) for sample in usable)),
        "target_process_cpu_jiffies": int(cpu_delta),
    }


def write_payload_program(path: Path, version: str, calibration: str, args: argparse.Namespace) -> None:
    lines = "\n".join(f"CAL_LINE_{i:04d}=stable-orbit-table-entry-{i:04d}" for i in range(args.payload_lines))
    body = f"""#!/usr/bin/env sh
set -eu

VERSION="{version}"
CALIBRATION="{calibration}"
CONTROL_DIR="${{CONTROL_DIR:-{args.control_dir}}}"
PENDING_FILE="${{PENDING_FILE:-{args.pending_file}}}"
READY_FILE="${{READY_FILE:-{args.ready_file}}}"
STATUS_FILE="$CONTROL_DIR/status.$VERSION"
HEALTH_FD=""

while [ "$#" -gt 0 ]; do
  case "$1" in
    --health-fd) HEALTH_FD="$2"; shift 2 ;;
    --version) printf '%s\\n' "$VERSION"; exit 0 ;;
    *) shift ;;
  esac
done

mkdir -p "$CONTROL_DIR"

write_status() {{
  state="$1"
  {{
    printf 'VERSION=%s\\n' "$VERSION"
    printf 'PID=%s\\n' "$$"
    printf 'STATE=%s\\n' "$state"
    printf 'CALIBRATION=%s\\n' "$CALIBRATION"
    date -u '+UPDATED_AT=%Y-%m-%dT%H:%M:%SZ'
  }} > "$STATUS_FILE.tmp"
  mv "$STATUS_FILE.tmp" "$STATUS_FILE"
  cp "$STATUS_FILE" "$CONTROL_DIR/status"
}}

trap 'write_status STOPPING; exit 0' TERM INT

write_status STARTING
if [ -n "$HEALTH_FD" ]; then
  eval "printf 'READY\\\\n' >&$HEALTH_FD"
fi
write_status RUNNING

# Static payload-like content to give the delta builder meaningful shared bytes.
cat >/dev/null <<'PAYLOAD_TABLE'
{lines}
PAYLOAD_TABLE

while true; do
  if [ -f "$PENDING_FILE" ]; then
    write_status DRAINING
    sleep {args.safe_checkpoint_delay}
    write_status READY_FOR_HANDOFF
    {{
      printf 'VERSION=%s\\n' "$VERSION"
      printf 'PID=%s\\n' "$$"
      date -u '+ACKED_AT=%Y-%m-%dT%H:%M:%SZ'
    }} > "$READY_FILE.tmp"
    mv "$READY_FILE.tmp" "$READY_FILE"
    while [ -f "$PENDING_FILE" ]; do sleep 1; done
    rm -f "$READY_FILE"
    write_status RUNNING
  fi
  sleep 1
done
"""
    path.write_text(body, encoding="ascii")
    path.chmod(0o755)


def make_payloads(root: Path, args: argparse.Namespace) -> tuple[Path, Path]:
    base = root / "base.payload"
    target = root / "target.payload"
    write_payload_program(base, "1.0.0", "base-calibration", args)
    write_payload_program(target, "2.0.0", "target-calibration-with-small-change", args)
    return base, target


def remote_bootstrap(args: argparse.Namespace) -> None:
    prepare_target_for_scenario(args)
    ssh_cmd(
        args,
        privileged_cmd(
            args,
            "systemctl start sat-updater.service && "
            "systemctl start sat-net-update-receiver.service && "
            "systemctl start sat-delta-bundle-receiver.service",
        ),
    )


def reset_payload_state(args: argparse.Namespace) -> None:
    remote = (
        f"if [ -f {shell_quote(args.pid_file)} ]; then "
        f"old_pid=$(cat {shell_quote(args.pid_file)} 2>/dev/null || true); "
        "if [ -n \"$old_pid\" ] && [ \"$old_pid\" -gt 1 ] 2>/dev/null; then "
        "kill \"$old_pid\" 2>/dev/null || true; sleep 1; kill -9 \"$old_pid\" 2>/dev/null || true; fi; fi; "
        f"rm -f {shell_quote(args.pid_file)} {shell_quote(args.pending_file)} {shell_quote(args.ready_file)}; "
        f"mkdir -p {shell_quote(args.control_dir)}; "
        f"rm -f {shell_quote(args.control_dir)}/status {shell_quote(args.control_dir)}/status.*"
    )
    ssh_cmd(args, privileged_cmd(args, remote))


def prune_remote_metrics_artifacts(args: argparse.Namespace) -> None:
    if args.keep_target_artifacts:
        return

    install_current = str(Path(args.install_root) / "current")
    install_versions = str(Path(args.install_root) / "versions")
    roots = [
        "/var/lib/sat-updater/staged",
        "/var/spool/sat-updater/incoming/chunks",
        "/var/spool/sat-updater/incoming/assembled",
        "/var/spool/sat-updater/network",
        "/var/spool/sat-delta-updater/network",
        install_versions,
    ]
    quoted_roots = " ".join(shell_quote(root) for root in roots)
    quoted_links = " ".join(
        shell_quote(link)
        for link in ("/var/lib/sat-updater/staged/current", install_current)
    )
    remote = (
        f"for link in {quoted_links}; do "
        "if [ -L \"$link\" ]; then "
        "target=$(readlink \"$link\"); "
        "target_name=$(basename \"$target\"); "
        "case \"$target_name\" in metrics-*) rm -f -- \"$link\" ;; esac; "
        "fi; "
        "done; "
        f"for root in {quoted_roots}; do "
        "[ -d \"$root\" ] || continue; "
        "find \"$root\" -mindepth 1 -maxdepth 1 "
        "\\( -name 'metrics-*' -o -name '.metrics-*' \\) "
        "-exec rm -rf -- {} +; "
        "done"
    )
    ssh_cmd(args, privileged_cmd(args, remote))


def check_target_free_space(args: argparse.Namespace) -> None:
    if args.min_target_free_kb <= 0:
        return

    result = ssh_cmd(args, "df -Pk / | awk 'NR == 2 {print $4}'")
    value = result.stdout.strip().splitlines()
    if not value:
        raise CampaignPreflightError("target free-space check returned no value")
    try:
        free_kb = int(value[-1])
    except ValueError as exc:
        raise CampaignPreflightError(
            f"target free-space check returned an invalid value: {value[-1]!r}"
        ) from exc

    print(
        f"[preflight] target_free_kb={free_kb} minimum_kb={args.min_target_free_kb}",
        flush=True,
    )
    if free_kb < args.min_target_free_kb:
        raise CampaignPreflightError(
            "target free space is below the campaign minimum: "
            f"{free_kb} KiB available, {args.min_target_free_kb} KiB required"
        )


def prepare_target_for_scenario(args: argparse.Namespace) -> None:
    try:
        reset_payload_state(args)
        prune_remote_metrics_artifacts(args)
        check_target_free_space(args)
    except CampaignPreflightError:
        raise
    except Exception as exc:
        raise CampaignPreflightError(f"target preparation failed: {exc}") from exc


def firmware_handoff_remote(args: argparse.Namespace, require_ack: bool) -> str:
    cmd = (
        f"mkdir -p {shell_quote(args.control_dir)} {shell_quote(str(Path(args.pid_file).parent))} && "
        "firmware-handoff "
        f"--install-root {shell_quote(args.install_root)} "
        f"--old-pid-file {shell_quote(args.pid_file)} "
        f"--pid-file {shell_quote(args.pid_file)} "
        f"--health-timeout {args.health_timeout}"
    )
    if require_ack:
        cmd += (
            f" --handoff-pending-file {shell_quote(args.pending_file)}"
            f" --handoff-ready-file {shell_quote(args.ready_file)}"
            f" --handoff-timeout {args.handoff_timeout}"
        )
    if args.force_activate:
        cmd += " --force"
    return cmd


def activate(args: argparse.Namespace, version: str, require_ack: bool) -> float:
    started = time.monotonic()
    ssh_cmd(args, privileged_cmd(args, firmware_handoff_remote(args, require_ack)))
    got = ssh_cmd(
        args,
        privileged_cmd(
            args,
            f"test -x {shell_quote(args.install_root + '/current/firmware')} && "
            f"{shell_quote(args.install_root + '/current/firmware')} --version",
        ),
    ).stdout.strip().splitlines()[-1]
    if got != version:
        raise RuntimeError(f"activation version mismatch: expected {version} got {got}")
    wait_for_running(args, version)
    return time.monotonic() - started


def wait_for_running(args: argparse.Namespace, version: str) -> None:
    status_file = f"{args.control_dir}/status.{version}"
    remote = (
        f"i=0; while [ $i -lt 30 ]; do "
        f"if grep -q '^VERSION={version}$' {shell_quote(status_file)} 2>/dev/null && "
        f"grep -q '^STATE=RUNNING$' {shell_quote(status_file)} 2>/dev/null; then "
        f"cat {shell_quote(status_file)}; exit 0; fi; "
        "i=$((i + 1)); sleep 1; done; "
        f"echo 'payload did not settle: {version}' >&2; cat {shell_quote(status_file)} 2>/dev/null || true; exit 1"
    )
    ssh_cmd(args, privileged_cmd(args, remote))


def validate_current(args: argparse.Namespace) -> float:
    started = time.monotonic()
    ssh_cmd(args, privileged_cmd(args, "sat-updater validate current"))
    return time.monotonic() - started


def send_full(
    args: argparse.Namespace,
    payload: Path,
    update_id: str,
    version: str,
    metrics_path: Path,
    seed_offset: int,
) -> dict[str, Any]:
    cmd = [
        sys.executable,
        "-u",
        str(UPDATE_SENDER),
        "--payload",
        str(payload),
        "--update-id",
        update_id,
        "--version",
        version,
        "--target",
        args.target,
        "--dest",
        args.dest,
        "--port",
        str(args.update_port),
        "--chunk-size",
        str(args.chunk_size),
        "--rate-bps",
        str(args.rate_bps),
        "--loss",
        str(args.loss),
        "--timeout",
        str(args.timeout),
        "--finalize-timeout",
        str(args.finalize_timeout),
        "--retries",
        str(args.retries),
        "--seed",
        str(args.seed + seed_offset),
        "--metrics-json",
        str(metrics_path),
        "--resume" if args.resume_transfer else "--no-resume",
    ]
    if not args.no_signatures:
        cmd.extend(
            [
                "--key-id",
                args.key_id,
                "--signing-key",
                args.signing_key,
                "--sign-tool",
                args.sign_tool,
            ]
        )
    run_cmd(cmd)
    return json.loads(metrics_path.read_text(encoding="utf-8"))


def build_delta(args: argparse.Namespace, base: Path, target: Path, bundle_dir: Path, update_id: str, compression: str) -> dict[str, str]:
    if bundle_dir.exists():
        shutil.rmtree(bundle_dir)
    cmd = [
        sys.executable,
        "-u",
        str(DELTA_BUILDER),
        "--base",
        str(base),
        "--target-payload",
        str(target),
        "--bundle-dir",
        str(bundle_dir),
        "--update-id",
        update_id,
        "--version",
        "2.0.0",
        "--target",
        args.target,
        "--compression",
        compression,
        "--block-size",
        str(args.delta_block_size),
    ]
    if not args.no_signatures:
        cmd.extend(
            [
                "--key-id",
                args.key_id,
                "--signing-key",
                args.signing_key,
                "--sign-tool",
                args.sign_tool,
            ]
        )
    result = run_cmd(cmd).stdout
    return parse_key_values(result)


def send_delta(args: argparse.Namespace, bundle_dir: Path, metrics_path: Path, seed_offset: int) -> dict[str, Any]:
    cmd = [
        sys.executable,
        "-u",
        str(DELTA_SENDER),
        "--bundle-dir",
        str(bundle_dir),
        "--dest",
        args.dest,
        "--port",
        str(args.delta_port),
        "--chunk-size",
        str(args.delta_chunk_size),
        "--rate-bps",
        str(args.rate_bps),
        "--loss",
        str(args.loss),
        "--timeout",
        str(args.timeout),
        "--finalize-timeout",
        str(args.finalize_timeout),
        "--retries",
        str(args.retries),
        "--seed",
        str(args.seed + seed_offset),
        "--metrics-json",
        str(metrics_path),
        "--resume" if args.resume_transfer else "--no-resume",
    ]
    run_cmd(cmd)
    return json.loads(metrics_path.read_text(encoding="utf-8"))


def numeric_values(rows: list[dict[str, Any]], key: str) -> list[float]:
    values: list[float] = []
    for row in rows:
        value = row.get(key, "")
        if value in ("", None):
            continue
        try:
            values.append(float(value))
        except (TypeError, ValueError):
            continue
    return values


def summarize_records(records: list[dict[str, Any]]) -> list[dict[str, Any]]:
    groups: dict[tuple[str, str, str], list[dict[str, Any]]] = {}
    for record in records:
        key = (
            str(record.get("strategy", "")),
            str(record.get("compression", "")),
            str(record.get("tc_enabled", "")),
        )
        groups.setdefault(key, []).append(record)

    summaries: list[dict[str, Any]] = []
    for (strategy, compression, tc_enabled), group in sorted(groups.items()):
        successful = [row for row in group if row.get("success") is True]
        summary: dict[str, Any] = {
            "strategy": strategy,
            "compression": compression,
            "tc_enabled": tc_enabled,
            "runs": len(group),
            "successes": len(successful),
            "success_rate": round(len(successful) / len(group), 6) if group else 0,
        }
        for metric in SUMMARY_METRICS:
            values = numeric_values(successful, metric)
            if not values:
                summary[f"{metric}_mean"] = ""
                summary[f"{metric}_stdev"] = ""
                continue
            summary[f"{metric}_mean"] = round(statistics.mean(values), 6)
            summary[f"{metric}_stdev"] = round(statistics.stdev(values), 6) if len(values) > 1 else 0
        summaries.append(summary)
    return summaries


def write_summary(paths: tuple[Path, Path], records: list[dict[str, Any]]) -> None:
    summary_csv, summary_md = paths
    summaries = summarize_records(records)
    if not summaries:
        return
    fieldnames = list(summaries[0].keys())
    with summary_csv.open("w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=fieldnames, extrasaction="ignore")
        writer.writeheader()
        writer.writerows(summaries)

    columns = [
        "strategy",
        "compression",
        "runs",
        "successes",
        "success_rate",
        "transfer_packet_bytes_sent_mean",
        "transfer_duration_sec_mean",
        "transfer_retries_mean",
        "transfer_ignored_acks_mean",
        "wire_to_target_ratio_mean",
        "target_max_process_rss_kb_mean",
        "target_process_cpu_jiffies_mean",
    ]
    with summary_md.open("w", encoding="utf-8") as f:
        f.write("# Updater Metrics Summary\n\n")
        f.write("| " + " | ".join(columns) + " |\n")
        f.write("| " + " | ".join("---" for _ in columns) + " |\n")
        for summary in summaries:
            f.write("| " + " | ".join(str(summary.get(column, "")) for column in columns) + " |\n")


def write_records(paths: tuple[Path, Path, Path, Path], records: list[dict[str, Any]]) -> None:
    jsonl_path, csv_path, summary_csv, summary_md = paths
    with jsonl_path.open("w", encoding="utf-8") as f:
        for record in records:
            json.dump(record, f, sort_keys=True)
            f.write("\n")
    with csv_path.open("w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=CSV_FIELDS, extrasaction="ignore")
        writer.writeheader()
        writer.writerows(records)
    write_summary((summary_csv, summary_md), records)


def base_record(args: argparse.Namespace, run_id: str, iteration: int, strategy: str, compression: str | None) -> dict[str, Any]:
    tc_enabled = args.use_vm_tc or args.record_host_tc
    tc_location = "vm" if args.use_vm_tc else "host" if args.record_host_tc else "none"
    tc_loss_model = "gemodel" if args.use_vm_tc else "random" if args.record_host_tc else "none"
    return {
        "run_id": run_id,
        "iteration": iteration,
        "strategy": strategy,
        "compression": compression or "",
        "tc_enabled": tc_enabled,
        "tc_location": tc_location,
        "tc_iface": args.tc_iface if tc_enabled else "",
        "tc_destination": args.tc_destination if args.record_host_tc else "",
        "tc_ports": args.tc_ports if args.record_host_tc else "",
        "tc_rate": args.tc_rate if tc_enabled else "",
        "tc_burst": args.tc_burst if tc_enabled else "",
        "tc_latency": args.tc_latency if tc_enabled else "",
        "tc_delay": args.tc_delay if tc_enabled else "",
        "tc_jitter": args.tc_jitter if tc_enabled else "",
        "tc_loss_model": tc_loss_model,
        "tc_random_loss": args.tc_random_loss if args.record_host_tc else "",
        "tc_ge_p": args.tc_ge_p if args.use_vm_tc else "",
        "tc_ge_r": args.tc_ge_r if args.use_vm_tc else "",
        "tc_loss_bad": args.tc_loss_bad if args.use_vm_tc else "",
        "tc_loss_good": args.tc_loss_good if args.use_vm_tc else "",
        "tc_seed": args.tc_seed if tc_enabled else "",
        "seed": args.seed,
        "simulated_loss": args.loss,
        "signed_manifests": not args.no_signatures,
        "success": False,
        "error": "",
    }


def finish_transfer_record(
    record: dict[str, Any],
    transfer: dict[str, Any],
    base_payload: Path,
    target_payload: Path,
    validate_sec: float,
    activation_sec: float,
    scenario_sec: float,
    resource_snapshots: list[dict[str, float]],
    patch_bytes: int = 0,
    bundle_file_bytes: int = 0,
) -> None:
    target_bytes = target_payload.stat().st_size
    payload_bytes = int(transfer.get("payload_bytes", transfer.get("bundle_file_bytes", 0)))
    record.update(
        {
            "success": True,
            "base_payload_bytes": base_payload.stat().st_size,
            "target_payload_bytes": target_bytes,
            "patch_bytes": patch_bytes,
            "bundle_file_bytes": bundle_file_bytes,
            "transfer_packet_bytes_sent": transfer.get("packet_bytes_sent", 0),
            "transfer_payload_bytes": payload_bytes,
            "transfer_duration_sec": transfer.get("duration_sec", 0),
            "transfer_attempts": transfer.get("attempts", 0),
            "transfer_retries": transfer.get("retry_attempts", 0),
            "transfer_ack_timeouts": transfer.get("ack_timeouts", 0),
            "transfer_ignored_acks": transfer.get("ignored_acks", 0),
            "transfer_status_queries": transfer.get("status_queries", 0),
            "transfer_resumed_chunks": transfer.get("resumed_chunks", 0),
            "transfer_chunks_sent": transfer.get("chunks_sent", 0),
            "validate_duration_sec": round(validate_sec, 6),
            "activation_duration_sec": round(activation_sec, 6),
            "scenario_duration_sec": round(scenario_sec, 6),
            "patch_to_target_ratio": round((patch_bytes / target_bytes), 6) if patch_bytes else "",
            "wire_to_target_ratio": round((transfer.get("packet_bytes_sent", 0) / target_bytes), 6)
            if target_bytes
            else "",
            **aggregate_resource_snapshots(resource_snapshots),
        }
    )


def run_full_scenario(args: argparse.Namespace, root: Path, run_id: str, iteration: int) -> dict[str, Any]:
    record = base_record(args, run_id, iteration, "full", None)
    scenario_start = time.monotonic()
    base, target = make_payloads(root, args)
    resource_snapshots: list[dict[str, float]] = []
    try:
        prepare_target_for_scenario(args)
        resource_snapshots.append(collect_resource_snapshot(args))
        send_full(
            args,
            base,
            f"{run_id}-full-base-{iteration}",
            "1.0.0",
            root / "full-base-send.json",
            1000 + iteration * 10,
        )
        validate_current(args)
        activate(args, "1.0.0", require_ack=False)
        resource_snapshots.append(collect_resource_snapshot(args))
        target_metrics = send_full(
            args,
            target,
            f"{run_id}-full-target-{iteration}",
            "2.0.0",
            root / "full-target-send.json",
            1000 + iteration * 10 + 1,
        )
        resource_snapshots.append(collect_resource_snapshot(args))
        validate_sec = validate_current(args)
        resource_snapshots.append(collect_resource_snapshot(args))
        activation_sec = activate(args, "2.0.0", require_ack=True)
        resource_snapshots.append(collect_resource_snapshot(args))
        finish_transfer_record(
            record,
            target_metrics,
            base,
            target,
            validate_sec,
            activation_sec,
            time.monotonic() - scenario_start,
            resource_snapshots,
        )
    except CampaignPreflightError:
        raise
    except Exception as exc:
        record["error"] = str(exc)
        print(f"[error] full scenario failed: {exc}", file=sys.stderr)
    return record


def run_delta_scenario(args: argparse.Namespace, root: Path, run_id: str, iteration: int, compression: str) -> dict[str, Any]:
    record = base_record(args, run_id, iteration, "delta", compression)
    scenario_start = time.monotonic()
    base, target = make_payloads(root, args)
    resource_snapshots: list[dict[str, float]] = []
    try:
        prepare_target_for_scenario(args)
        resource_snapshots.append(collect_resource_snapshot(args))
        compression_seed = {"none": 0, "gzip": 100, "xz": 200}[compression]
        send_full(
            args,
            base,
            f"{run_id}-delta-base-{compression}-{iteration}",
            "1.0.0",
            root / f"delta-base-{compression}-send.json",
            2000 + compression_seed + iteration * 10,
        )
        validate_current(args)
        activate(args, "1.0.0", require_ack=False)
        resource_snapshots.append(collect_resource_snapshot(args))
        bundle_dir = root / f"delta-bundle-{compression}"
        build_metrics = build_delta(args, base, target, bundle_dir, f"{run_id}-delta-{compression}-{iteration}", compression)
        delta_metrics = send_delta(
            args,
            bundle_dir,
            root / f"delta-{compression}-send.json",
            2000 + compression_seed + iteration * 10 + 1,
        )
        resource_snapshots.append(collect_resource_snapshot(args))
        validate_sec = validate_current(args)
        resource_snapshots.append(collect_resource_snapshot(args))
        activation_sec = activate(args, "2.0.0", require_ack=True)
        resource_snapshots.append(collect_resource_snapshot(args))
        finish_transfer_record(
            record,
            delta_metrics,
            base,
            target,
            validate_sec,
            activation_sec,
            time.monotonic() - scenario_start,
            resource_snapshots,
            patch_bytes=int(build_metrics.get("patch_size", "0")),
            bundle_file_bytes=int(delta_metrics.get("bundle_file_bytes", 0)),
        )
    except CampaignPreflightError:
        raise
    except Exception as exc:
        record["error"] = str(exc)
        print(f"[error] delta/{compression} scenario failed: {exc}", file=sys.stderr)
    return record


def vm_tc_cmd(args: argparse.Namespace, action: str) -> str:
    env = (
        f"RATE={shell_quote(args.tc_rate)} "
        f"BURST={shell_quote(args.tc_burst)} "
        f"LATENCY={shell_quote(args.tc_latency)} "
        f"DELAY={shell_quote(args.tc_delay)} "
        f"JITTER={shell_quote(args.tc_jitter)} "
        f"GE_P={shell_quote(args.tc_ge_p)} "
        f"GE_R={shell_quote(args.tc_ge_r)} "
        f"GE_LOSS_BAD={shell_quote(args.tc_loss_bad)} "
        f"GE_LOSS_GOOD={shell_quote(args.tc_loss_good)} "
        f"SEED={shell_quote(args.tc_seed)} "
    )
    return env + f"satellite-uplink-tc {shell_quote(args.tc_iface)} {shell_quote(action)}"


def apply_tc(args: argparse.Namespace) -> None:
    print("[step] applying VM tc profile", flush=True)
    ssh_cmd(args, privileged_cmd(args, vm_tc_cmd(args, "pass")))
    ssh_cmd(args, privileged_cmd(args, vm_tc_cmd(args, "status")))


def clear_tc(args: argparse.Namespace) -> None:
    ssh_cmd(args, privileged_cmd(args, vm_tc_cmd(args, "stop")), check=False)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--dest", default="127.0.0.1")
    parser.add_argument("--ssh-host", default="127.0.0.1")
    parser.add_argument("--ssh-port", type=int, default=2222)
    parser.add_argument("--ssh-user", default="root")
    parser.add_argument("--ssh-config", default="/dev/null")
    parser.add_argument("--ssh-known-hosts", default="/dev/null")
    parser.add_argument("--ssh-control-path", default="/tmp/sat-updater-metrics-ssh-%r@%h:%p")
    parser.add_argument("--ssh-control-persist", default="10m")
    parser.add_argument("--no-ssh-multiplex", action="store_false", dest="ssh_multiplex")
    parser.add_argument("--remote-sudo", help="Privilege wrapper for remote root commands, e.g. 'sudo -n'")
    parser.add_argument("--sudo-validate-command", default="sudo -v")
    parser.add_argument("--no-sudo-validate", action="store_true")
    parser.add_argument("--update-port", type=int, default=40500)
    parser.add_argument("--delta-port", type=int, default=40501)
    parser.add_argument("--target", default="qemux86-64")
    parser.add_argument("--chunk-size", type=int, default=512)
    parser.add_argument("--delta-chunk-size", type=int, default=512)
    parser.add_argument("--delta-block-size", type=int, default=1024)
    parser.add_argument("--rate-bps", type=int, default=0)
    parser.add_argument("--loss", type=float, default=0.0)
    parser.add_argument("--timeout", type=float, default=2.0)
    parser.add_argument("--finalize-timeout", type=float, default=15.0)
    parser.add_argument("--retries", type=int, default=20)
    parser.add_argument(
        "--resume-transfer",
        action="store_true",
        help=(
            "include STATUS progress negotiation; disabled by default so the "
            "canonical single-contact campaign remains exactly reproducible"
        ),
    )
    parser.add_argument("--seed", type=int, default=1234)
    parser.add_argument("--command-timeout", type=float, default=240.0)
    parser.add_argument("--iterations", type=int, default=1)
    parser.add_argument("--strategies", default="full,delta")
    parser.add_argument("--compressions", default="gzip,xz,none")
    parser.add_argument("--payload-lines", type=int, default=256)
    parser.add_argument("--safe-checkpoint-delay", type=int, default=2)
    parser.add_argument("--output-dir", type=Path)
    parser.add_argument("--keep-artifacts", action="store_true")
    parser.add_argument(
        "--keep-target-artifacts",
        action="store_true",
        help="retain metrics-* staging, receiver, and installed-version artifacts on the target",
    )
    parser.add_argument(
        "--min-target-free-kb",
        type=int,
        default=32768,
        help="abort before a scenario when target root free space is below this KiB value",
    )
    parser.add_argument("--install-root", default="/opt/sat-firmware-metrics")
    parser.add_argument("--pid-file", default="/run/sat-firmware-metrics.pid")
    parser.add_argument("--control-dir", default="/run/sat-payload-metrics")
    parser.add_argument("--pending-file")
    parser.add_argument("--ready-file")
    parser.add_argument("--health-timeout", type=int, default=15)
    parser.add_argument("--handoff-timeout", type=int, default=30)
    parser.add_argument("--force-activate", action="store_true")
    parser.add_argument("--use-vm-tc", action="store_true")
    parser.add_argument(
        "--record-host-tc",
        action="store_true",
        help="record externally applied host tc settings; the caller must install and remove the qdisc",
    )
    parser.add_argument("--tc-iface", default="auto")
    parser.add_argument("--tc-destination", default="")
    parser.add_argument("--tc-ports", default="")
    parser.add_argument("--tc-rate", default="96kbit")
    parser.add_argument("--tc-burst", default="1600b")
    parser.add_argument("--tc-latency", default="2500ms")
    parser.add_argument("--tc-delay", default="80ms")
    parser.add_argument("--tc-jitter", default="30ms")
    parser.add_argument("--tc-random-loss", default="0%")
    parser.add_argument("--tc-ge-p", default="0.20%")
    parser.add_argument("--tc-ge-r", default="40%")
    parser.add_argument("--tc-loss-bad", default="95%")
    parser.add_argument("--tc-loss-good", default="0.05%")
    parser.add_argument("--tc-seed", type=int, default=424242)
    parser.add_argument("--tc-keep", action="store_true")
    parser.add_argument("--key-id", default="metrics-test")
    parser.add_argument("--signing-key")
    parser.add_argument("--public-key")
    parser.add_argument("--sign-tool", default=str(DEFAULT_SIGN_TOOL))
    parser.add_argument("--keygen-tool", default=str(DEFAULT_KEYGEN_TOOL))
    parser.add_argument("--no-signatures", action="store_true")
    parser.add_argument(
        "--no-status-bar",
        action="store_true",
        help="disable the sticky terminal progress bar",
    )
    args = parser.parse_args()

    if args.pending_file is None:
        args.pending_file = f"{args.control_dir}/update_pending"
    if args.ready_file is None:
        args.ready_file = f"{args.control_dir}/ready_for_handoff"
    if args.remote_sudo is None:
        args.remote_sudo = "" if args.ssh_user == "root" else "sudo -n"
    if args.no_sudo_validate:
        args.sudo_validate_command = ""
    if args.iterations <= 0:
        parser.error("--iterations must be positive")
    if args.min_target_free_kb < 0:
        parser.error("--min-target-free-kb must be non-negative")
    if not 0.0 <= args.loss < 1.0:
        parser.error("--loss must be in [0.0, 1.0)")
    if args.timeout <= 0 or args.finalize_timeout <= 0:
        parser.error("--timeout and --finalize-timeout must be positive")
    if args.use_vm_tc and args.record_host_tc:
        parser.error("--use-vm-tc and --record-host-tc are mutually exclusive")
    for compression in args.compressions.split(","):
        if compression and compression not in ("none", "gzip", "xz"):
            parser.error(f"unsupported compression: {compression}")
    return args


def main() -> int:
    global COMMAND_TIMEOUT_SEC
    args = parse_args()
    COMMAND_TIMEOUT_SEC = args.command_timeout
    run_id = dt.datetime.now(dt.UTC).strftime("metrics-%Y%m%dT%H%M%SZ")
    output_dir = args.output_dir or Path(tempfile.mkdtemp(prefix=f"sat-updater-{run_id}-"))
    output_dir.mkdir(parents=True, exist_ok=True)
    records: list[dict[str, Any]] = []
    jsonl_path = output_dir / "updater_metrics.jsonl"
    csv_path = output_dir / "updater_metrics.csv"
    summary_csv_path = output_dir / "updater_metrics_summary.csv"
    summary_md_path = output_dir / "updater_metrics_summary.md"
    strategies = [s for s in args.strategies.split(",") if s]
    compressions = [c for c in args.compressions.split(",") if c]
    scenarios_per_iteration = sum(
        1 if strategy == "full" else len(compressions) if strategy == "delta" else 0
        for strategy in strategies
    )
    total_scenarios = args.iterations * scenarios_per_iteration
    scenario_number = 0

    print(f"[info] output_dir={output_dir}", flush=True)
    validate_remote_sudo(args)
    remote_bootstrap(args)
    prepare_signature_keys(args, output_dir)
    if args.use_vm_tc:
        apply_tc(args)

    with TerminalStatusBar(not args.no_status_bar, output_dir.name) as status_bar:
        try:
            for iteration in range(1, args.iterations + 1):
                for strategy in strategies:
                    if strategy == "full":
                        scenario_number += 1
                        mode = "full"
                        status_bar.update_scenario(
                            iteration=iteration,
                            iterations=args.iterations,
                            scenario=scenario_number,
                            scenarios=total_scenarios,
                            mode=mode,
                        )
                        root = output_dir / f"iter-{iteration}-full"
                        root.mkdir(parents=True, exist_ok=True)
                        record = run_full_scenario(args, root, run_id, iteration)
                        records.append(record)
                        write_records((jsonl_path, csv_path, summary_csv_path, summary_md_path), records)
                        status_bar.update_scenario(
                            iteration=iteration,
                            iterations=args.iterations,
                            scenario=scenario_number,
                            scenarios=total_scenarios,
                            mode=mode,
                            result="ok" if record.get("success") else "failed",
                        )
                    elif strategy == "delta":
                        for compression in compressions:
                            scenario_number += 1
                            mode = f"delta+{compression}"
                            status_bar.update_scenario(
                                iteration=iteration,
                                iterations=args.iterations,
                                scenario=scenario_number,
                                scenarios=total_scenarios,
                                mode=mode,
                            )
                            root = output_dir / f"iter-{iteration}-delta-{compression}"
                            root.mkdir(parents=True, exist_ok=True)
                            record = run_delta_scenario(args, root, run_id, iteration, compression)
                            records.append(record)
                            write_records((jsonl_path, csv_path, summary_csv_path, summary_md_path), records)
                            status_bar.update_scenario(
                                iteration=iteration,
                                iterations=args.iterations,
                                scenario=scenario_number,
                                scenarios=total_scenarios,
                                mode=mode,
                                result="ok" if record.get("success") else "failed",
                            )
                    else:
                        raise ValueError(f"unknown strategy: {strategy}")
            status_bar.update_text(f"complete | {scenario_number}/{total_scenarios} scenarios")
        finally:
            if args.use_vm_tc and not args.tc_keep:
                print("[step] removing VM tc profile", flush=True)
                clear_tc(args)
            if not args.keep_artifacts:
                # Keep result files, remove bulky scenario directories.
                for child in output_dir.iterdir():
                    if child.is_dir() and child.name.startswith("iter-"):
                        shutil.rmtree(child, ignore_errors=True)

    print(f"[done] wrote {jsonl_path}", flush=True)
    print(f"[done] wrote {csv_path}", flush=True)
    print(f"[done] wrote {summary_csv_path}", flush=True)
    print(f"[done] wrote {summary_md_path}", flush=True)
    return 0 if all(r.get("success") for r in records) else 1


if __name__ == "__main__":
    raise SystemExit(main())
