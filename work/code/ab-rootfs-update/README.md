# A/B Rootfs Update Prototype

This directory contains `sat-rootfs-ab`, a target-side prototype for activating
root filesystem images staged by `sat-updater`.

It is intentionally small: the tool writes a validated rootfs payload into the
inactive slot and records bootloader-style state in a key file. The slot paths
can be regular files for tests or block devices for QEMU/target experiments.

## Slot Model

```text
boot partition
rootfs A
rootfs B
persistent data partition
```

The persistent data partition should hold updater state, telemetry, logs, and
boot metadata. It should not be replaced by A/B rootfs updates.

Example slot config:

```text
SLOT_A=/dev/mmcblk0p2
SLOT_B=/dev/mmcblk0p3
SLOT_A_ROOT=PARTUUID=<slot-a-partuuid>
SLOT_B_ROOT=PARTUUID=<slot-b-partuuid>
INITIAL_ACTIVE_SLOT=A
```

The default config path is:

```text
/etc/sat-rootfs-ab/slots.conf
```

## Staged Payload Contract

`sat-rootfs-ab` consumes the normal `sat-updater` staged layout:

```text
/var/lib/sat-updater/staged/current/payload
/var/lib/sat-updater/staged/current/manifest
```

The manifest is the existing `sat-updater` format with one optional field:

```text
UPDATE_ID=rootfs-001
VERSION=1.0.0
PAYLOAD=rootfs.img
SHA256=<rootfs image sha256>
SIZE=<rootfs image bytes>
TARGET=qemux86-64
SECURITY_VERSION=1
INSTALL_KIND=rootfs
```

If `INSTALL_KIND` is present and is not `rootfs`, the install is rejected.

## Commands

Inspect a staged rootfs payload:

```sh
sat-rootfs-ab inspect
```

Install the staged payload into the inactive slot and arm it for the next boot:

```sh
sat-rootfs-ab install \
  --slots-file /etc/sat-rootfs-ab/slots.conf \
  --max-attempts 3
```

Use the U-Boot environment backend on targets with `fw_printenv/fw_setenv`:

```sh
sat-rootfs-ab install \
  --slots-file /etc/sat-rootfs-ab/slots.conf \
  --boot-backend uboot-env \
  --fw-env-config /etc/fw_env.config \
  --max-attempts 3
```

After the candidate rootfs boots and first-boot validation passes:

```sh
sat-rootfs-ab mark-good
```

The Yocto package also installs and enables:

```text
sat-rootfs-ab-firstboot.service
```

That service reads `sat_boot_slot=<A|B>` from the kernel command line, checks it
against the pending slot, optionally runs `HEALTH_CMD`, and calls
`sat-rootfs-ab mark-good`. It is safe when no rootfs-local boot-state file
exists; in `uboot-env` mode firstboot discovers pending state through
`sat-rootfs-ab status`.

If first boot fails or ground/OBC policy chooses to revert:

```sh
sat-rootfs-ab rollback
```

Show the boot-state key file:

```sh
sat-rootfs-ab status
```

## Boot State

The default boot-state path is:

```text
/var/lib/sat-rootfs-ab/boot-state
```

Important keys:

```text
STATE=pending|active|rolled_back
ACTIVE_SLOT=A
GOOD_SLOT=A
BOOT_SLOT=B
PENDING_SLOT=B
PREVIOUS_SLOT=A
ATTEMPTS_REMAINING=3
ACTIVE_UPDATE_ID=<current good update>
ACTIVE_SECURITY_VERSION=<current counter>
PENDING_UPDATE_ID=<candidate update>
PENDING_SECURITY_VERSION=<candidate counter>
```

The default `file` backend stores this as an atomic file. The `uboot-env`
backend stores the same state in U-Boot environment variables and treats that
environment as authoritative when selected.

## U-Boot Environment Backend

`--boot-backend uboot-env` writes state to U-Boot environment variables through
`fw_setenv`. Use the same backend options with `status`, `mark-good`, and
`rollback` so firstboot and operator checks read the bootloader-facing state:

```sh
sat-rootfs-ab status --boot-backend uboot-env --fw-env-config /etc/fw_env.config
```

Managed variables:

```text
sat_ab_state
sat_active_slot
sat_good_slot
sat_boot_slot
sat_pending_slot
sat_previous_slot
sat_attempts_remaining
sat_active_update_id
sat_active_version
sat_active_security_version
sat_pending_update_id
sat_pending_version
sat_pending_security_version
sat_slot_a_root
sat_slot_b_root
```

The root variables come from `SLOT_A_ROOT` and `SLOT_B_ROOT` in the slot config.
If omitted, they default to `SLOT_A` and `SLOT_B`.

Useful files installed by the Yocto recipe:

```text
/etc/default/sat-rootfs-ab
/usr/share/sat-rootfs-ab/fw_env.config.example
/usr/share/sat-rootfs-ab/uboot-ab-boot.cmd
```

`fw_env.config.example` must be adapted to the board's real U-Boot environment
location before using the backend on real boot media. Incorrect offsets can
corrupt boot storage.

`uboot-ab-boot.cmd` is a board-integration fragment. It:

1. Checks for a pending slot.
2. Decrements `sat_attempts_remaining` before booting a candidate.
3. Falls back to `sat_good_slot` when attempts are exhausted.
4. Selects the root argument from `sat_slot_a_root` or `sat_slot_b_root`.

The board still needs to load its kernel/FDT/initrd in the usual way and call
the final `booti`, `bootm`, or `bootz` command.

## First-Boot Validation

`sat-rootfs-ab-firstboot.service` is safe to enable by default because it exits
successfully when there is no pending slot. On a candidate boot, the U-Boot
fragment should append one of these to the kernel command line:

```text
sat_boot_slot=A
sat_boot_slot=B
```

Configuration lives at:

```text
/etc/default/sat-rootfs-ab
```

Important knobs:

```text
BOOT_BACKEND=file|uboot-env
FW_ENV_CONFIG=/etc/fw_env.config
HEALTH_CMD=<optional shell health check>
ROLLBACK_ON_FAIL=0|1
```

Keep `ROLLBACK_ON_FAIL=0` until the watchdog/OBC policy is settled. With it set
to `1`, a validation failure immediately calls `sat-rootfs-ab rollback`.

## Test

```sh
cd work/code/ab-rootfs-update
make test
```

The test uses regular files as rootfs slots and exercises:

- install into inactive slot,
- boot-state arming,
- `mark-good`,
- anti-downgrade rejection,
- rollback to the last good slot,
- reset,
- first-boot validation mark-good and rollback behavior,
- U-Boot env writes/status through fake `fw_printenv/fw_setenv` tools,
- firstboot promotion from a defaults file using the U-Boot env backend.

## Current Limits

- This does not repartition disks.
- This does not install U-Boot; it expects a target that already exposes a
  writable U-Boot environment through `fw_printenv/fw_setenv`.
- This does not define mission health gates; add them through `HEALTH_CMD` or a
  richer first-boot validator.
- Block-device writes are supported, but the checked-in tests use regular
  files so they are safe and deterministic.
