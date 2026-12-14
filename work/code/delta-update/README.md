# Delta Update Prototype

This directory contains a differential updater for the CubeSat/QEMU update
testbed.

The target-side command is `sat-delta-updater`. It applies a compact delta
bundle against a known base payload, validates the reconstructed payload, and
delegates final staging to `sat-updater receive`.

The host/dev command is `tools/sat-delta-build.py`. It creates a bundle from:

- a base payload already present on the target,
- a target payload that should be reconstructed,
- an update id/version,
- a selectable compression algorithm.

## Bundle Layout

```text
bundle/
  manifest
  manifest.sig
  payload.manifest
  payload.manifest.sig
  patch.sdelta.gz
```

`manifest` is for `sat-delta-updater`; `payload.manifest` is the normal
`sat-updater` manifest for the reconstructed payload. Both manifests are signed
with detached Ed25519 signatures.

Important fields:

```text
DELTA_FORMAT=SATDELTA1
PATCH=patch.sdelta.gz
COMPRESSION=gzip
PATCH_SIZE=<compressed patch bytes>
PATCH_SHA256=<compressed patch hash>
PATCH_DECODED_SIZE=<decompressed patch bytes>
PATCH_DECODED_SHA256=<decompressed patch hash>
BASE_SHA256=<base hash>
BASE_SIZE=<base bytes>
RESULT_SHA256=<reconstructed hash>
RESULT_SIZE=<reconstructed bytes>
PAYLOAD_MANIFEST=payload.manifest
PAYLOAD_MANIFEST_SIZE=<payload manifest bytes>
PAYLOAD_MANIFEST_SHA256=<payload manifest hash>
KEY_ID=mission-test
SIGNATURE_ALG=ed25519
```

## Patch Format

The decompressed patch stream is deliberately small:

```text
SATDELTA1
COPY <base-offset> <length>
DATA <length>
<raw bytes>
END
```

`COPY` copies bytes from the base payload. `DATA` embeds new bytes. This is not
as space-efficient as bsdiff/xdelta, but it makes the first differential updater
easy to validate and leaves room to replace the generator or patch format later.
The signed manifest binds both compressed and decompressed patch representations,
the payload manifest, the base, and the expected result. The target enforces the
signed base and result sizes while executing every operation.

## Compression Adapters

Compression is selected by manifest value, not hard-coded into the patch
application logic:

- `COMPRESSION=none`
- `COMPRESSION=gzip`
- `COMPRESSION=xz`

Adding `zstd` later should only require:

1. adding it to the compression adapter in `src/sat_delta_updater.c`,
2. adding it to `tools/sat-delta-build.py`,
3. adding the Yocto runtime dependency,
4. extending tests with a zstd bundle.

## Local Build And Test

```bash
gcc -std=c11 -Wall -Wextra -Werror -O2 \
  -o /tmp/sat-delta-updater \
  work/code/delta-update/src/sat_delta_updater.c

UPDATER_BIN=/tmp/sat-delta-updater \
SAT_UPDATER_BIN=work/code/yocto-cubesat-qemu/meta-cubesat/recipes-support/sat-updater/files/sat-updater \
  work/code/delta-update/tests/sat-delta-update-smoke-test
```

Build a bundle:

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

Apply it:

```bash
sat-delta-updater apply /tmp/delta-bundle --base /path/to/current.payload
```

## UDP Bundle Receive

The QEMU image also includes `sat-delta-bundle-receiver`, which listens for a
bundle transfer and calls `sat-delta-updater apply` after all bundle files are
reconstructed.

The UDP sender transmits the delta manifest and detached signature first. The
receiver verifies them and records the authorized patch and payload-manifest
names, sizes, and hashes before it accepts the bundle index or any file chunks.

Inside the VM:

```bash
systemctl start sat-delta-bundle-receiver.service
```

On the host:

```bash
work/code/host-tools/host_sat_delta_bundle_send.py \
  --bundle-dir /tmp/delta-bundle \
  --dest 127.0.0.1 \
  --port 40501 \
  --chunk-size 512 \
  --rate-bps 9600
```

The senders use a short `--timeout` for ordinary packet acknowledgements and a
separate `--finalize-timeout` (15 seconds by default) while the target verifies,
reconstructs, and stages the update. This avoids retransmitting `FINALIZE`
merely because target-side work takes longer than a packet acknowledgement.

Resume is enabled by default. After signed admission and index validation, the
sender queries a compact `STATUS` bitmap for each bundle file. The receiver
re-hashes chunks kept under `/var/spool/sat-delta-updater/network`, so a sender
started in a later contact window skips matching chunks and retransmits missing
or corrupted ones. Use `--no-resume` only when measuring the legacy transfer
sequence without progress queries.

The service defaults to base payload
`/var/lib/sat-updater/staged/current/payload`, so stage the current/base payload
with `sat-updater` before sending a delta bundle.

The host-side wrapper can run the full sequence:

```bash
work/code/sim-tools/run_delta_udp_update_test.sh
```

The wrapper uses executable payload scripts for the base and target versions.
After staging the delta result, it invokes `firmware-handoff` with pending and
ready marker paths. The running base payload periodically polls the pending
marker at safe points and writes `ready_for_handoff`; only then does the
activator start the candidate, wait for its `READY` handshake, switch the
versioned `current` symlink, and terminate the old process through the PID
file.

To impair the host-to-guest update stream under QEMU slirp, apply the
port-filtered host profile and disable the sender's own rate limiter:

```sh
cleanup_tc() {
  sudo work/code/sim-tools/host_uplink_tc.sh stop --iface lo
}
trap cleanup_tc EXIT
sudo work/code/sim-tools/host_uplink_tc.sh start \
  --iface lo --dst-ip 127.0.0.1 --ports 40500,40501 \
  --rate 9600bit --loss 2% --seed 424242
work/code/sim-tools/run_delta_udp_update_test.sh --rate-bps 0
```

The filter matches destination `127.0.0.1` and UDP ports `40500` and `40501`,
so it leaves SSH, unrelated loopback traffic, and acknowledgements to ephemeral host ports
unshaped. `--use-vm-tc` is retained for deliberately shaping VM egress; it does
not model impairment of the update stream entering the guest.
