#!/usr/bin/env python3

from __future__ import annotations

import argparse
import os
import subprocess
import tempfile
from pathlib import Path


def build_bundle(
    builder: Path,
    base: Path,
    target: Path,
    bundle: Path,
    compression: str,
) -> None:
    subprocess.run(
        [
            str(builder),
            "--base",
            str(base),
            "--target-payload",
            str(target),
            "--bundle-dir",
            str(bundle),
            "--update-id",
            "builder-test",
            "--version",
            "1.0.0",
            "--compression",
            compression,
            "--block-size",
            "64",
        ],
        check=True,
        stdout=subprocess.DEVNULL,
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--builder", required=True, type=Path)
    parser.add_argument("--updater", required=True, type=Path)
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="sat-delta-builder-test.") as tmp:
        root = Path(tmp)
        base = root / "base"
        target = root / "target"
        base.write_bytes(bytes(range(256)) * 16)
        target.write_bytes(b"prefix" + base.read_bytes()[73:3000] + b"suffix")
        env = os.environ.copy()
        env["SAT_SIGNATURE_MODE"] = "disabled"

        patches: dict[str, bytes] = {}
        for compression in ("none", "gzip", "xz"):
            case = root / compression
            bundle = case / "bundle"
            work = case / "work"
            case.mkdir()
            build_bundle(args.builder, base, target, bundle, compression)
            subprocess.run(
                [
                    str(args.updater),
                    "apply",
                    str(bundle),
                    "--base",
                    str(base),
                    "--work-dir",
                    str(work),
                    "--sat-updater",
                    "/bin/true",
                    "--keep-work",
                ],
                check=True,
                env=env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            reconstructed = next(work.glob("builder-test.*/payload"))
            if reconstructed.read_bytes() != target.read_bytes():
                raise RuntimeError(f"{compression} reconstruction mismatch")
            suffix = {"none": "", "gzip": ".gz", "xz": ".xz"}[compression]
            patches[compression] = (bundle / f"patch.sdelta{suffix}").read_bytes()

        repeat = root / "gzip-repeat"
        build_bundle(args.builder, base, target, repeat, "gzip")
        if patches["gzip"] != (repeat / "patch.sdelta.gz").read_bytes():
            raise RuntimeError("gzip patch output is not reproducible")

    print("PASS: delta builder round-trips and reproducible gzip output")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
