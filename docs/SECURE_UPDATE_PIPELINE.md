# Secure Update Pipeline

This document describes the five-layer defense-in-depth model implemented in vicius and how to configure each layer.

---

## Architecture overview

```text
Fetch updates.json over TLS
         │
         ▼
 [Layer 3] Ed25519 manifest signature valid? (NV_MANIFEST_PUBLIC_KEY compiled in)
         │ no  → abort
         │ yes
         ▼
 Parse and trust manifest
         │
         ▼
 [Layer 5] HTTPS enforced on all downloadUrl / latestUrl
         │ non-HTTPS → abort
         │
         ▼
 Download setup over HTTPS
         │
         ▼
 [Layer 1] Setup checksum matches manifest? (release.checksum)
         │ mismatch → abort
         │
         ▼
 [Layer 2] Authenticode chain valid AND publisher pinned?
         │ no  → abort (in Required / Strict mode)
         │ yes
         ▼
 Run setup / extract zip
```

Most layers are independently opt-in so existing deployments keep working while
tenants migrate to stricter settings.  **Exception: Layer 5 (HTTPS enforcement)
is always active in release builds.**  Existing tenants whose `downloadUrl` or
`latestUrl` values use plain `http://` must migrate those URLs to `https://`
before shipping an updater built with this code, or they will break silently for
all deployed clients.

---

## Layer 1 — Setup checksum (always-on when provided)

Add a `checksum` block to each release entry:

```json
{
  "releases": [
    {
      "checksum": {
        "checksum": "<sha256-hex>",
        "checksumAlg": "SHA256"
      }
    }
  ]
}
```

Supported algorithms: `MD5`, `SHA1`, `SHA256`.

When a checksum is present it **must** match before the setup is executed.
When absent:
- **Relaxed mode** (default): allowed, a warning is logged.
- **Strict mode** (`--strict-verification` CLI): the setup is rejected.
  When a checksum is supplied in strict mode, it must use SHA-256.

---

## Layer 2 — Authenticode publisher pinning

### Global settings (`shared` block)

```json
{
  "shared": {
    "signatureVerificationMode": "WhenPresent",
    "signaturePolicy": "Relaxed",
    "signatureStrategy": "FromUpdaterBinary"
  }
}
```

| Field | Values | Default |
|---|---|---|
| `signatureVerificationMode` | `Disabled`, `WhenPresent`, `Required` | `WhenPresent` |
| `signaturePolicy` | `Relaxed` (chain only), `Strict` (chain + pin) | `Relaxed` |
| `signatureStrategy` | `FromUpdaterBinary`, `FromConfiguration` | `FromUpdaterBinary` |

### FromUpdaterBinary (default, renewal-safe)

The setup's signing certificate subject name is compared against the updater exe's
own subject name.  **Only `subjectName` is compared** — this field is stable across
certificate renewals (tied to your legal entity).

### FromConfiguration (explicit pin)

Supply an explicit pin in the `signatureConfig` block.  Because this travels inside
the signed manifest (Layer 3), rotating it on cert renewal is safe:

```json
{
  "shared": {
    "signatureVerificationMode": "Required",
    "signaturePolicy": "Strict",
    "signatureStrategy": "FromConfiguration",
    "signatureConfig": {
      "subjectName": "My Company, Inc.",
      "issuerName":  "DigiCert Trusted G4 Code Signing RSA4096 SHA384 2021 CA1"
    }
  }
}
```

Per-release overrides are also supported (add `signature`, `signaturePolicy`,
`signatureStrategy` inside the release object).
Remote signature overrides are honored only when the manifest signature was
verified, local configuration does not take precedence, and strict CLI mode
is off. A strict configuration pin must contain at least one non-empty value.

### Certificate renewal runbook

> **Non-negotiable anti-brick guarantee:** an updater that statically pins serial /
> thumbprint will mass-lockout all deployed clients when the cert renews.

Safe renewal procedure for Strict/FromConfiguration:

1. Sign the new manifest (with cert B's identity) **while cert A is still valid**.
2. Publish an updated `signatureConfig` with cert B's `subjectName` (or add
   `serialNumber`/`thumbprint` if you want extra-strict pinning).
3. Sign and publish the manifest with the Ed25519 key (same key — no redeploy).
4. Deployed clients accept cert B through the manifest before you stop using cert A.

If you use **`FromUpdaterBinary`** with `subjectName` comparison only, no action is
needed on renewal — the organization name doesn't change.

---

## Layer 3 — Ed25519 / minisign manifest signature

### Generate a keypair

```sh
minisign -G
# writes ~/.minisign/minisign.key  and  ~/.minisign/minisign.pub
```

### Compile the public key into the updater

Open `src/CustomizeMe.h` and uncomment + fill in the second line of your `.pub` file:

```cpp
#define NV_MANIFEST_PUBLIC_KEY  "RWSxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
```

When `NV_MANIFEST_PUBLIC_KEY` is defined, manifest verification is **mandatory**.

### Install minisign (Windows)

`minisign` is an open-source signing tool by Frank Denis (the libsodium author)
that produces Ed25519 keypairs and the `.minisig` detached signature files that
the updater verifies.

```powershell
# winget (built into Windows 11 / updated Windows 10)
winget install jedisct1.minisign

# Scoop
scoop install minisign

# Chocolatey
choco install minisign
```

Alternatively, download the pre-built `.zip` from the
[minisign releases page](https://github.com/jedisct1/minisign/releases) and put
`minisign.exe` on your `PATH`.

### Generate a keypair (one-time)

```powershell
minisign -G
# Writes:
#   ~/.minisign/minisign.key   <- private key, keep secret
#   ~/.minisign/minisign.pub   <- public key, second line goes into CustomizeMe.h
```

The public key file looks like:

```text
untrusted comment: minisign public key ABCDEF1234567890
RWSxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
```

Copy the second line (`RWS...`) into `src/CustomizeMe.h`:

```cpp
#define NV_MANIFEST_PUBLIC_KEY  "RWSxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
```

Rebuild the updater.  From this point on, manifests without a valid `.minisig`
are rejected at runtime.

### Sign the manifest on every publish

```powershell
minisign -S -s "$env:USERPROFILE\.minisign\minisign.key" -m updates.json
# produces updates.json.minisig alongside updates.json
```

Serve both files from the same URL base.  The updater fetches
`<manifestUrl>.minisig` automatically and verifies it before parsing the JSON.

### Verify locally (sanity check)

```powershell
minisign -V -p minisign.pub -m updates.json
```

### Operations reference

| Topic | Detail |
|---|---|
| Keypair rotation | Generate a new pair, recompile with the new public key, ship a new updater build. |
| Authenticode cert renewal | No action needed — the Ed25519 key is independent of the X.509 cert lifecycle. |
| CI / automated signing | Store `minisign.key` as a CI secret; add `minisign -S ...` as the final step of your manifest publish pipeline. Use `-W` to create a passphrase-less key for unattended signing. |
| Passphrase | `minisign -G` prompts for a passphrase; use `-W` to skip it for CI environments. |

### Rollback / downgrade protection

Add a monotonically increasing `manifestVersion` integer to the root of the manifest:

```json
{
  "manifestVersion": 42,
  ...
}
```

Deployed clients persist the highest accepted version in the registry for the
updater identity and channel. After a version is recorded, manifests without a
version or with a lower version are rejected. An invalid manifest does not
raise the recorded version.

---

## Layer 4 — Self-updater hardening

The self-updater DLL (`dll/dll.cpp`) now:

1. Downloads the new updater binary to a **temporary file** (not the final path).
2. Verifies the **checksum** (`--checksum` / `--checksum-alg` CLI args, forwarded
   from the signed manifest via `instance.latestChecksum`).
3. Verifies the **Authenticode signature** using WinVerifyTrust and requires
   the verified publisher subject and issuer organization to match the
   installed updater. Routine certificate renewal can work without a matching
   leaf thumbprint, but changes to those identities require a separate migration.
4. Only on success: atomically swaps the temp file into the final path.
5. On any failure: restores the original binary from the hidden backup.

When Vicius can write to its installation, it checks that the installed DLL
stream matches the embedded helper and keeps it protected against writes or
deletion through the launch. If elevation is required, Vicius asks UAC to
launch the installed updater itself. The elevated updater then stages its
embedded helper in an administrator-protected directory.

Elevated self-update requires an administrator-protected installation on the
Windows system drive, with no reparse points along the installation path.
Installations that need elevation but do not meet these requirements must be
updated through their normal installer.

To supply a checksum for the self-updater binary, add `latestChecksum` to the
`instance` block:

```json
{
  "instance": {
    "latestVersion": "2.0.0",
    "latestUrl": "https://updates.example.com/Updater.exe",
    "latestChecksum": {
      "checksum": "<sha256-hex-of-Updater.exe>",
      "checksumAlg": "SHA256"
    }
  }
}
```

---

## Layer 5 — URL scheme enforcement

`downloadUrl` (per release) and `latestUrl` (self-updater) **must use `https://`**
in release builds.  Plain `http://`, `file://`, and any other scheme are rejected
immediately after the manifest is parsed — before any download starts.

> **Migration required for existing HTTP tenants.**  Any deployment whose manifest
> contains `http://` download URLs will start failing once the updater is rebuilt
> with this code.  Move those URLs to `https://` before shipping.

### Allowed exceptions

| Condition | Allowed URLs |
|---|---|
| Debug build (`!NDEBUG`) | `http://localhost`, `http://127.0.0.1`, `http://[::1]` |
| Compile-time flag `NV_FLAGS_ALLOW_HTTP_DOWNLOAD` | Same localhost addresses as above |

`NV_FLAGS_ALLOW_HTTP_DOWNLOAD` is intended for CI/integration-test pipelines that
spin up a local HTTP server.  It must never be set in production builds.

---

## Strict mode CLI flag

Pass `--strict-verification` to the updater binary to enable strict mode globally:

- Checksum absent → reject (instead of warn-and-allow).
- Authenticode mode upgraded from `WhenPresent` to `Required`.
- Comparison policy upgraded from `Relaxed` to `Strict`.

---

## Example manifest

See `examples/configs/example_secure_updates.json` for a fully-annotated example
that demonstrates all layers.
