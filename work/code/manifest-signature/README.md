# Manifest Signatures

This module provides small Ed25519 tools for authenticating update manifests.
The update payload still uses the existing `SIZE` and `SHA256` checks; the
signature authenticates the manifest fields that name that payload and the
policy metadata such as `TARGET`, `INSTALL_KIND`, and `SECURITY_VERSION`.

Manifest files must include:

```text
KEY_ID=mission-test
SIGNATURE_ALG=ed25519
```

The detached signature is stored beside the manifest:

```text
manifest
manifest.sig
```

The verifier canonicalizes non-empty, non-comment `KEY=VALUE` lines by sorting
keys and serializing them as `KEY=VALUE\n`. Duplicate keys are rejected.

Local build and test:

```sh
make test
```

Example:

```sh
sat-manifest-keygen mission-test.private.pem mission-test.pub
sat-manifest-sign --private-key mission-test.private.pem manifest manifest.sig
SAT_TRUSTED_KEY_DIR=. sat-manifest-verify manifest manifest.sig
```
