# Local Engine Catalog Format

Nudglet can read a catalog from a user-selected local JSON file. Catalog import is a user trust decision: the file is not authenticated by this format, and importing it does not establish a publisher identity. The manager does not fetch catalog data or packages from a network.

The file is UTF-8 JSON, limited to 16 MiB and 4,096 engine entries. The root object has exactly these fields:

```json
{
  "format_version": 1,
  "engines": []
}
```

Each engine object may contain only the following fields. `id`, `kind`, and `display_name` are required; the remaining fields may be omitted or set to `null` where applicable.

```json
{
  "id": "example-engine",
  "kind": "other",
  "display_name": "Example engine",
  "description": "Optional description",
  "version": "1.0.0",
  "package_size_bytes": 123456,
  "installed_size_bytes": 234567,
  "license": {
    "identifier": "Example-License-1.0",
    "display_name": "Example License",
    "full_text": "Exact license text supplied by the catalog publisher",
    "information_url": null
  },
  "dependencies": [],
  "supported_platforms": ["windows_x64", "macos_arm64", "linux_x64"],
  "capabilities": ["example-capability"],
  "checksum": {
    "algorithm": "SHA-256",
    "hexadecimal_digest": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
  },
  "signature": null
}
```

Supported `kind` values are `tesseract`, `ocr_language_pack`, `ffmpeg`, `whisper_cpp`, `opencv_extensions`, `onnx_runtime`, `local_ai_model`, and `other`. Supported platform values are `windows_x64`, `windows_arm64`, `macos_x64`, `macos_arm64`, `linux_x64`, and `linux_arm64`.

Dependencies use exact pins when provided:

```json
{"engine_id":"example-runtime","exact_version":"4.2.0"}
```

Signature metadata describes the verifier input. The desktop engine manager supports the explicit `ed25519-detached-raw-v1` format when the user supplies a local PEM public key and trusts its displayed fingerprint for the exact catalog signer and key ID:

```json
{
  "format": "ed25519-detached-raw-v1",
  "expected_signer": "publisher identity as supplied by the catalog",
  "expected_key_id": "release-key-2026",
  "signature_sha256": null
}
```

The public key must be an Ed25519 SubjectPublicKeyInfo PEM file. Nudglet displays its SHA-256 fingerprint and requires an explicit confirmation before trusting it. Trust is kept in memory for the current application session, can be forgotten before the session ends, and is bound to the exact `expected_signer` and `expected_key_id`; no key discovery or download occurs. The detached signature is exactly 64 raw bytes and signs the complete package file bytes. If `signature_sha256` is supplied, it pins the detached signature file as well. Unsupported signature formats and identities without a key ID fail closed.

The catalog parser rejects unknown fields and unsupported versions. Omitted or `null` metadata means unknown; an empty array means the catalog explicitly lists no entries for that field. A package must still be selected locally. The manager checks the package digest and declared metadata before installation, and the store confines extraction to its private managed directory. Catalog fields, including license and signer claims, are not independently authenticated merely because they parse successfully. The user's separate catalog trust confirmation remains necessary; trusting a package key does not authenticate the catalog that supplied the identity.
