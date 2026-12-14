# Code Layout

This folder is split by role so the top level stays scannable.

## Target-side components

- `ab-rootfs-update/`: A/B root filesystem installer, first-boot validator, examples, and tests.
- `delta-update/`: target-side differential bundle updater and UDP bundle receiver.
- `manifest-signature/`: Ed25519 manifest signing, verification, and test key generation tools.
- `podman-container-update/`: OCI container staging and activation prototypes.
- `target-prototypes/`: standalone C prototypes that are also packaged into the Yocto image, such as firmware handoff and update watchdog.
- `yocto-cubesat-qemu/`: Yocto/QEMU test image and the `meta-cubesat` layer.

## Host-side tools

- `host-tools/`: ground-side UDP senders for full payloads and differential bundles.
- `sim-tools/`: simulation wrappers and Linux `tc` uplink profile scripts.
- `metrics/`: measurement and plotting tools for comparing update strategies.

## Compatibility links

- `compat/`: short paths kept for build examples or one-off local compiles. Canonical source still lives in the component directory or Yocto recipe where appropriate.
