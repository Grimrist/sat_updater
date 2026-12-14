#!/usr/bin/env bash
#
# Run the CubeSat Yocto image in QEMU using the generated qemuboot.conf.
#
# Usage:
#   ./run_qemu_cubesat.sh
#   MACHINE=qemuarm64 ./run_qemu_cubesat.sh
#   MACHINE=genericarm64 ./run_qemu_cubesat.sh

set -euo pipefail

MACHINE="${MACHINE:-qemux86-64}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
POKY_DIR="$SCRIPT_DIR/poky"

if [[ -z "${BUILD_DIR:-}" ]]; then
  if [[ "$MACHINE" == "genericarm64" ]]; then
    BUILD_DIR="$SCRIPT_DIR/build-cubesat-genericarm64"
  else
    BUILD_DIR="$SCRIPT_DIR/build-cubesat"
  fi
fi

QEMUBOOT="$BUILD_DIR/tmp/deploy/images/$MACHINE/cubesat-minimal-image-$MACHINE.rootfs.qemuboot.conf"

if [[ ! -f "$QEMUBOOT" ]]; then
  echo "Missing QEMU boot config: $QEMUBOOT" >&2
  echo "Build the image first:" >&2
  echo "  cd $SCRIPT_DIR" >&2
  echo "  source poky/oe-init-build-env $BUILD_DIR" >&2
  echo "  bitbake cubesat-minimal-image" >&2
  exit 1
fi

set +u
# shellcheck source=/dev/null
source "$POKY_DIR/oe-init-build-env" "$BUILD_DIR" >/dev/null
set -u

echo "Forwarded services: SSH tcp/127.0.0.1:2222, update receiver udp/127.0.0.1:40500, delta bundle receiver udp/127.0.0.1:40501" >&2
exec runqemu "$QEMUBOOT" nographic slirp
