# CubeSat-Like Yocto/QEMU Test Image

This directory contains a minimal Yocto setup for testing CubeSat-style payload-computer software in QEMU. It is not a flight distribution. It is a small, reproducible lab target for update-chain, watchdog, telemetry, and intermittent-uplink tests.

## Design Choice

The setup uses:

- Yocto Project `scarthgap` by default, because it is the current Yocto LTS line and is supported until April 2028.
- `qemux86-64` by default, because it is the fastest QEMU target and works well with KVM.
- Optional `qemuarm64`, which is closer to many embedded payload-computer architectures.
- A custom `meta-cubesat` layer.
- `meta-openembedded` and `meta-virtualization` for Podman/container support.
- A custom `cubesat-qemu` distro using systemd and no desktop/multimedia stack.
- A custom `cubesat-minimal-image` image recipe.

The target intentionally resembles a payload/onboard PC test environment more than a full spacecraft bus. COM, OBC, EPS, and ADCS should be modeled as external interfaces or test harnesses.

## Included Runtime Pieces

The image adds:

- `dropbear` SSH for QEMU access.
- `iproute2` and `iproute2-tc` for traffic-control tests.
- `sat-updater` for receiving, validating, and staging update payloads.
- `sat-delta-updater` for reconstructing payloads from differential bundles
  before handing them to `sat-updater`.
- `sat-rootfs-ab` for installing staged rootfs images into inactive A/B slots
  and writing bootloader-style pending/active/rollback metadata.
- `firmware-handoff` for readiness-gated activation of staged executable
  payloads.
- `podman` plus `sat-container-updater` and `sat-container-activator` for
  OCI-container update activation experiments.
- `satellite-uplink-tc` for pass/outage uplink emulation.
- `sat-update-watchdog` as a Linux watchdog health-gate template.
- `kmod`, `procps`, `strace`, `e2fsprogs`, and basic utilities useful in embedded tests.

## Setup

From the repository root:

```bash
cd work/code/yocto-cubesat-qemu
./setup_yocto_cubesat_qemu.sh
```

On this Arch-style host, BitBake reported these missing build prerequisites when starting the server:

```bash
sudo pacman -S --needed chrpath diffstat rpcsvc-proto
```

`rpcsvc-proto` provides `rpcgen`. Install these before running the full `bitbake` build.

Then build:

```bash
source poky/oe-init-build-env build-cubesat
bitbake cubesat-minimal-image
```

Run in QEMU:

```bash
runqemu tmp/deploy/images/qemux86-64/cubesat-minimal-image-qemux86-64.rootfs.qemuboot.conf nographic slirp
```

For ARM64 instead:

```bash
cd work/code/yocto-cubesat-qemu
MACHINE=qemuarm64 ./setup_yocto_cubesat_qemu.sh
source poky/oe-init-build-env build-cubesat
bitbake cubesat-minimal-image
runqemu tmp/deploy/images/qemuarm64/cubesat-minimal-image-qemuarm64.rootfs.qemuboot.conf nographic slirp
```

If `runqemu` reports `IMAGE_LINK_NAME wasn't set`, pass the generated `.qemuboot.conf` path explicitly as shown above. The short form `runqemu qemux86-64 cubesat-minimal-image ...` relies on BitBake environment inference and can fail on some host setups.

## Testing Guest-Egress Impairment

Inside the QEMU guest, the following profile impairs traffic leaving the guest.
Under slirp this is useful for acknowledgement/reverse-link tests; it does not
limit the update datagrams entering through host forwarding:

```bash
ip -o link show
satellite-uplink-tc auto pass
```

Cycle between pass and outage:

```bash
RATE=9.6kbit PASS_SEC=600 OUTAGE_SEC=5100 satellite-uplink-tc auto cycle
```

Remove traffic-control rules:

```bash
satellite-uplink-tc auto stop
```

## Testing the Watchdog Gate

The service is installed but disabled by default. In QEMU, enable it only when you have a watchdog device configured:

```bash
systemctl enable --now sat-update-watchdog.service
```

The template expects marker files in `/run/sat-update`:

```bash
mkdir -p /run/sat-update
touch /run/sat-update/updater_ready
touch /run/sat-update/obc_heartbeat
touch /run/sat-update/telemetry_heartbeat
```

The daemon feeds `/dev/watchdog` only when these health gates are present/recent. Replace marker files with real OBC/COM and updater checks when the ICD exists.

## Testing the Updater State Machine

The VM includes `sat-updater`, which validates a payload against a manifest and stages accepted updates at:

```text
/var/lib/sat-updater/staged/current
```

Direct receive requires a detached manifest signature at `/tmp/manifest.sig`.
For test keys, the image includes `sat-manifest-keygen`, `sat-manifest-sign`,
and `sat-manifest-verify`; real mission private keys must stay on the ground
side.

Direct receive:

```bash
sat-updater receive /tmp/payload.tar /tmp/manifest
sat-updater validate current
sat-updater status
```

Chunked receive:

```bash
sat-updater receive-chunk demo-001 0 2 <chunk0-sha256> /tmp/chunk0
sat-updater receive-chunk demo-001 1 2 <chunk1-sha256> /tmp/chunk1
sat-updater finalize /tmp/manifest
```

The UDP sender and receivers support cross-session resume. After the signed
manifest (and the delta index, when applicable) is admitted, the sender issues
`STATUS` requests. The receiver re-hashes persistent chunks and returns compact
bitmaps; a sender restarted during a later contact window transmits only chunks
that are missing or no longer match their expected hashes. Resume is enabled by
default and can be disabled for protocol-comparison runs with `--no-resume`.
Repeated finalization is idempotent when the same complete payload is already
staged.

The local restart/resume integration test is:

```bash
make -C work/code/host-tools test
```

With QEMU running, the deterministic end-to-end recovery test for both full and
delta transfers is:

```bash
work/code/sim-tools/run_udp_resume_recovery_test.sh
```

For each strategy it ends the first sender session after four acknowledged
chunks, stops the receiver, corrupts one persisted chunk, restarts the receiver,
and launches a new sender. The test passes only when the new session reuses the
three valid chunks, retransmits the corrupt and missing chunks, finalizes, and
matches the expected payload SHA-256. Timestamped JSON metrics and logs are
written under `work/local-artifacts/`.

For a repeated architectural-validation campaign rather than a single smoke
test, use:

```bash
work/code/sim-tools/run_udp_resume_recovery_test.sh --iterations 10
```

This produces ten full and ten delta recovery trials and writes an aggregate
`campaign_summary.json` alongside the per-run evidence.

For a broader but still reproducible fault matrix, randomize the interruption
point independently for the full and delta transfers and choose a random
persisted chunk to corrupt:

```bash
work/code/sim-tools/run_udp_resume_recovery_test.sh \
  --iterations 10 \
  --randomize-faults \
  --seed 20261213
```

Each interruption is selected between 10% and 90% of the data chunks. The base
seed and the per-run seeds are stored in the summaries, so any failing case can
be repeated exactly.

See `../../mds/updater_state_machine.md` for the manifest format and state layout.

## Testing Differential Updates

The VM includes `sat-delta-updater`, which applies a delta bundle against a
known base payload, validates the reconstructed payload, and then calls
`sat-updater receive`.

Bundle layout:

```text
bundle/
  manifest
  manifest.sig
  payload.manifest
  payload.manifest.sig
  patch.sdelta.gz
```

Supported compression algorithms are selected by the delta manifest:

```text
COMPRESSION=none
COMPRESSION=gzip
COMPRESSION=xz
```

On a development host, build a bundle with:

```bash
work/code/delta-update/tools/sat-delta-build.py \
  --base /path/to/current.payload \
  --target-payload /path/to/new.payload \
  --bundle-dir /tmp/delta-bundle \
  --update-id delta-demo-001 \
  --version 1.0.0 \
  --key-id mission-test \
  --signing-key /path/to/mission-test.private.pem \
  --compression gzip
```

Inside the VM, apply it with:

```bash
sat-delta-updater inspect /tmp/delta-bundle --base /path/to/current.payload
sat-delta-updater apply /tmp/delta-bundle --base /path/to/current.payload
sat-updater validate current
```

Network receive over QEMU user-mode UDP uses a separate bundle receiver on host
port `40501`, forwarded to guest UDP `40501`. Start the receiver inside the VM:

```bash
systemctl start sat-delta-bundle-receiver.service
```

Then send the bundle from the host:

```bash
work/code/host-tools/host_sat_delta_bundle_send.py \
  --bundle-dir /tmp/delta-bundle \
  --dest 127.0.0.1 \
  --port 40501 \
  --chunk-size 512 \
  --rate-bps 9600
```

The receiver reconstructs the bundle under
`/var/spool/sat-delta-updater/network`, applies it against
`/var/lib/sat-updater/staged/current/payload`, and stages the reconstructed
payload through `sat-updater`.

For a complete host-driven test, boot QEMU and run:

```bash
work/code/sim-tools/run_delta_udp_update_test.sh
```

The script creates base and target executable payload programs, stages the base
over UDP `40500`, activates it with `firmware-handoff`, builds a delta bundle,
sends it over UDP `40501`, validates the final staged payload, then calls
`firmware-handoff` with pending/ready marker paths. The running payload polls
the pending marker at safe points and writes `ready_for_handoff` before the
candidate is started. Use `--no-activate` to test staging without running the
activation handshake.

For QEMU user networking, shape the forward update path on the host. The
following rules affect only UDP destination ports `40500` and `40501` on
loopback; SSH and unrelated local traffic stay in the unshaped class:

```bash
cleanup_tc() {
  sudo work/code/sim-tools/host_uplink_tc.sh stop --iface lo
}
trap cleanup_tc EXIT
sudo work/code/sim-tools/host_uplink_tc.sh start \
  --iface lo --dst-ip 127.0.0.1 --ports 40500,40501 \
  --rate 9600bit --loss 2% --seed 424242
work/code/sim-tools/run_delta_udp_update_test.sh --rate-bps 0
```

For repeated measurements, use `../metrics/run_metrics_link_profiles.sh`; it
installs, records, and removes the host profile automatically. The older
`--use-vm-tc` option remains available specifically for experiments that need
to impair VM egress, such as receiver acknowledgements. It does not shape the
host-to-guest update stream forwarded by QEMU slirp.

The image also includes a deterministic target-side smoke test:

```bash
sat-delta-update-smoke-test
```

The next activation step is described in `../../mds/firmware_patching_strategy.md`, with a C prototype in `../target-prototypes/firmware_handoff_prototype.c`.

## Testing A/B Rootfs Updates

The image includes `sat-rootfs-ab`, which consumes a staged rootfs payload from:

```text
/var/lib/sat-updater/staged/current
```

The tool validates the staged payload, writes it into the inactive slot from a
slot config, and records bootloader-style state under:

```text
/var/lib/sat-rootfs-ab/boot-state
```

Example slot config:

```text
SLOT_A=/dev/mmcblk0p2
SLOT_B=/dev/mmcblk0p3
SLOT_A_ROOT=PARTUUID=<slot-a-partuuid>
SLOT_B_ROOT=PARTUUID=<slot-b-partuuid>
INITIAL_ACTIVE_SLOT=A
```

Install and arm a staged rootfs candidate:

```bash
sat-rootfs-ab install \
  --slots-file /etc/sat-rootfs-ab/slots.conf \
  --max-attempts 3
```

On a target with writable U-Boot environment support, mirror the pending slot
state to U-Boot env:

```bash
sat-rootfs-ab install \
  --slots-file /etc/sat-rootfs-ab/slots.conf \
  --boot-backend uboot-env \
  --fw-env-config /etc/fw_env.config \
  --max-attempts 3
```

After the candidate boots and first-boot checks pass:

```bash
sat-rootfs-ab mark-good
```

The image also enables `sat-rootfs-ab-firstboot.service`. It no-ops when there
is no pending slot. On a candidate boot it reads `sat_boot_slot=<A|B>` from the
kernel command line, checks it against the pending slot, optionally runs
`HEALTH_CMD` from `/etc/default/sat-rootfs-ab`, and marks the candidate good.
The service must be able to run without a rootfs-local boot-state file because
the genericarm64 U-Boot path keeps pending state in `/boot/uboot.env`.

If validation fails:

```bash
sat-rootfs-ab rollback
```

The deterministic smoke test uses regular files as slot stand-ins, so it is safe
to run inside QEMU:

```bash
sat-rootfs-ab-smoke-test
```

The default implementation uses an atomic key file as the boot-state backend.
The `uboot-env` backend writes managed variables through `fw_setenv`. The image
also installs examples at:

```text
/etc/default/sat-rootfs-ab
/usr/share/sat-rootfs-ab/fw_env.config.example
/usr/share/sat-rootfs-ab/uboot-ab-boot.cmd
```

The default `qemux86-64` image is still the fastest smoke-test target and does
not boot through U-Boot. For real U-Boot/QEMU A/B rootfs integration, build the
`genericarm64` image in a separate build directory:

```bash
cd work/code/yocto-cubesat-qemu
MACHINE=genericarm64 BUILD_DIR="$PWD/build-cubesat-genericarm64" ./setup_yocto_cubesat_qemu.sh
source poky/oe-init-build-env build-cubesat-genericarm64
bitbake cubesat-minimal-image
MACHINE=genericarm64 ./run_qemu_cubesat.sh
```

That image uses `meta-cubesat/wic/cubesat-genericarm64-ab.wks.in` with:

```text
/boot    EFI boot partition
swap     swap
/dev/vda3 rootfs A
/dev/vda4 rootfs B
```

It also installs a U-Boot script and writable FAT-backed U-Boot environment:

```text
/boot/boot.scr.uimg
/boot/uboot.env
/etc/fw_env.config
/etc/sat-rootfs-ab/slots.conf
/usr/share/sat-uboot-ab/yocto-genericarm64-ab-boot.cmd
```

The genericarm64 defaults set `BOOT_BACKEND=uboot-env`, point
`fw_printenv/fw_setenv` at `/boot/uboot.env`, and map slot A/B to
`/dev/vda3` and `/dev/vda4`. The boot script imports that environment file
after U-Boot discovers the virtio boot partition, and writes attempt/rollback
state back to the same file. After installing a candidate, reboot the VM and
check that the kernel command line includes `sat_boot_slot=<A|B>` before
claiming end-to-end slot switching.

The slot-B cycle has been verified on a disposable copy of the genericarm64 WIC:
slot A was mirrored into `/dev/vda4`, `/boot/uboot.env` was armed with
`sat_pending_slot=B`, U-Boot selected `root=/dev/vda4`, Linux booted with
`sat_boot_slot=B`, and `sat-rootfs-ab-firstboot.service` promoted the env to
`STATE=active`, `ACTIVE_SLOT=B`, and `GOOD_SLOT=B`. Use the backend-aware status
form when checking this path:

```bash
sat-rootfs-ab status --boot-backend uboot-env --fw-env-config /etc/fw_env.config
```

The automated regression driver runs that same disposable-WIC cycle end to end:

```bash
cd work/code/yocto-cubesat-qemu
./run_ab_uboot_slot_b_test.py
```

It copies the deploy WIC into `build-cubesat-genericarm64/tmp/slot-b-cycle/`,
mirrors rootfs A into rootfs B, boots with the deployed `u-boot.bin`, arms slot
B through `fw_setenv`, reboots, and asserts that slot B is promoted to active
and good. The raw serial transcript is saved next to the disposable WIC as
`slot-b-cycle.log`. Useful overrides:

```bash
BUILD_DIR=/path/to/build-cubesat-genericarm64 ./run_ab_uboot_slot_b_test.py
VERBOSE=1 ./run_ab_uboot_slot_b_test.py
./run_ab_uboot_slot_b_test.py --no-prepare --test-wic /path/to/slot-b-cycle.wic
```

## Testing Container Updates

The image includes Podman and a C prototype for containerized payload updates:

```bash
sat-container-updater inspect <bundle-dir>
sat-container-updater stage <bundle-dir>
sat-container-activator activate current
sat-container-activator status
sat-container-activator rollback
```

The prototype expects a bundle with a `manifest` and an OCI image archive. See:

```text
/usr/share/sat-container-update/manifest.example
```

The activator passes the manifest `NETWORK_MODE` to Podman and defaults to
`none`. That avoids requiring bridge/NAT kernel support in the minimal QEMU
image for isolated payload containers.

The VM also includes a deterministic smoke test that injects a fake Podman
binary and exercises staging, activation, anti-rollback rejection, failed
candidate handling, and rollback:

```bash
sat-container-update-smoke-test
```

This test validates the updater/activator state machine inside the QEMU image.
For runtime integration, copy a real OCI archive bundle into the VM and run the
same `inspect`, `stage`, and `activate` sequence. Locally generated bundles can
live under the ignored `../local-artifacts/` scratch directory.

## One-Shot Smoke Test

After booting the VM, run:

```bash
sat-suite-smoke-test
```

It tests the updater state machine, direct and chunked update staging,
differential update staging, A/B rootfs metadata, watchdog-visible marker files,
`tc` uplink configuration, and a simple process handoff readiness flow. It
avoids opening `/dev/watchdog` so the smoke test cannot intentionally reset the
VM.

The smoke test prints verbose updater diagnostics: payload size, per-chunk size, receive timestamps, manifest summary, expected/actual SHA-256 values, and final staged paths.

## Why This Is CubeSat-Like

This setup deliberately includes only the pieces needed for a payload-computer update chain:

- Linux userspace with service supervision.
- Minimal network tooling.
- Watchdog integration.
- Intermittent low-rate uplink emulation.
- QEMU boot path for repeatable testing.

It does not try to model radiation, real spacecraft timing, RF physics, CCSDS
framing, hardware bootloader rollback, or OBC power cycling directly. Those
should be added as separate layers or harnesses once the interfaces are defined.

GPIO tooling is intentionally not included in the base image because the plain Poky layer set does not provide `libgpiod-tools`. If you later add `meta-openembedded/meta-oe`, you can reintroduce GPIO utilities as an optional payload-hardware debug package.

## Sources

- Yocto Project 5.0 "Scarthgap" documentation identifies Scarthgap as an LTS release supported until April 2028 and shows QEMU usage with `runqemu qemux86-64`. <https://docs.yoctoproject.org/scarthgap/singleindex.html>
- Yocto Project documentation describes QEMU as a way to run complete Yocto-built images without target hardware. <https://docs.yoctoproject.org/2.2.3/dev-manual/dev-manual.html>
- Yocto Project reference documentation lists `systemd`, `usrmerge`, and image features such as SSH/root-login convenience flags. <https://docs.yoctoproject.org/dev/ref-manual/features.html>
- Yocto Project layer documentation describes creating and adding custom layers with `bitbake-layers`. <https://docs.yoctoproject.org/kirkstone/dev-manual/layers.html>
- NASA cFE/cFS material describes cFE/cFS as portable embedded flight software that runs on Linux, RTEMS, and VxWorks. <https://software.nasa.gov/software/GSC-18128-1>
- NASA's cFS repository describes a `qemu_yocto_linux` configuration for a Yocto/Space Grade Linux target executable in QEMU. <https://github.com/nasa/cFS>
- NASA TechPort describes Space Grade Linux as an embedded Linux distribution using the Yocto Project for flight-software-oriented Linux support. <https://techport.nasa.gov/projects/157204>
