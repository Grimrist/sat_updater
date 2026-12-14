#!/usr/bin/env python3
"""Build a simple differential update bundle for sat-delta-updater."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import lzma
import os
import shutil
import subprocess
from pathlib import Path


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def write_data_op(out, data: bytearray) -> None:
    if not data:
        return
    out.write(f"DATA {len(data)}\n".encode("ascii"))
    out.write(data)
    out.write(b"\n")
    data.clear()


def build_patch(base: bytes, target: bytes, patch_path: Path, block_size: int) -> None:
    block_index: dict[bytes, int] = {}
    for offset in range(0, len(base) - block_size + 1, block_size):
        block = base[offset : offset + block_size]
        block_index.setdefault(block, offset)

    with patch_path.open("wb") as out:
        out.write(b"SATDELTA1\n")
        pending = bytearray()
        pos = 0
        while pos < len(target):
            remaining = len(target) - pos
            if remaining >= block_size:
                block = target[pos : pos + block_size]
                base_offset = block_index.get(block)
                if base_offset is not None:
                    write_data_op(out, pending)
                    copy_len = block_size
                    while (
                        pos + copy_len + block_size <= len(target)
                        and base_offset + copy_len + block_size <= len(base)
                        and target[pos + copy_len : pos + copy_len + block_size]
                        == base[base_offset + copy_len : base_offset + copy_len + block_size]
                    ):
                        copy_len += block_size
                    out.write(f"COPY {base_offset} {copy_len}\n".encode("ascii"))
                    pos += copy_len
                    continue
            pending.append(target[pos])
            pos += 1
        write_data_op(out, pending)
        out.write(b"END\n")


def compress_patch(src: Path, dst: Path, compression: str) -> None:
    if compression == "none":
        shutil.copyfile(src, dst)
        return
    if compression == "gzip":
        with src.open("rb") as f_in, dst.open("wb") as raw_out:
            with gzip.GzipFile(
                filename="", mode="wb", compresslevel=9, fileobj=raw_out, mtime=0
            ) as f_out:
                shutil.copyfileobj(f_in, f_out)
        return
    if compression == "xz":
        with src.open("rb") as f_in, lzma.open(dst, "wb", preset=9) as f_out:
            shutil.copyfileobj(f_in, f_out)
        return
    raise ValueError(f"unsupported compression: {compression}")


def patch_name(compression: str) -> str:
    suffix = {
        "none": "",
        "gzip": ".gz",
        "xz": ".xz",
    }[compression]
    return f"patch.sdelta{suffix}"


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--base", required=True, type=Path)
    parser.add_argument("--target-payload", required=True, type=Path)
    parser.add_argument("--bundle-dir", required=True, type=Path)
    parser.add_argument("--update-id", required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--target", default="qemux86-64")
    parser.add_argument("--security-version", type=int, default=1)
    parser.add_argument("--key-id", default="mission-test")
    parser.add_argument("--signature-alg", default="ed25519")
    parser.add_argument("--signing-key", type=Path, help="Ed25519 private key for manifest signatures")
    parser.add_argument("--sign-tool", default="sat-manifest-sign")
    parser.add_argument("--compression", choices=("none", "gzip", "xz"), default="gzip")
    parser.add_argument("--block-size", type=int, default=1024)
    args = parser.parse_args()

    if args.block_size <= 0:
        parser.error("--block-size must be positive")
    if args.signature_alg != "ed25519":
        parser.error("--signature-alg currently supports only ed25519")
    return args


def sign_manifest(sign_tool: str, signing_key: Path, manifest: Path) -> None:
    subprocess.run(
        [
            sign_tool,
            "--private-key",
            str(signing_key),
            str(manifest),
            str(manifest) + ".sig",
        ],
        check=True,
        stdout=subprocess.DEVNULL,
    )


def main() -> int:
    args = parse_args()
    base = args.base.read_bytes()
    target = args.target_payload.read_bytes()

    args.bundle_dir.mkdir(parents=True, exist_ok=True)
    raw_patch = args.bundle_dir / "patch.sdelta.raw"
    final_patch = args.bundle_dir / patch_name(args.compression)

    build_patch(base, target, raw_patch, args.block_size)
    raw_patch_size = os.path.getsize(raw_patch)
    raw_patch_sha256 = sha256_file(raw_patch)
    compress_patch(raw_patch, final_patch, args.compression)
    raw_patch.unlink()

    patch_size = os.path.getsize(final_patch)
    patch_sha256 = sha256_file(final_patch)

    payload_manifest = args.bundle_dir / "payload.manifest"
    payload_manifest.write_text(
        "\n".join(
            [
                f"UPDATE_ID={args.update_id}",
                f"VERSION={args.version}",
                "PAYLOAD=payload",
                f"SHA256={sha256_bytes(target)}",
                f"SIZE={len(target)}",
                f"TARGET={args.target}",
                f"SECURITY_VERSION={args.security_version}",
                "CHUNKS=1",
                f"KEY_ID={args.key_id}",
                f"SIGNATURE_ALG={args.signature_alg}",
                "",
            ]
        ),
        encoding="ascii",
    )

    delta_manifest = args.bundle_dir / "manifest"
    delta_manifest.write_text(
        "\n".join(
            [
                "DELTA_FORMAT=SATDELTA1",
                f"UPDATE_ID={args.update_id}",
                f"VERSION={args.version}",
                f"PATCH={final_patch.name}",
                f"COMPRESSION={args.compression}",
                f"PATCH_SIZE={patch_size}",
                f"PATCH_SHA256={patch_sha256}",
                f"PATCH_DECODED_SIZE={raw_patch_size}",
                f"PATCH_DECODED_SHA256={raw_patch_sha256}",
                f"BASE_SHA256={sha256_bytes(base)}",
                f"BASE_SIZE={len(base)}",
                f"RESULT_SHA256={sha256_bytes(target)}",
                f"RESULT_SIZE={len(target)}",
                "PAYLOAD_MANIFEST=payload.manifest",
                f"PAYLOAD_MANIFEST_SIZE={os.path.getsize(payload_manifest)}",
                f"PAYLOAD_MANIFEST_SHA256={sha256_file(payload_manifest)}",
                f"KEY_ID={args.key_id}",
                f"SIGNATURE_ALG={args.signature_alg}",
                "",
            ]
        ),
        encoding="ascii",
    )

    if args.signing_key is not None:
        sign_manifest(args.sign_tool, args.signing_key, payload_manifest)
        sign_manifest(args.sign_tool, args.signing_key, delta_manifest)
    else:
        Path(str(payload_manifest) + ".sig").unlink(missing_ok=True)
        Path(str(delta_manifest) + ".sig").unlink(missing_ok=True)

    print(f"bundle={args.bundle_dir}")
    print(f"update_id={args.update_id}")
    print(f"compression={args.compression}")
    print(f"base_size={len(base)} base_sha256={sha256_bytes(base)}")
    print(f"target_size={len(target)} target_sha256={sha256_bytes(target)}")
    print(f"patch={final_patch.name} patch_size={patch_size} patch_sha256={patch_sha256}")
    print(f"decoded_patch_size={raw_patch_size} decoded_patch_sha256={raw_patch_sha256}")
    print(f"key_id={args.key_id} signature_alg={args.signature_alg}")
    print(f"signed={args.signing_key is not None}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
