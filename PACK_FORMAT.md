# Managed pack format v1

This specification defines the bytes exchanged by publishers and subscribers. The [launcher design](DESIGN.md) describes the player and admin workflows.

## Encoding and limits

- JSON uses UTF-8 without a BOM. Reject duplicate keys, unknown fields, invalid Unicode and values outside the documented types. Object member order and whitespace may vary. Positive integer fields use decimal JSON integers in the range 1 through 9,007,199,254,740,991. Byte counts can be zero where specified.
- Binary fields in JSON use unpadded, canonical base64url when labeled `b64`. Digests and pack IDs use lowercase hex. A pack ID is 16 random bytes generated once. Revisions and key generations start at 1 and increase independently. A restore always publishes at a higher revision.
- Limit invites to 1,024 ASCII characters, current records to 16 KiB, manifests to 1 MiB, encrypted assets to 512 MiB, expanded archives to 1 GiB, and manifests to 1,024 files. Apply byte limits while reading. A MiB is 1,048,576 bytes.

## Invite and repository

The code is `CL1.` followed by the unpadded base64url of a JSON object containing exactly `v` (integer 1), `owner`, `repo`, `packId`, `generation`, `readKey` (32 bytes, b64), and `publicKey` (32-byte raw Ed25519 key, b64). Trim surrounding ASCII whitespace before parsing. The publisher generates an independent random read key for each generation using the system cryptographic random generator.

The locator uses lowercase ASCII. `owner` is 1–39 letters, digits or hyphens, begins and ends with an alphanumeric character, and has no consecutive hyphens. `repo` is 1–100 letters, digits, underscores, periods or hyphens and excludes `.` and `..`. Construct GitHub requests from these fields. Read `packs/<packId>/current.json` from the default branch and fetch the asset by numeric ID from that repository's GitHub Releases API. Apply the launcher's HTTPS and redirect restrictions. A subscription is keyed by `packId` and the pinned public key. Reconnecting with a new generation requires the same locator and signing key and a valid signed release for that generation. An ordinary update never replaces the signing key.

## Current-release record

The outer JSON object contains `v` (integer 1), `payload` (b64 of the exact UTF-8 bytes of a JSON object), and `signature` (64 bytes, b64). Sign the ASCII bytes `CLMC release v1`, one zero byte, and then the decoded payload bytes, in that order, using pure Ed25519. Verify those same bytes with the invite's pinned key before interpreting the payload. There is no JSON canonicalization step.

| Signed payload field | Value |
| --- | --- |
| `owner`, `repo`, `packId` | Same values as the invite |
| `generation`, `revision` | Positive integers |
| `assetId`, `assetSize` | Positive integers. Size includes the complete encrypted envelope |
| `assetSha256` | SHA-256 of the complete encrypted envelope, 64 hex digits |
| `publishedAt` | UTC timestamp in `YYYY-MM-DDTHH:MM:SSZ` form, for display |

Reject mismatched identity, lower revisions, lower key generations and a different payload at an already verified revision. A higher signed generation can be reported as requiring a new invite. Persist the verified revision and SHA-256 of the decoded payload together so a failed install can retry the same release. Confirm the asset size and digest before decrypting it. [Ed25519 specification](https://www.rfc-editor.org/rfc/rfc8032)

## Asset envelope

Upload `CLPK1` (five ASCII bytes), 32 random salt bytes, 12 random nonce bytes, the ciphertext, then the 16-byte authentication tag. Generate a fresh salt and nonce for every encryption, including when rebuilding a release. Derive a 32-byte key with HKDF-SHA-256 using the invite read key as input keying material, the envelope salt, and the ASCII string `CLMC pack key v1` as info. Use IETF ChaCha20-Poly1305 with the envelope nonce. Associated data is the first 49 envelope bytes followed by the raw 16-byte pack ID, generation, and revision. Encode both numbers as unsigned 64-bit big-endian integers. Let the crypto library verify the tag before opening or extracting the resulting ZIP. [HKDF specification](https://www.rfc-editor.org/rfc/rfc5869) · [ChaCha20-Poly1305 specification](https://www.rfc-editor.org/rfc/rfc8439)

## Manifest and ZIP

The ZIP contains `manifest.json` at its root and one `files/<path>` entry per bundled file. Use regular files only, with ZIP store or deflate compression. Reject extra entries, duplicate or colliding paths, encrypted ZIP entries, links, traversal and device names. Enforce size limits while decompressing and verify each managed file's size and digest before installing.

| Manifest field | Value |
| --- | --- |
| `v`, `packId`, `generation`, `revision` | Version 1 and the identity and counters from the signed record |
| `name`, `changelog` | Name of 1–120 Unicode scalar values and changelog of 0–4,096 |
| `minecraft`, `fabricLoader` | Exact upstream version IDs, each 1–64 ASCII letters, digits, dots, underscores, plus signs or hyphens |
| `maxRamMiB` | Positive integer in MiB |
| `server` | Object with `name` (1–120 scalar values), `address` and `loginMode` |
| `files` | Full desired managed inventory, possibly empty |
| `restoredFrom` | Optional positive revision strictly below `revision` |

Server `address` is an ASCII DNS hostname, IPv4 address or bracketed IPv6 address, optionally followed by `:port` (1–65535, default 25565). `loginMode` is `username`, `microsoft` or `elyby`, indicating the mode advertised by the operator.

Each file has `path`, `size` (zero allowed), `sha256` (64 hex digits), and `source`. Use `{"kind":"bundle"}` for a file in the ZIP or `{"kind":"download","url":"https://…"}` for a pinned authorized HTTPS URL. A download must match the stated size and digest. Managed paths can be under `config/`, a single `.jar` directly under `mods/`, or a single `.zip` directly under `resourcepacks/`, `shaderpacks/`, or `texturepacks/`. Use ASCII paths up to 240 characters with `/` separators and 1–120 character segments containing letters, digits, `_`, `-`, `.`, `+` or space. Mod JAR and visual pack filenames may also include parentheses, square brackets, exclamation marks, commas, ampersands, and apostrophes. Reject empty segments, `.` and `..`, leading or trailing spaces, trailing dots, and Windows reserved device names. Compare paths case-insensitively. Update subscriber launchers before publishing a pack containing mod filenames with these additional characters or files in the visual pack folders.

## Local subscription record

Store `subscription.json` in the instance root, beside the instance configuration. It contains `v` (integer 1), `owner`, `repo`, `packId`, `publicKey`, `generation`, `keyRef` (credential-store entry name), `verified` (null or an object with `revision`, `generation`, `payloadSha256`), and `installed` (null or an object with `revision`, `generation`, `files`, `seededServer`). Each installed file keeps only its `path`, `size` and `sha256`. `seededServer` is null or the exact `name` and `address` last written by the launcher. A null value represents no record yet. A per-player `maxRamOverrideMiB` may be omitted or set to a positive integer and persists across installs. Follow the transaction journal rules in the design when advancing `installed`.

Use credential-store service `io.github.unitduck.CentralisedLauncher`. The read-key entry name is `pack-read/<packId>/<publicKey>/<generation>`, using the b64 public key; `keyRef` must match the derived value. Keep read keys and signing private keys out of the JSON and logs. Leave credentials for the installed generation available until a verified replacement is committed or no longer needed for recovery.

Open **Edit → Export Preview → Publishing Credentials** to enter an admin token or restore a key pair from a private backup. The token is stored as UTF-8 under `github-publish/<lowercase owner>/<lowercase repo>`. A recovery entry at `pack-recovery/<packId>/<generation>` contains the raw 32-byte Ed25519 seed followed by the raw 32-byte pack read key. This is the admin recovery entry. Subscriber read keys use the separate entry defined above. Windows prefixes entry names with the service and a slash. macOS uses the service and entry name as separate Keychain attributes. The dialog checks the input format. Verify the recovered publisher identity and current asset before publishing.

Local `.clpack` imports write `local-pack.json` beside `instance.cfg`. It records the pack ID, generation, revision, Minecraft and Fabric versions, recommended RAM, advertised server, seeded server entry, and installed paths, sizes, and SHA-256 hashes. Local updates use the previous inventory to determine which files the pack can remove. The existing instance memory override in `instance.cfg` supplies the player's settings and is carried forward with the copy.

## Fixture

For a local install, choose **Add Instance → Import** and select a `.clpack` file. This is the plaintext ZIP described in **Manifest and ZIP**. Use a bundle from someone you trust. The local installer checks the manifest, paths, limits and SHA-256 hashes. Pinned downloads use HTTPS on the Modrinth CDN or the CurseForge CDN's direct file URL for mods and visual packs. Manifest URLs cannot carry credentials or query parameters. CurseForge downloads can follow one HTTPS redirect from `edge.forgecdn.net` to `mediafilez.forgecdn.net` for the same file path. The launcher sends the configured CurseForge API key to the initial CurseForge host only. The standard instance creation flow prepares Minecraft and Fabric, and the normal first-launch flow selects Java.

To build a local fixture, ZIP `manifest.json` and `files/` from the fixture directory at the archive root. Include regular file entries only, including `files/config/managed-smoke.properties`. Use the `.clpack` extension. The Fabric API JAR is downloaded at import time.

The [v1 fixture](tests/testdata/managed-pack-v1/) uses public test-only keys and the loopback server. `invite.txt`, `current.json`, and `asset.clpk` are the input files. `manifest.json` and `files/` are the expected decrypted content, and `subscription.json` shows the state after installation. The bundled config and pinned Fabric API cover both file sources. The Fabric API download matches the [existing Modrinth fixture](tests/testdata/centralised-smoke/modrinth.index.json). The release asset ID and repository are illustrative. Verify the signed record and open the asset directly from local bytes.
