# Project implementation checklist

Work through these phases in order. The [launcher design](DESIGN.md) defines the expected behavior and the publishing and update protocol.

## 1. Set up the fork and test environment

- [x] Import PineconeMC `11.1.2` at commit `ac99ad44ef98dd73dd9626c7b2b668dd8cbd5c` with upstream history, license, and notices. The local `upstream` remote is configured and the pinned `libnbtplusplus` submodule is initialized.
- [x] Assign `io.github.unitduck.CentralisedLauncher` as the application identifier and reserve that same name for the credential store.
- [x] Build and stage the Windows x64 baseline. [GitHub Actions run](https://github.com/UnitDuck/Centralised-Launcher-MC/actions/runs/45875022149)
- [x] Build and stage the universal macOS baseline and verify Intel and Apple silicon support in the binary. [GitHub Actions run](https://github.com/UnitDuck/Centralised-Launcher-MC/actions/runs/45875022149)
- [x] Set the default executable and data paths to the per-user locations in the design. Audit instance, runtime, cache, settings, and backup paths inherited from upstream so they resolve under the fork's own data directory.
- [x] Pin Minecraft Java `26.3`, Fabric Loader `0.20.1`, and Fabric API `0.166.2+26.3` in the [smoke test pack](tests/testdata/centralised-smoke/modrinth.index.json).
- [x] Prepare the local test server at `127.0.0.1:25566` with the pinned server and mod files and Java 25.

## 2. Build the pack format and local installer

- [x] Specify the versioned invite, current-release record, pack manifest, and local subscription record. Define signing and encryption and verify a small fixture against the [v1 specification](PACK_FORMAT.md).
- [x] Add an export preview to the instance editor. Include pinned mods and dependencies, selected config paths, recommended RAM, and the server entry. Show added, changed, and removed files and flag assets that cannot be shared or downloaded automatically.
- [x] Install the fixture from a [local bundle](PACK_FORMAT.md#fixture) using the upstream game and loader installer and normal first-launch Java setup. Verify file integrity and validate archive paths and size limits before writing into an instance.
- [x] Add managed-file tracking, preservation of overwritten local configs, and a clear choice for handling extra local mods. Seed the Multiplayer entry and implement a per-player RAM override.
- [x] Test the local fixture launch and revision update on Windows. The freshly imported fixture reached the Minecraft welcome screen with Java 25 and the isolated LWJGL FreeType metadata workaround. Revision two passed inventory hash checks and preserved the test world, keybinds, video settings, personal server entry, and a backup of the edited config.

## 3. Add GitHub publishing and subscriptions

- [x] Create the dedicated public [distribution repository](https://github.com/UnitDuck/CentralisedMC-Packs) with `main` as its default branch.
- [x] Verify key recovery against the v1 fixture. The recovered signing seed reproduced the publisher key and signature, and the recovered read key opened the fixture ZIP.
- [x] Add local entry for the admin's fine-grained token and recovery keys, backed by Windows Credential Manager and macOS Keychain. Verify Windows credential persistence using temporary test keys.
- [x] Build and verify a local v1 snapshot from the export preview. Reopen it with the importer and reject a config whose bytes changed after preview.
- [x] Implement and test v1 record signing and snapshot encryption. The Windows fixture test reproduced the Ed25519 signature, decrypted the reference asset, and rejected altered ciphertext, a wrong key, and a wrong revision.
- [x] Implement **Publish update**. Encrypt the snapshot, verify the GitHub Release asset, advance the signed current-release record, and offer the reusable invite. Windows tests covered an upload retry, a rejected digest, a pointer conflict, and read-back after a pointer timeout with simulated GitHub responses.
- [x] Add **Subscribe to instance** under **Add Instance**. Verify the signed release and encrypted asset, show the server and publisher fingerprint, and install after the player confirms trust. The Windows fixture verified anonymous requests and rejection of malformed invites and tampered releases.
- [x] Add invite rotation and reconnect an existing subscription from a replacement code. Windows fixture tests covered duplicate detection, invalid invites, acceptance of the replacement code, and rejection of the old code and key for the rotated release.

## 4. Wire updates into Play

- [x] Check for a signed update when the player clicks **Play**. Track verified and installed revisions separately, retry a verified release after a failed install, and reject stale revisions before applying changes.
- [x] Stage verified files and backups, take a per-instance lock, and apply changes once Minecraft is closed. Resume an interrupted commit from its journal before checking for another update.
- [x] Show install progress, **Retry**, and **Play installed version** when a usable copy exists. Report Minecraft launch failures separately and offer **Restore and play previous pack** when a snapshot is available.
- [x] Explain Microsoft and Ely.by sign-in mismatches before launching a subscribed instance.
- [x] Add **Unsubscribe** with **Keep local instance** and **Move instance to trash**. Windows fixtures verified that the RAM override, a personal world, and edited configs survive update, rollback, and detaching the subscription.

## 5. Add admin backup and restore

- [x] Add **Pack history** and **Mark working**. Retain the latest confirmed working snapshot and its release assets across unsuccessful or unconfirmed publishes.
- [x] Implement **Open backup instance** and **Restore backup for everyone**. A restore publishes the confirmed snapshot as a higher revision under the active key.
- [x] Test rollback from one client that installed the bad release and one that skipped it. In the Windows fixture both reached the restored revision and kept their worlds and RAM overrides. A separate filesystem rehearsal verified all 26 files in the local test server's world backup and restored copy by SHA-256.

## 6. Package, test, and hand off

- [x] Repeat the Windows first launch from a clean profile with upstream LWJGL metadata that resolves the missing FreeType entry without an instance override. On 30 November 2026, Minecraft 26.3 with Fabric Loader 0.20.1 reached the welcome screen in demo mode. The launcher downloaded the corrected Windows x64 and x86 FreeType JARs and their SHA-1 hashes matched the default upstream metadata.

## Remaining work

### Human needed

- [x] Have the admin enter the pack repository's fine-grained GitHub token locally. The Windows live check used the saved credential successfully.
- [ ] Choose the group's private server address for testing with friends on other devices.
- [ ] Have one Windows player and one Mac player test from clean profiles. Each installs the launcher, pastes an invite, chooses a username, and joins the same server. The admin publishes an update and restores a working backup so both players can confirm they receive both revisions.
- [ ] Approve publishing the launcher builds, then share the invite with the group once the checks pass.

### Human not needed

These tasks can be handled by the development agent once the required machine, credentials, or release approval are available.

- [ ] Verify a clean Windows build with the pinned vcpkg OpenSSL dependency. Local Windows tests used the installed OpenSSL library after the vcpkg download hit a certificate error.
- [ ] Build the current launcher on macOS. Verify Keychain persistence and publisher key recovery in a macOS test environment. The universal macOS baseline build is complete.
- [x] Package the per-user ShanyraqMC Windows x64 installer. Verified the installer requests no elevation and the launcher opens from the ShanyraqMC Start menu shortcut.
- [x] Package the per-user ShanyraqMC macOS installer and universal app. GitHub Actions verified the Intel and Apple silicon slices and produced both artifacts. [macOS packaging run](https://github.com/UnitDuck/Centralised-Launcher-MC/actions/runs/48255118058)
- [ ] Verify clean install, upgrade, and uninstall on Windows and macOS alongside existing Minecraft and launcher installations. Check that fresh installs use the paths in the design and run without administrator privileges.
- [x] Verify a live GitHub publish using the locally configured token. Verify an anonymous invite and install its files and inventory in isolated Windows test instances.
- [ ] Rehearse live invite rotation and reconnect an existing player instance through the launcher UI.
- [ ] Exercise a live update through **Play** and interrupt a test install to verify recovery in the launcher UI.
- [ ] Rehearse update fallback, previous-pack restore, the server sign-in mismatch warning, and unsubscribe in the launcher UI on Windows and macOS.
- [ ] Rehearse **Pack history**, **Open backup instance**, and **Restore backup for everyone** with a live test publication. Boot a restored test-world copy before rehearsing a Minecraft or server mod downgrade.
- [ ] Exercise a failed upload, network outage, rate limit, corrupted archive, stale response, full disk, interrupted install, and an update attempted while Minecraft is open. Verify retry and recovery behavior and check that logs omit secrets and invite contents.
- [x] Write the [player guide](PLAYER_GUIDE.md) and [admin guide](ADMIN_GUIDE.md).
- [ ] Publish the verified Windows and macOS builds after the release is approved.

### Publishing and recovery verification

- [x] Published a synthetic pack to the distribution repository from Windows. Verified the replacement invite, reconnected two test subscriptions, and confirmed the old invite was rejected after fixing stale anonymous release lookups.
- [x] Marked revision 1 as working and opened its verified backup. Applied revision 2, restored the previous local pack, and retried the update. Published the working backup as revision 3 and verified rollback on one client that installed revision 2 and one that skipped it. Verified that unsubscribe preserved the local player file.
- [x] Ran the Windows fixture suites covering upload retry, a rejected asset digest, conflicting or stale release records, interrupted transaction recovery, and managed file preservation. Checked the run logs for invite codes and tokens.

The live checks called the launcher's publishing, subscription, and recovery code directly. The open launcher UI rehearsals, macOS checks, and server-world boot still need verification.
