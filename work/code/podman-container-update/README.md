# Podman Container Update Prototype

This directory adds a second update path for CubeSat payload applications that
are shipped as OCI container archives and activated with Podman.

It is separate from the existing `sat-updater` prototype:

- `sat-container-updater` validates and stages a local container update bundle.
- `sat-container-activator` imports the staged image with Podman, starts a
  candidate container, checks readiness, and commits or rolls back.

The intent is to keep byte reception separate from deployment policy. The
existing UDP/chunk receiver can eventually hand an assembled bundle to this
updater.

## Bundle Layout

```text
bundle/
  manifest
  manifest.sig
  payload-app.oci.tar
```

The manifest format is:

```text
UPDATE_ID=payload-app-001
VERSION=1.0.0
IMAGE_NAME=localhost/payload-app
IMAGE_TAG=1.0.0
IMAGE_TAR=payload-app.oci.tar
IMAGE_SHA256=<sha256 of payload-app.oci.tar>
IMAGE_SIZE=<bytes>
IMAGE_DIGEST=sha256:<optional runtime digest>
TARGET=qemux86-64
SECURITY_VERSION=1
KEY_ID=mission-test
SIGNATURE_ALG=ed25519
NETWORK_MODE=none
HEALTH_CMD=/usr/local/bin/healthcheck
HEALTH_TIMEOUT_SEC=60
```

`manifest.sig` is an Ed25519 detached signature over the canonical manifest.
`sat-container-updater` verifies it before staging, and
`sat-container-activator` verifies the staged manifest again before activation.

`SECURITY_VERSION` is enforced by the activator. A staged update with a lower
value than the current active version is rejected unless `--allow-downgrade` is
passed.

`NETWORK_MODE` is passed to `podman run --network`. It defaults to `none` when
omitted, which keeps the test image independent of CNI bridge/NAT kernel support.

## Build

```sh
cd work/code/podman-container-update
make
```

## Stage

```sh
build/sat-container-updater inspect /path/to/bundle

build/sat-container-updater stage /path/to/bundle \
  --staged-dir /var/lib/sat-container-updater/staged \
  --state-dir /var/lib/sat-container-updater
```

The current staged bundle is linked at:

```text
/var/lib/sat-container-updater/staged/current
```

## Activate

```sh
build/sat-container-activator activate current \
  --staged-dir /var/lib/sat-container-updater/staged \
  --state-dir /var/lib/sat-container-activator \
  --active-name sat-payload-active
```

Activation does:

1. Re-read and validate the staged manifest and image archive.
2. Refuse security-version downgrades by default.
3. Run `podman load -i <image archive>`.
4. Start `sat-candidate-<UPDATE_ID>` with `podman run -d --network <NETWORK_MODE>`.
5. Run `podman exec <candidate> sh -c "$HEALTH_CMD"` until success or timeout.
6. Remove the old active container.
7. Rename the candidate to the stable active container name.
8. Record active and previous versions for telemetry and rollback.

Rollback starts the previously active image and moves it back to the stable
container name:

```sh
build/sat-container-activator rollback \
  --state-dir /var/lib/sat-container-activator
```

## Test

The test suite does not require Podman. It injects a fake `podman` executable
through `PODMAN_BIN` and checks the activation state machine.

```sh
cd work/code/podman-container-update
make test
```

## Flight-Like Integration Notes

For a mission-like path, add these before relying on it:

- detached manifest signatures, such as Ed25519;
- explicit allowed image names and target identities;
- persistent monotonic security counter storage;
- bounded disk-space checks before image import;
- telemetry records for every state transition;
- systemd unit generation or Quadlet files if Podman remains the runtime;
- A/B root filesystem fallback for host OS and kernel updates.
