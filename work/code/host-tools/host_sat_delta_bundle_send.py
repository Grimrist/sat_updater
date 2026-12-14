#!/usr/bin/env python3
"""Host-side UDP differential bundle sender for the CubeSat QEMU VM.

Protocol:
  SATBND/1 <TYPE> <UPDATE_ID> <NAME> <INDEX> <TOTAL> <SHA256> <SIZE> <BASE64>

TYPE is one of:
  MANIFEST  signed delta manifest sent before bundle data
  MANIFEST_SIG detached signature that authorizes the bundle contents
  INDEX     bundle file list
  STATUS    query verified persistent chunks for one indexed file
  FILE      one chunk of one bundle file
  FINALIZE  apply the reconstructed bundle on the VM

The VM-side receiver replies:
  ACK <TYPE> <UPDATE_ID> <NAME> <INDEX> OK <message>
  ACK <TYPE> <UPDATE_ID> <NAME> <INDEX> ERR <message>
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import random
import re
import socket
import sys
import time
from pathlib import Path


SAFE_NAME = re.compile(r"^[A-Za-z0-9._-]+$")
STATUS_WINDOW_CHUNKS = 128


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def read_key_value_file(path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    for raw_line in path.read_text(encoding="ascii").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        values[key] = value
    return values


def safe_file_name(name: str) -> str:
    if "/" in name or name in ("", ".", "..") or not SAFE_NAME.match(name):
        raise ValueError(f"unsafe bundle file name: {name}")
    return name


def make_packet(
    kind: str,
    update_id: str,
    name: str,
    index: int,
    total: int,
    data: bytes,
) -> bytes:
    encoded = base64.b64encode(data).decode("ascii")
    header = (
        f"SATBND/1 {kind} {update_id} {name} {index} {total} "
        f"{sha256_bytes(data)} {len(data)} "
    )
    return (header + encoded).encode("ascii")


def send_with_ack(
    sock: socket.socket,
    addr: tuple[str, int],
    packet: bytes,
    kind: str,
    update_id: str,
    name: str,
    index: int,
    retries: int,
    loss: float,
    rate_bps: int,
    metrics: dict[str, int],
) -> str:
    expected = f"ACK {kind} {update_id} {name} {index} "
    base_timeout = sock.gettimeout()

    for attempt in range(1, retries + 1):
        metrics["attempts"] += 1
        metrics[f"attempts_{kind.lower()}"] = metrics.get(f"attempts_{kind.lower()}", 0) + 1
        if random.random() < loss:
            metrics["simulated_losses"] += 1
            print(
                f"[send] simulated outbound loss kind={kind} name={name} "
                f"index={index} attempt={attempt} bytes={len(packet)}"
            )
        else:
            sock.sendto(packet, addr)
            metrics["packets_sent"] += 1
            metrics["packet_bytes_sent"] += len(packet)
            print(
                f"[send] kind={kind} name={name} index={index} attempt={attempt} "
                f"packet_bytes={len(packet)} sent_at={time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())}"
            )

        if rate_bps > 0:
            time.sleep((len(packet) * 8) / rate_bps)

        deadline = None if base_timeout is None else time.monotonic() + base_timeout
        while True:
            if deadline is not None:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    metrics["ack_timeouts"] += 1
                    print(f"[recv] timeout kind={kind} name={name} index={index} attempt={attempt}")
                    break
                sock.settimeout(remaining)

            try:
                ack, _ = sock.recvfrom(4096)
            except socket.timeout:
                metrics["ack_timeouts"] += 1
                print(f"[recv] timeout kind={kind} name={name} index={index} attempt={attempt}")
                break

            text = ack.decode("utf-8", errors="replace").strip()
            metrics["acks_ok_or_err"] += 1
            metrics["acks_received"] = metrics.get("acks_received", 0) + 1
            print(f"[recv] {text}")
            if text.startswith(expected + "OK"):
                sock.settimeout(base_timeout)
                return text
            if text.startswith(expected + "ERR"):
                sock.settimeout(base_timeout)
                metrics["ack_errors"] += 1
                raise RuntimeError(
                    f"receiver rejected {kind} name={name} index={index}: {text}"
                )

            metrics["ignored_acks"] = metrics.get("ignored_acks", 0) + 1
            print(f"[recv] ignored unexpected ACK while waiting for {kind} {name}:{index}")

        sock.settimeout(base_timeout)

    raise TimeoutError(f"no ACK after {retries} attempts for {kind} {name}:{index}")


def ack_message(ack: str) -> str:
    marker = " OK "
    if marker not in ack:
        raise ValueError(f"malformed successful ACK: {ack}")
    return ack.split(marker, 1)[1]


def query_received_chunks(
    sock: socket.socket,
    addr: tuple[str, int],
    update_id: str,
    name: str,
    chunks: list[bytes],
    args: argparse.Namespace,
    metrics: dict[str, int],
) -> set[int]:
    """Return verified chunks already stored for one bundle file."""
    metrics["status_queries"] += 1
    count_ack = send_with_ack(
        sock,
        addr,
        make_packet("STATUS", update_id, name, 0, 0, b""),
        "STATUS",
        update_id,
        name,
        0,
        args.retries,
        args.loss,
        args.rate_bps,
        metrics,
    )
    count_fields = dict(
        field.split("=", 1)
        for field in ack_message(count_ack).split()
        if "=" in field
    )
    stored = int(count_fields.get("stored", "0"))
    if stored == 0:
        return set()

    received: set[int] = set()
    for start in range(0, len(chunks), STATUS_WINDOW_CHUNKS):
        window = chunks[start : start + STATUS_WINDOW_CHUNKS]
        hashes = "".join(f"{sha256_bytes(chunk)}\n" for chunk in window).encode("ascii")
        metrics["status_queries"] += 1
        ack = send_with_ack(
            sock,
            addr,
            make_packet("STATUS", update_id, name, start, len(window), hashes),
            "STATUS",
            update_id,
            name,
            start,
            args.retries,
            args.loss,
            args.rate_bps,
            metrics,
        )
        fields = dict(
            field.split("=", 1)
            for field in ack_message(ack).split()
            if "=" in field
        )
        bitmap_hex = fields.get("bitmap", "")
        expected_bytes = (len(window) + 7) // 8
        if len(bitmap_hex) != expected_bytes * 2:
            raise ValueError(f"invalid STATUS bitmap: {ack}")
        bitmap = bytes.fromhex(bitmap_hex)
        for offset in range(len(window)):
            if bitmap[offset // 8] & (1 << (offset % 8)):
                received.add(start + offset)
    return received


def chunks_for(data: bytes, chunk_size: int) -> list[bytes]:
    chunks = [data[i : i + chunk_size] for i in range(0, len(data), chunk_size)]
    return chunks or [b""]


def bundle_files(bundle_dir: Path) -> tuple[str, list[tuple[str, bytes, list[bytes]]]]:
    manifest_path = bundle_dir / "manifest"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"bundle manifest not found: {manifest_path}")

    manifest = read_key_value_file(manifest_path)
    update_id = manifest.get("UPDATE_ID", "")
    if not update_id or not SAFE_NAME.match(update_id):
        raise ValueError("bundle manifest missing safe UPDATE_ID")

    patch = safe_file_name(manifest.get("PATCH", ""))
    payload_manifest = safe_file_name(manifest.get("PAYLOAD_MANIFEST", "payload.manifest"))
    names = [
        "manifest",
        "manifest.sig",
        payload_manifest,
        f"{payload_manifest}.sig",
        patch,
    ]

    files: list[tuple[str, bytes, list[bytes]]] = []
    seen: set[str] = set()
    for name in names:
        if name in seen:
            continue
        seen.add(name)
        path = bundle_dir / name
        if not path.is_file():
            raise FileNotFoundError(f"bundle file not found: {path}")
        files.append((name, path.read_bytes(), []))
    return update_id, files


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--dest", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=40501)
    parser.add_argument("--bundle-dir", required=True, type=Path)
    parser.add_argument("--update-id")
    parser.add_argument("--chunk-size", type=int, default=1024)
    parser.add_argument("--rate-bps", type=int, default=9600)
    parser.add_argument("--loss", type=float, default=0.0)
    parser.add_argument("--retries", type=int, default=20)
    parser.add_argument("--timeout", type=float, default=2.0)
    parser.add_argument(
        "--finalize-timeout",
        type=float,
        default=15.0,
        help="ACK timeout for FINALIZE, which verifies, reconstructs, and stages the bundle",
    )
    parser.add_argument("--seed", type=int, default=1234)
    parser.add_argument(
        "--resume",
        dest="resume",
        action="store_true",
        default=True,
        help="query verified receiver progress and skip chunks already stored (default)",
    )
    parser.add_argument(
        "--no-resume",
        dest="resume",
        action="store_false",
        help="send every chunk without querying receiver progress",
    )
    parser.add_argument(
        "--stop-after-chunks",
        type=int,
        help=(
            "stop successfully after this many newly acknowledged file chunks "
            "without FINALIZE; intended for deterministic contact-window tests"
        ),
    )
    parser.add_argument("--metrics-json", help="Write transfer metrics as JSON")
    args = parser.parse_args()

    if args.chunk_size <= 0 or args.chunk_size > 48000:
        parser.error("--chunk-size must be between 1 and 48000")
    if not 0.0 <= args.loss < 1.0:
        parser.error("--loss must be in [0.0, 1.0)")
    if args.rate_bps < 0:
        parser.error("--rate-bps must be >= 0")
    if args.timeout <= 0 or args.finalize_timeout <= 0:
        parser.error("--timeout and --finalize-timeout must be positive")
    if args.stop_after_chunks is not None and args.stop_after_chunks <= 0:
        parser.error("--stop-after-chunks must be positive")
    if args.update_id is not None and not SAFE_NAME.match(args.update_id):
        parser.error("--update-id contains unsafe characters")
    return args


def main() -> int:
    args = parse_args()
    random.seed(args.seed)

    manifest_update_id, files = bundle_files(args.bundle_dir)
    update_id = args.update_id or manifest_update_id
    if update_id != manifest_update_id:
        raise ValueError("--update-id must match bundle manifest UPDATE_ID")

    file_data = {name: data for name, data, _ in files}
    manifest_data = file_data["manifest"]
    manifest_sig_data = file_data["manifest.sig"]
    prepared: list[tuple[str, bytes, list[bytes]]] = []
    index_lines: list[str] = []
    for name, data, _ in files:
        if name in ("manifest", "manifest.sig"):
            continue
        chunks = chunks_for(data, args.chunk_size)
        prepared.append((name, data, chunks))
        index_lines.append(f"FILE {name} {len(data)} {sha256_bytes(data)} {len(chunks)}")
    index = ("\n".join(index_lines) + "\n").encode("ascii")

    print(f"[info] bundle={args.bundle_dir}")
    print(f"[info] update_id={update_id}")
    print(f"[info] files={len(files)} dest={args.dest}:{args.port}")
    print(f"[info] chunk_size_limit={args.chunk_size} rate_bps={args.rate_bps} simulated_loss={args.loss}")
    print(f"[info] ack_timeout_sec={args.timeout} finalize_timeout_sec={args.finalize_timeout}")
    print(f"[file] name=manifest bytes={len(manifest_data)} sha256={sha256_bytes(manifest_data)} chunks=1")
    print(f"[file] name=manifest.sig bytes={len(manifest_sig_data)} sha256={sha256_bytes(manifest_sig_data)} chunks=1")
    for name, data, chunks in prepared:
        print(f"[file] name={name} bytes={len(data)} sha256={sha256_bytes(data)} chunks={len(chunks)}")

    total_file_bytes = sum(len(data) for _, data, _ in files)
    total_chunks = 2 + sum(len(chunks) for _, _, chunks in prepared)
    metrics = {
        "protocol": "SATBND/1",
        "update_id": update_id,
        "bundle_dir": str(args.bundle_dir),
        "files": len(files),
        "bundle_file_bytes": total_file_bytes,
        "index_bytes": len(index),
        "chunks": total_chunks,
        "chunk_size": args.chunk_size,
        "rate_bps": args.rate_bps,
        "simulated_loss": args.loss,
        "ack_timeout_sec": args.timeout,
        "finalize_timeout_sec": args.finalize_timeout,
        "attempts": 0,
        "packets_sent": 0,
        "packet_bytes_sent": 0,
        "simulated_losses": 0,
        "ack_timeouts": 0,
        "acks_ok_or_err": 0,
        "acks_received": 0,
        "ignored_acks": 0,
        "ack_errors": 0,
        "status_queries": 0,
        "resumed_chunks": 0,
        "chunks_sent": 0,
        "stopped_early": False,
    }

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(args.timeout)
    addr = (args.dest, args.port)
    started = time.monotonic()

    try:
        send_with_ack(
            sock,
            addr,
            make_packet("MANIFEST", update_id, "manifest", 0, 0, manifest_data),
            "MANIFEST",
            update_id,
            "manifest",
            0,
            args.retries,
            args.loss,
            args.rate_bps,
            metrics,
        )
        send_with_ack(
            sock,
            addr,
            make_packet(
                "MANIFEST_SIG", update_id, "manifest.sig", 0, 0,
                manifest_sig_data,
            ),
            "MANIFEST_SIG",
            update_id,
            "manifest.sig",
            0,
            args.retries,
            args.loss,
            args.rate_bps,
            metrics,
        )
        send_with_ack(
            sock,
            addr,
            make_packet("INDEX", update_id, "index", 0, len(prepared), index),
            "INDEX",
            update_id,
            "index",
            0,
            args.retries,
            args.loss,
            args.rate_bps,
            metrics,
        )

        for name, _, chunks in prepared:
            received_chunks = (
                query_received_chunks(sock, addr, update_id, name, chunks, args, metrics)
                if args.resume
                else set()
            )
            metrics["resumed_chunks"] += len(received_chunks)
            if received_chunks:
                print(
                    f"[resume] file={name} verified_chunks={len(received_chunks)}/"
                    f"{len(chunks)}"
                )
            for idx, chunk in enumerate(chunks):
                if idx in received_chunks:
                    print(f"[resume] skip verified file={name} chunk={idx}")
                    continue
                print(f"[chunk] file={name} index={idx} size_bytes={len(chunk)} sha256={sha256_bytes(chunk)}")
                metrics["chunks_sent"] += 1
                send_with_ack(
                    sock,
                    addr,
                    make_packet("FILE", update_id, name, idx, len(chunks), chunk),
                    "FILE",
                    update_id,
                    name,
                    idx,
                    args.retries,
                    args.loss,
                    args.rate_bps,
                    metrics,
                )
                if (
                    args.stop_after_chunks is not None
                    and metrics["chunks_sent"] >= args.stop_after_chunks
                ):
                    metrics["stopped_early"] = True
                    metrics["duration_sec"] = round(time.monotonic() - started, 6)
                    expected_packets = (
                        3
                        + metrics["chunks_sent"]
                        + metrics["status_queries"]
                    )
                    metrics["retry_attempts"] = metrics["attempts"] - expected_packets
                    if args.metrics_json:
                        with open(args.metrics_json, "w", encoding="utf-8") as f:
                            json.dump(metrics, f, sort_keys=True)
                            f.write("\n")
                    print(
                        "[done] transfer intentionally stopped before FINALIZE "
                        f"after_chunks={metrics['chunks_sent']}"
                    )
                    return 0

        sock.settimeout(args.finalize_timeout)
        send_with_ack(
            sock,
            addr,
            make_packet("FINALIZE", update_id, "-", 0, 0, b""),
            "FINALIZE",
            update_id,
            "-",
            0,
            args.retries,
            args.loss,
            args.rate_bps,
            metrics,
        )
    finally:
        sock.close()

    metrics["duration_sec"] = round(time.monotonic() - started, 6)
    expected_packets = 4 + metrics["chunks_sent"] + metrics["status_queries"]
    metrics["retry_attempts"] = metrics["attempts"] - expected_packets
    if args.metrics_json:
        with open(args.metrics_json, "w", encoding="utf-8") as f:
            json.dump(metrics, f, sort_keys=True)
            f.write("\n")

    print("[done] delta bundle transfer complete")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        raise SystemExit(130)
    except Exception as exc:
        print(f"[error] {exc}", file=sys.stderr)
        raise SystemExit(1)
