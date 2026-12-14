# CubeSat Payload Update Prototype

Prototype for remote software and firmware updates on Linux-based CubeSat
payload computers. The repository contains the implementation used for the
QEMU and Raspberry Pi Zero W experiments.

The prototype separates transfer, admission, staging, activation, health
checking, and rollback. It is intended for architectural evaluation and is not
flight-qualified software.

## Implemented paths

- Ed25519-signed update manifests.
- Fragmented UDP transfer with acknowledgements, bounded retries, persistent
  progress, and `STATUS`-based session recovery.
- Full-payload and block-based differential updates.
- Process handoff with candidate health checking.
- A/B root filesystem installation with U-Boot-visible boot state.
- OCI image staging and activation with Podman.
- Yocto/QEMU integration through the custom `meta-cubesat` layer.
- Link-profile, metrics, HIL, and interrupted-session test harnesses.

## Repository layout

The `work/code` layout is retained because the scripts and documentation use
these paths.

- `work/code/manifest-signature`: manifest key generation, signing, and verification.
- `work/code/delta-update`: delta builder, updater, UDP receiver, and tests.
- `work/code/host-tools`: ground-side full and differential UDP senders.
- `work/code/ab-rootfs-update`: A/B installer and first-boot validation.
- `work/code/podman-container-update`: OCI staging and activation prototypes.
- `work/code/target-prototypes`: process handoff and watchdog prototypes.
- `work/code/sim-tools`: QEMU integration, recovery, and Linux `tc` helpers.
- `work/code/metrics`: campaign execution and plotting tools.
- `work/code/yocto-cubesat-qemu`: QEMU helpers and the custom Yocto layer.

## Host-side tests

On a Linux host with GCC, GNU Make, Python 3, Bash, and OpenSSL development
headers installed:

```sh
make test
```

The component tests can also be run independently:

```sh
make -C work/code/manifest-signature test
make -C work/code/delta-update test
make -C work/code/ab-rootfs-update test
make -C work/code/podman-container-update test
make -C work/code/host-tools test
```

## QEMU/Yocto image

The setup script fetches the external Yocto layers and generates the build
configuration. For the x86-64 test image:

```sh
cd work/code/yocto-cubesat-qemu
./setup_yocto_cubesat_qemu.sh
source poky/oe-init-build-env build-cubesat
bitbake cubesat-minimal-image
```

Exact layer revisions, campaign commands, A/B testing, and HIL parameters are
documented in [docs/REPRODUCING.md](docs/REPRODUCING.md).

## Status

This is an experimental project archive. It is not mission-ready and must not
be treated as flight software.
