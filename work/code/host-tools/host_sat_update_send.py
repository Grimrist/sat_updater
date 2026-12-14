#!/usr/bin/env python3
"""Host-side UDP update sender for the CubeSat QEMU VM.

Protocol:
  SATUPD/1 <TYPE> <UPDATE_ID> <INDEX> <TOTAL> <SHA256> <SIZE> <BASE64>

TYPE is one of:
  MANIFEST
  MANIFEST_SIG
  STATUS
  CHUNK
  FINALIZE

STATUS queries persistent receiver progress. The receiver re-hashes stored
chunks and returns a bitmap, allowing a later sender process or contact window
to transmit only missing or invalid chunks.

The VM-side receiver replies:
  ACK <TYPE> <UPDATE_ID> <INDEX> OK <message>
  ACK <TYPE> <UPDATE_ID> <INDEX> ERR <message>

Example:
  python3 work/code/host-tools/host_sat_update_send.py \
    --payload /tmp/payload.tar \
    --update-id demo-net-001 \
    --version 1.0.0 \
    --dest 127.0.0.1 \
    --port 40500 \
    --chunk-size 256 \
    --rate-bps 9600 \
    --loss 0.10
"""

from __future__ import annotations

import argparse
import base64
import json
import hashlib
import os
import random
import socket
import subprocess
import sys
import time
import tempfile


NEGATIVE_TESTS = (
    "none",
    "tamper-manifest-after-sign",
    "signed-wrong-update-id",
    "signed-bad-chunks",
    "signed-bad-size",
    "signed-bad-sha256",
)

STATUS_WINDOW_CHUNKS = 128


class ReceiverRejected(RuntimeError):
    def __init__(self, kind: str, index: int, ack: str) -> None:
        super().__init__(f"receiver rejected {kind} index={index}: {ack}")
        self.kind = kind
        self.index = index
        self.ack = ack


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def replace_manifest_field(manifest: bytes, key: str, value: str) -> bytes:
    prefix = f"{key}="
    lines = manifest.decode("ascii").splitlines()
    replaced = False
    out: list[str] = []

    for line in lines:
        if line.startswith(prefix):
            out.append(prefix + value)
            replaced = True
        else:
            out.append(line)
    if not replaced:
        out.append(prefix + value)
    return ("\n".join(out) + "\n").encode("ascii")


def make_manifest(args: argparse.Namespace, payload: bytes, chunks: int) -> bytes:
    manifest = (
        f"UPDATE_ID={args.update_id}\n"
        f"VERSION={args.version}\n"
        "PAYLOAD=payload.tar\n"
        f"SHA256={sha256_bytes(payload)}\n"
        f"SIZE={len(payload)}\n"
        f"TARGET={args.target}\n"
        f"SECURITY_VERSION={args.security_version}\n"
        f"CHUNKS={chunks}\n"
        f"KEY_ID={args.key_id}\n"
        f"SIGNATURE_ALG={args.signature_alg}\n"
    )
    return manifest.encode("ascii")


def apply_negative_manifest_before_sign(args: argparse.Namespace, manifest: bytes) -> bytes:
    if args.negative_test == "signed-wrong-update-id":
        return replace_manifest_field(manifest, "UPDATE_ID", f"{args.update_id}-manifest-mismatch")
    if args.negative_test == "signed-bad-chunks":
        return replace_manifest_field(manifest, "CHUNKS", "0")
    if args.negative_test == "signed-bad-size":
        return replace_manifest_field(manifest, "SIZE", "not-a-size")
    if args.negative_test == "signed-bad-sha256":
        return replace_manifest_field(manifest, "SHA256", "not-a-sha256")
    return manifest


def apply_negative_manifest_after_sign(args: argparse.Namespace, manifest: bytes) -> bytes:
    if args.negative_test == "tamper-manifest-after-sign":
        return replace_manifest_field(manifest, "VERSION", f"{args.version}-tampered")
    return manifest


def sign_manifest(args: argparse.Namespace, manifest: bytes) -> bytes | None:
    if args.signing_key is None:
        return None

    with tempfile.TemporaryDirectory(prefix="sat-update-sign-") as tmp:
        manifest_path = os.path.join(tmp, "manifest")
        sig_path = manifest_path + ".sig"
        with open(manifest_path, "wb") as f:
            f.write(manifest)
        subprocess.run(
            [
                args.sign_tool,
                "--private-key",
                args.signing_key,
                manifest_path,
                sig_path,
            ],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        with open(sig_path, "rb") as f:
            return f.read()


def make_packet(kind: str, update_id: str, index: int, total: int, data: bytes) -> bytes:
    encoded = base64.b64encode(data).decode("ascii")
    header = f"SATUPD/1 {kind} {update_id} {index} {total} {sha256_bytes(data)} {len(data)} "
    return (header + encoded).encode("ascii")


def send_with_ack(
    sock: socket.socket,
    addr: tuple[str, int],
    packet: bytes,
    kind: str,
    update_id: str,
    index: int,
    retries: int,
    loss: float,
    rate_bps: int,
    metrics: dict[str, int],
) -> str:
    expected = f"ACK {kind} {update_id} {index} "
    base_timeout = sock.gettimeout()

    for attempt in range(1, retries + 1):
        metrics["attempts"] += 1
        metrics[f"attempts_{kind.lower()}"] = metrics.get(f"attempts_{kind.lower()}", 0) + 1
        if random.random() < loss:
            metrics["simulated_losses"] += 1
            print(
                f"[send] simulated outbound loss kind={kind} index={index} "
                f"attempt={attempt} bytes={len(packet)}"
            )
        else:
            sock.sendto(packet, addr)
            metrics["packets_sent"] += 1
            metrics["packet_bytes_sent"] += len(packet)
            print(
                f"[send] kind={kind} index={index} attempt={attempt} "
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
                    print(f"[recv] timeout kind={kind} index={index} attempt={attempt}")
                    break
                sock.settimeout(remaining)

            try:
                ack, _ = sock.recvfrom(4096)
            except socket.timeout:
                metrics["ack_timeouts"] += 1
                print(f"[recv] timeout kind={kind} index={index} attempt={attempt}")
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
                raise ReceiverRejected(kind, index, text)

            metrics["ignored_acks"] = metrics.get("ignored_acks", 0) + 1
            print(f"[recv] ignored unexpected ACK while waiting for {kind} index={index}")

        sock.settimeout(base_timeout)

    raise TimeoutError(f"no ACK after {retries} attempts for {kind} index={index}")


def ack_message(ack: str) -> str:
    marker = " OK "
    if marker not in ack:
        raise ValueError(f"malformed successful ACK: {ack}")
    return ack.split(marker, 1)[1]


def query_received_chunks(
    sock: socket.socket,
    addr: tuple[str, int],
    update_id: str,
    chunks: list[bytes],
    args: argparse.Namespace,
    metrics: dict[str, int],
) -> set[int]:
    """Return verified chunks already stored by the receiver."""
    metrics["status_queries"] += 1
    count_ack = send_with_ack(
        sock,
        addr,
        make_packet("STATUS", update_id, 0, 0, b""),
        "STATUS",
        update_id,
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
            make_packet("STATUS", update_id, start, len(window), hashes),
            "STATUS",
            update_id,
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


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--dest", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=40500)
    parser.add_argument("--payload", required=True)
    parser.add_argument("--update-id", required=True)
    parser.add_argument("--version", default="1.0.0")
    parser.add_argument("--target", default="qemux86-64")
    parser.add_argument("--security-version", type=int, default=1)
    parser.add_argument("--key-id", default="mission-test")
    parser.add_argument("--signature-alg", default="ed25519")
    parser.add_argument("--signing-key", help="Ed25519 private key for manifest signatures")
    parser.add_argument("--sign-tool", default="sat-manifest-sign")
    parser.add_argument(
        "--negative-test",
        choices=NEGATIVE_TESTS,
        default="none",
        help=(
            "Send a deliberately invalid manifest case and treat the expected "
            "MANIFEST_SIG rejection as success"
        ),
    )
    parser.add_argument("--chunk-size", type=int, default=512)
    parser.add_argument("--rate-bps", type=int, default=9600)
    parser.add_argument("--loss", type=float, default=0.0)
    parser.add_argument("--retries", type=int, default=20)
    parser.add_argument("--timeout", type=float, default=2.0)
    parser.add_argument(
        "--finalize-timeout",
        type=float,
        default=15.0,
        help="ACK timeout for FINALIZE, which performs target-side validation and staging",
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
            "stop successfully after this many newly acknowledged chunks without "
            "FINALIZE; intended for deterministic contact-window recovery tests"
        ),
    )
    parser.add_argument("--metrics-json", help="Write transfer metrics as JSON")
    args = parser.parse_args()

    if args.chunk_size <= 0:
        parser.error("--chunk-size must be positive")
    if not 0.0 <= args.loss < 1.0:
        parser.error("--loss must be in [0.0, 1.0)")
    if args.rate_bps < 0:
        parser.error("--rate-bps must be >= 0")
    if args.timeout <= 0 or args.finalize_timeout <= 0:
        parser.error("--timeout and --finalize-timeout must be positive")
    if args.stop_after_chunks is not None and args.stop_after_chunks <= 0:
        parser.error("--stop-after-chunks must be positive")
    if args.signature_alg != "ed25519":
        parser.error("--signature-alg currently supports only ed25519")
    if args.negative_test != "none" and args.signing_key is None:
        parser.error("--negative-test requires --signing-key")
    return args


def main() -> int:
    args = parse_args()
    random.seed(args.seed)

    with open(args.payload, "rb") as f:
        payload = f.read()

    chunks = [payload[i : i + args.chunk_size] for i in range(0, len(payload), args.chunk_size)]
    if not chunks:
        chunks = [b""]
    manifest = make_manifest(args, payload, len(chunks))
    manifest = apply_negative_manifest_before_sign(args, manifest)
    manifest_sig = sign_manifest(args, manifest)
    manifest = apply_negative_manifest_after_sign(args, manifest)

    print(f"[info] payload={args.payload}")
    print(f"[info] update_id={args.update_id} version={args.version} target={args.target}")
    print(f"[info] payload_size_bytes={len(payload)} payload_sha256={sha256_bytes(payload)}")
    print(f"[info] key_id={args.key_id} signature_alg={args.signature_alg} signed={manifest_sig is not None}")
    print(f"[info] negative_test={args.negative_test}")
    print(f"[info] chunks={len(chunks)} chunk_size_limit={args.chunk_size}")
    print(f"[info] dest={args.dest}:{args.port} rate_bps={args.rate_bps} simulated_loss={args.loss}")
    print(f"[info] ack_timeout_sec={args.timeout} finalize_timeout_sec={args.finalize_timeout}")

    metrics = {
        "protocol": "SATUPD/1",
        "update_id": args.update_id,
        "version": args.version,
        "target": args.target,
        "payload_bytes": len(payload),
        "manifest_bytes": len(manifest),
        "manifest_signature_bytes": len(manifest_sig or b""),
        "chunks": len(chunks),
        "chunk_size": args.chunk_size,
        "rate_bps": args.rate_bps,
        "simulated_loss": args.loss,
        "ack_timeout_sec": args.timeout,
        "finalize_timeout_sec": args.finalize_timeout,
        "negative_test": args.negative_test,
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
            make_packet("MANIFEST", args.update_id, 0, len(chunks), manifest),
            "MANIFEST",
            args.update_id,
            0,
            args.retries,
            args.loss,
            args.rate_bps,
            metrics,
        )

        if manifest_sig is not None:
            send_with_ack(
                sock,
                addr,
                make_packet("MANIFEST_SIG", args.update_id, 0, len(chunks), manifest_sig),
                "MANIFEST_SIG",
                args.update_id,
                0,
                args.retries,
                args.loss,
                args.rate_bps,
                metrics,
            )

        received_chunks = (
            query_received_chunks(sock, addr, args.update_id, chunks, args, metrics)
            if args.resume and manifest_sig is not None
            else set()
        )
        metrics["resumed_chunks"] = len(received_chunks)
        if received_chunks:
            print(
                f"[resume] verified_chunks={len(received_chunks)}/{len(chunks)} "
                "only missing chunks will be sent"
            )

        for idx, chunk in enumerate(chunks):
            if idx in received_chunks:
                print(f"[resume] skip verified chunk index={idx}")
                continue
            print(f"[chunk] index={idx} size_bytes={len(chunk)} sha256={sha256_bytes(chunk)}")
            metrics["chunks_sent"] += 1
            send_with_ack(
                sock,
                addr,
                make_packet("CHUNK", args.update_id, idx, len(chunks), chunk),
                "CHUNK",
                args.update_id,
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
                    1
                    + metrics["chunks_sent"]
                    + metrics["status_queries"]
                    + (1 if manifest_sig is not None else 0)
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
            make_packet("FINALIZE", args.update_id, 0, len(chunks), b""),
            "FINALIZE",
            args.update_id,
            0,
            args.retries,
            args.loss,
            args.rate_bps,
            metrics,
        )
    except ReceiverRejected as exc:
        if args.negative_test == "none":
            raise
        if exc.kind != "MANIFEST_SIG":
            raise RuntimeError(
                f"negative test rejected at {exc.kind}, expected MANIFEST_SIG: {exc.ack}"
            ) from exc
        metrics["duration_sec"] = round(time.monotonic() - started, 6)
        if args.metrics_json:
            with open(args.metrics_json, "w", encoding="utf-8") as f:
                json.dump(metrics, f, sort_keys=True)
                f.write("\n")
        print(f"[done] negative test rejected as expected: {exc.ack}")
        return 0
    finally:
        sock.close()

    if args.negative_test != "none":
        raise RuntimeError(f"negative test unexpectedly accepted: {args.negative_test}")

    metrics["duration_sec"] = round(time.monotonic() - started, 6)
    expected_packets = (
        2
        + metrics["chunks_sent"]
        + metrics["status_queries"]
        + (1 if manifest_sig is not None else 0)
    )
    metrics["retry_attempts"] = metrics["attempts"] - expected_packets
    if args.metrics_json:
        with open(args.metrics_json, "w", encoding="utf-8") as f:
            json.dump(metrics, f, sort_keys=True)
            f.write("\n")

    print("[done] network update transfer complete")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        raise SystemExit(130)
    except Exception as exc:
        print(f"[error] {exc}", file=sys.stderr)
        raise SystemExit(1)
