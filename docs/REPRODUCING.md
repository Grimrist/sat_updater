# Reproducing the prototype validation

Run commands from the repository root unless a command changes directory.
Generated measurements belong under `work/local-artifacts`, which is ignored
by Git.

## Host-side functional tests

```sh
make test
```

These tests cover manifest signatures, delta construction and admission, A/B
state transitions, OCI staging logic, and full-update recovery across sender
and receiver process restarts.

## Yocto layer revisions

The project used Yocto Project 5.0 (Scarthgap) with these revisions:

| Layer | Revision |
| --- | --- |
| Poky | `1ba3cd7c884dc6c3d78c6bedc15e081f5000c8c9` |
| meta-openembedded | `bec755063a8b5da65df626f5749496aadaa4f4bb` |
| meta-virtualization | `422dcd49756aef2c780146d54ccb39477759267a` |

Prepare and pin the x86-64 build:

```sh
cd work/code/yocto-cubesat-qemu
./setup_yocto_cubesat_qemu.sh
git -C poky checkout 1ba3cd7c884dc6c3d78c6bedc15e081f5000c8c9
git -C meta-openembedded checkout bec755063a8b5da65df626f5749496aadaa4f4bb
git -C meta-virtualization checkout 422dcd49756aef2c780146d54ccb39477759267a
source poky/oe-init-build-env build-cubesat
bitbake cubesat-minimal-image
```

Start it from another terminal:

```sh
work/code/yocto-cubesat-qemu/run_qemu_cubesat.sh
```

## A/B U-Boot validation

```sh
cd work/code/yocto-cubesat-qemu
MACHINE=genericarm64 BUILD_DIR="$PWD/build-cubesat-genericarm64" \
  ./setup_yocto_cubesat_qemu.sh
source poky/oe-init-build-env build-cubesat-genericarm64
bitbake cubesat-minimal-image
cd ../../..
work/code/yocto-cubesat-qemu/run_ab_uboot_slot_b_test.py
```

The test copies the generated WIC image, mirrors rootfs A into rootfs B, arms B
as the candidate, reboots through U-Boot, and requires first-boot promotion.

## Link-profile campaign

With the x86-64 QEMU target running:

```sh
sudo -v
work/code/metrics/run_metrics_link_profiles.sh \
  --iterations 30 \
  --output-root work/local-artifacts/metrics-link-profiles \
  --min-target-free-kb 32768 \
  -- --finalize-timeout 15
```

Profiles are P0 without impairment, P1 at 9600 bit/s with 2% random loss, and
P2 at 9600 bit/s with 8% random loss. P1 and P2 use Linux `tc`.

## Interrupted-session recovery

With QEMU running:

```sh
work/code/sim-tools/run_udp_resume_recovery_test.sh \
  --iterations 10 \
  --randomize-faults \
  --seed 20261213
```

Each iteration performs one full and one differential transfer. It interrupts
the first sender, restarts the receiver, corrupts one persisted chunk, and
requires a new sender to reuse valid chunks, retransmit invalid or missing
chunks, and reconstruct the expected payload.

## Raspberry Pi HIL campaign

The target must run compatible receiver, updater, signature, delta, and
handoff binaries. Replace the interface and address placeholders:

```sh
work/code/metrics/run_metrics_link_profiles.sh \
  --iterations 30 --profiles p1,p2 \
  --strategies full,delta --compressions gzip \
  --output-root work/local-artifacts/pi-zero-hil \
  --host-tc-iface <HOST_INTERFACE> --host-tc-dst-ip <PI_ADDRESS> \
  --min-target-free-kb 32768 \
  -- \
  --dest <PI_ADDRESS> --ssh-host <PI_ADDRESS> \
  --ssh-port 22 --ssh-user <PI_USER> --target raspberrypi0-wifi \
  --finalize-timeout 15
```

The original HIL target was a Raspberry Pi Zero W Rev. 1.1 with 512 MiB RAM.
Hardware-specific addresses, SSH users, and credentials are deliberately not
stored in this repository.
