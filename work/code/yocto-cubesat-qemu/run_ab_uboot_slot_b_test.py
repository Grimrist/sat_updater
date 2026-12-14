#!/usr/bin/env python3
#
# End-to-end genericarm64 U-Boot A/B rootfs cycle test.
#
# The test copies the deploy WIC to build-cubesat-genericarm64/tmp/slot-b-cycle,
# mirrors rootfs A into rootfs B, boots the disposable image through U-Boot,
# arms slot B from Linux, reboots, and verifies that firstboot promotes slot B.

import argparse
import json
import os
import pty
import select
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path


SCRIPT_DIR = Path(__file__).resolve().parent
MACHINE = "genericarm64"
IMAGE = "cubesat-minimal-image"
DEFAULT_TIMEOUT = 900


class TestError(Exception):
    pass


class QemuSession:
    def __init__(self, cmd, cwd, log_path, timeout, verbose):
        self.cmd = cmd
        self.cwd = cwd
        self.log_path = log_path
        self.timeout = timeout
        self.verbose = verbose
        self.transcript = ""
        self.search_pos = 0
        self.master_fd = None
        self.proc = None
        self.log = None

    def __enter__(self):
        master_fd, slave_fd = pty.openpty()
        self.master_fd = master_fd
        self.log = self.log_path.open("w", encoding="utf-8", errors="replace")
        self.proc = subprocess.Popen(
            self.cmd,
            cwd=self.cwd,
            stdin=slave_fd,
            stdout=slave_fd,
            stderr=slave_fd,
            close_fds=True,
        )
        os.close(slave_fd)
        return self

    def __exit__(self, exc_type, exc, tb):
        self.close()

    def close(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        if self.master_fd is not None:
            try:
                os.close(self.master_fd)
            except OSError:
                pass
            self.master_fd = None
        if self.log:
            self.log.close()
            self.log = None

    def _read_available(self, timeout):
        ready, _, _ = select.select([self.master_fd], [], [], timeout)
        if not ready:
            return False
        try:
            data = os.read(self.master_fd, 8192)
        except OSError:
            return False
        if not data:
            return False
        text = data.decode("utf-8", errors="replace")
        self.transcript += text
        self.log.write(text)
        self.log.flush()
        if self.verbose:
            print(text, end="", flush=True)
        return True

    def wait_for(self, patterns, label, timeout=None):
        if isinstance(patterns, str):
            patterns = [patterns]
        timeout = self.timeout if timeout is None else timeout
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            matches = []
            for pattern in patterns:
                index = self.transcript.find(pattern, self.search_pos)
                if index != -1:
                    matches.append((index, pattern))
            if matches:
                index, pattern = min(matches, key=lambda item: item[0])
                self.search_pos = index + len(pattern)
                return pattern
            if self.proc.poll() is not None:
                self._drain()
                raise TestError(
                    f"QEMU exited while waiting for {label} "
                    f"(exit={self.proc.returncode})"
                )
            remaining = max(0.1, min(0.5, deadline - time.monotonic()))
            self._read_available(remaining)
        raise TestError(f"timed out waiting for {label}")

    def wait_exit(self, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self._drain()
            if self.proc.poll() is not None:
                return self.proc.returncode
            time.sleep(0.2)
        raise TestError("timed out waiting for QEMU to exit")

    def _drain(self):
        while self.master_fd is not None:
            ready, _, _ = select.select([self.master_fd], [], [], 0)
            if not ready:
                return
            if not self._read_available(0):
                return

    def send(self, text):
        os.write(self.master_fd, text.encode("utf-8"))


def run(cmd, *, cwd=SCRIPT_DIR, capture=False):
    kwargs = {
        "cwd": cwd,
        "check": True,
        "text": True,
    }
    if capture:
        kwargs["stdout"] = subprocess.PIPE
    return subprocess.run(cmd, **kwargs)


def require_file(path, hint):
    if not path.exists():
        raise TestError(f"missing {hint}: {path}")


def load_partitions(wic_path):
    result = run(["sfdisk", "-J", str(wic_path)], capture=True)
    data = json.loads(result.stdout)
    partitions = data["partitiontable"]["partitions"]
    by_name = {part.get("name"): part for part in partitions}
    try:
        rootfs_a = by_name["rootfs-a"]
        rootfs_b = by_name["rootfs-b"]
    except KeyError as exc:
        raise TestError("WIC is missing rootfs-a/rootfs-b partitions") from exc
    if rootfs_a["size"] != rootfs_b["size"]:
        raise TestError(
            f"rootfs slot sizes differ: A={rootfs_a['size']} B={rootfs_b['size']}"
        )
    return rootfs_a, rootfs_b


def prepare_wic(source_wic, test_wic):
    test_wic.parent.mkdir(parents=True, exist_ok=True)
    print(f"Preparing disposable WIC: {test_wic}", flush=True)
    run(["cp", "--sparse=always", str(source_wic), str(test_wic)])
    rootfs_a, rootfs_b = load_partitions(test_wic)
    print(
        "Mirroring rootfs A to B: "
        f"skip={rootfs_a['start']} seek={rootfs_b['start']} count={rootfs_a['size']}",
        flush=True,
    )
    run(
        [
            "dd",
            f"if={test_wic}",
            f"of={test_wic}",
            "bs=512",
            f"skip={rootfs_a['start']}",
            f"seek={rootfs_b['start']}",
            f"count={rootfs_a['size']}",
            "conv=notrunc",
            "status=progress",
        ]
    )


def qemu_cmd(qemu_bin, test_wic, uboot_bin):
    return [
        str(qemu_bin),
        "-object",
        "rng-random,filename=/dev/urandom,id=rng0",
        "-device",
        "virtio-rng-pci,rng=rng0",
        "-drive",
        f"id=root,file={test_wic},if=none,format=raw",
        "-device",
        "virtio-blk-pci,drive=root",
        "-machine",
        "virt",
        "-cpu",
        "cortex-a76",
        "-smp",
        "4",
        "-m",
        "1024",
        "-serial",
        "mon:stdio",
        "-serial",
        "null",
        "-nographic",
        "-device",
        "virtio-gpu-pci",
        "-bios",
        str(uboot_bin),
    ]


def login(session):
    session.wait_for("genericarm64 login:", "Linux login prompt")
    session.send("root\n")
    session.wait_for("root@genericarm64:~#", "root shell prompt")
    session.send("stty -echo\n")
    session.wait_for("root@genericarm64:~#", "root shell prompt after disabling echo")


def arm_slot_b(session):
    commands = [
        "fw_setenv -c /etc/fw_env.config sat_ab_state pending",
        "fw_setenv -c /etc/fw_env.config sat_active_slot A",
        "fw_setenv -c /etc/fw_env.config sat_good_slot A",
        "fw_setenv -c /etc/fw_env.config sat_boot_slot A",
        "fw_setenv -c /etc/fw_env.config sat_pending_slot B",
        "fw_setenv -c /etc/fw_env.config sat_previous_slot A",
        "fw_setenv -c /etc/fw_env.config sat_attempts_remaining 1",
        "fw_setenv -c /etc/fw_env.config sat_slot_a_root /dev/vda3",
        "fw_setenv -c /etc/fw_env.config sat_slot_b_root /dev/vda4",
        "sync",
        "fw_printenv -c /etc/fw_env.config sat_ab_state sat_active_slot "
        "sat_good_slot sat_boot_slot sat_pending_slot sat_previous_slot "
        "sat_attempts_remaining sat_slot_a_root sat_slot_b_root",
        "echo __SAT_ARMED__",
        "reboot",
    ]
    session.send("\n".join(commands) + "\n")
    session.wait_for("__SAT_ARMED__", "slot-B arm marker", timeout=120)


def verify_slot_b(session):
    commands = [
        "printf '__SAT_CMDLINE__%s\\n' \"$(cat /proc/cmdline)\"",
        "awk '$2 == \"/\" {print \"__SAT_ROOT_MOUNT__\" $1 \" \" $3}' /proc/mounts",
        "sat-rootfs-ab status --boot-backend uboot-env "
        "--fw-env-config /etc/fw_env.config | sed 's/^/__SAT_STATUS__/'",
        "fw_printenv -c /etc/fw_env.config sat_ab_state sat_active_slot "
        "sat_good_slot sat_boot_slot sat_pending_slot sat_previous_slot "
        "sat_attempts_remaining sat_slot_a_root sat_slot_b_root | "
        "sed 's/^/__SAT_ENV__/'",
        "journalctl -u sat-rootfs-ab-firstboot.service --no-pager -n 30 | "
        "sed 's/^/__SAT_JOURNAL__/'",
        "echo __SAT_VERIFY_DONE__",
        "poweroff",
    ]
    session.send("\n".join(commands) + "\n")
    session.wait_for("__SAT_VERIFY_DONE__", "verification marker", timeout=180)


def require_transcript(session, needle, label):
    if needle not in session.transcript:
        raise TestError(f"missing {label}: {needle}")


def assert_success(session):
    required = [
        ("sat-rootfs-ab: state=pending good=A pending=B attempts=1", "pending B in U-Boot"),
        ("sat-rootfs-ab: persisted candidate boot state", "U-Boot persisted attempt state"),
        ("sat-rootfs-ab: booting slot B root=/dev/vda4", "U-Boot selected slot B"),
        ("__SAT_CMDLINE__console=ttyAMA0,115200 console=hvc0 root=/dev/vda4", "slot-B kernel cmdline"),
        ("sat_boot_slot=B", "slot-B cmdline marker"),
        ("__SAT_ROOT_MOUNT__/dev/vda4 ext4", "slot-B root mount"),
        ("__SAT_STATUS__STATE=active", "active status"),
        ("__SAT_STATUS__ACTIVE_SLOT=B", "active slot B"),
        ("__SAT_STATUS__GOOD_SLOT=B", "good slot B"),
        ("__SAT_STATUS__BOOT_SLOT=B", "boot slot B"),
        ("__SAT_STATUS__PENDING_SLOT=", "pending slot cleared"),
        ("__SAT_ENV__sat_ab_state=active", "active U-Boot env"),
        ("__SAT_ENV__sat_active_slot=B", "active env slot B"),
        ("__SAT_ENV__sat_good_slot=B", "good env slot B"),
        ("__SAT_ENV__sat_boot_slot=B", "boot env slot B"),
        ("candidate slot B validated from state=pending; marking good", "firstboot validation"),
    ]
    for needle, label in required:
        require_transcript(session, needle, label)


def parse_args():
    parser = argparse.ArgumentParser(
        description="Run the genericarm64 U-Boot slot-B A/B rootfs reboot test."
    )
    default_build = SCRIPT_DIR / "build-cubesat-genericarm64"
    build_dir = Path(os.environ.get("BUILD_DIR", default_build))

    parser.add_argument("--build-dir", type=Path, default=build_dir)
    parser.add_argument(
        "--source-wic",
        type=Path,
        default=Path(os.environ["SOURCE_WIC"]) if "SOURCE_WIC" in os.environ else None,
    )
    parser.add_argument(
        "--test-wic",
        type=Path,
        default=Path(os.environ["TEST_WIC"]) if "TEST_WIC" in os.environ else None,
    )
    parser.add_argument(
        "--u-boot",
        type=Path,
        default=Path(os.environ["UBOOT_BIN"]) if "UBOOT_BIN" in os.environ else None,
    )
    parser.add_argument(
        "--qemu-bin",
        type=Path,
        default=Path(os.environ["QEMU_BIN"]) if "QEMU_BIN" in os.environ else None,
    )
    parser.add_argument(
        "--timeout",
        type=int,
        default=int(os.environ.get("TIMEOUT", DEFAULT_TIMEOUT)),
        help="overall wait timeout for long QEMU phases, in seconds",
    )
    parser.add_argument(
        "--no-prepare",
        action="store_true",
        help="reuse --test-wic instead of copying and mirroring rootfs A to B",
    )
    parser.add_argument(
        "--verbose",
        action="store_true",
        default=os.environ.get("VERBOSE", "0") == "1",
        help="stream the raw QEMU serial transcript to stdout",
    )
    args = parser.parse_args()

    deploy_dir = args.build_dir / "tmp/deploy/images" / MACHINE
    test_dir = args.build_dir / "tmp/slot-b-cycle"
    qemu_bin = (
        args.build_dir
        / "tmp/work/x86_64-linux/qemu-helper-native/1.0/"
        "recipe-sysroot-native/usr/bin/qemu-system-aarch64"
    )
    if args.source_wic is None:
        args.source_wic = deploy_dir / f"{IMAGE}-{MACHINE}.rootfs.wic"
    if args.test_wic is None:
        args.test_wic = test_dir / "slot-b-cycle.wic"
    if args.u_boot is None:
        args.u_boot = deploy_dir / "u-boot.bin"
    if args.qemu_bin is None:
        args.qemu_bin = qemu_bin
    return args


def main():
    args = parse_args()
    source_wic = args.source_wic.resolve()
    test_wic = args.test_wic.resolve()
    uboot_bin = args.u_boot.resolve()
    qemu_bin = args.qemu_bin.resolve()
    log_path = test_wic.with_suffix(".log")

    require_file(source_wic, "genericarm64 deploy WIC")
    require_file(uboot_bin, "genericarm64 U-Boot binary")
    require_file(qemu_bin, "qemu-system-aarch64")

    if not args.no_prepare:
        prepare_wic(source_wic, test_wic)
    else:
        require_file(test_wic, "prepared test WIC")

    print(f"Serial log: {log_path}", flush=True)
    cmd = qemu_cmd(qemu_bin, test_wic, uboot_bin)
    session = None
    try:
        with QemuSession(cmd, SCRIPT_DIR, log_path, args.timeout, args.verbose) as session:
            print("Booting baseline slot A...", flush=True)
            login(session)
            print("Arming pending slot B and rebooting...", flush=True)
            arm_slot_b(session)
            session.wait_for(
                [
                    "sat-rootfs-ab: booting slot B root=/dev/vda4",
                    "Kernel command line: console=ttyAMA0,115200 console=hvc0 root=/dev/vda4",
                ],
                "slot-B U-Boot/Linux boot evidence",
                timeout=args.timeout,
            )
            print("Waiting for slot B login...", flush=True)
            login(session)
            print("Collecting slot-B verification and powering off...", flush=True)
            verify_slot_b(session)
            assert_success(session)
            session.wait_exit(timeout=120)
    except KeyboardInterrupt:
        if session:
            session.close()
        print("\nInterrupted; QEMU was stopped.", file=sys.stderr, flush=True)
        return 130
    except (subprocess.CalledProcessError, TestError) as exc:
        if session:
            session.close()
        print(f"FAIL: {exc}", file=sys.stderr, flush=True)
        print(f"Raw serial log: {log_path}", file=sys.stderr, flush=True)
        return 1

    print("PASS: U-Boot A/B slot-B reboot cycle promoted slot B.", flush=True)
    return 0


if __name__ == "__main__":
    signal.signal(signal.SIGINT, signal.default_int_handler)
    sys.exit(main())
