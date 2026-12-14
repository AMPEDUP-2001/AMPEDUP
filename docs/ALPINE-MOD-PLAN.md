# AMPEDUP! and Alpine Edition

Planning draft · 12 December 2026 · Proposed releases **AMPEDUP! 1.1** and **Alpine Edition 1.0** for Windows

## What a player gets

An existing player updates AMPEDUP! once and keeps the same graphics, saves, controls, replays and music. A player who wants Alpine installs a separate visual pack, enables it in Graphics and chooses a lighting preset. Removing it brings back the player's previous look. The game must work offline with the pack absent.

| Player choice | Result |
| --- | --- |
| Original textures, Alpine off | Existing disc appearance with the player's usual display and graphics settings |
| HD Pack, Alpine off | Existing optional HD textures and 1.0 behavior |
| Alpine installed, disabled | No Alpine passes or texture uploads. Keep the saved preset for next time |
| Alpine enabled | A reversible visual preset over the existing installation. Use High daylight on first activation |
| Potato Mode active | Suspend Alpine and keep its preferences for when Potato Mode is turned off |

Keep the 1.0 HD option available to everyone. Installing Alpine must never silently select 6×, DLAA, a different aspect ratio or a different frame cap. Leave the startup sequence independent.

## What goes where

| Owner | Responsibilities |
| --- | --- |
| Base runtime | Validated Vulkan shader implementations, depth access, camera tracking, material identification, HUD exclusion, cache invalidation, preset application and safe fallback |
| Alpine package | A versioned manifest, lighting and weather parameters, material choices, effect strengths, and optional original art with permission to redistribute. Presets must supply real visual data |
| Local installation | Original disc content, generated HD materials, local shader caches, saves and settings. Keep all of these out of the download |
| Launcher | Install, verify, enable, update, roll back and remove the pack. Show its version and any compatibility problem |

The current Horizon Pines preview uses a separate host, a preview adapter and test switches. Its shader logic is compiled into the host. A 1.0 user will need a compatible native build once. Subsequent content-only updates should work without an ISO or compiler. A new renderer capability still needs a compatible host update. Keep the experimental CPU scheduling, driver boost and diagnostic tools outside the pack.

## Build order

### 1. Prove one reversible effect

- Preserve the tested 1.0 and Horizon Pines executables as separate controls. Record their hashes and the exact settings used with each.
- Start with one local Alpine package and two bounded daylight parameters. Use visibly different values to prove the game reads the package. Keep the first prototype limited to one active visual pack.
- Add one capability check in the native host. When the package is missing, invalid, disabled or unsupported, do no Alpine work and report the reason once. Verify this through direct play as well as the settings launcher.
- **Exit check** — change just the preset, launch again, verify the image changes and the executable hash stays identical. Remove the pack, restart and reproduce the pre-install view. Preserve unrelated settings byte-for-byte where practical and compare their parsed values too.

#### Phase 1 implementation · native snapshot

The first pack is **Alpine Daylight**. The compatible preview reads a single file at `mods/alpine-daylight.ampmod` beside the active profile's `settings.toml`. Its sample and manager live in `Amped-Host/packaging/windows`. The two shortcuts in the local preview directory are **Manage Alpine Daylight** and **Play AMPEDUP Daylight**. Both use the isolated `daylight-profile` directory. The regular 1.0 shortcut and Horizon Pines keep their own executables and profiles.

1. Close the preview and open **Manage Alpine Daylight**. Choose **Install**. A new installation starts disabled.
2. Select **Enable** in the manager or switch on **Alpine Daylight** in Graphics and confirm the restart. The previous lighting choice stays saved. Daylight uses High as its base and pauses dynamic resolution. Potato Mode temporarily suspends the effect.
3. Use **Disable** to keep the data for later. **Remove** clears the opt-in and deletes just the installed file. A missing, unsupported or malformed file leaves the previous lighting in control. The host logs the reason at startup.

The v1 file contains three ASCII lines, including a final line break. LF and CRLF are accepted. Strength is the mix between the original scene and the lit scene, from 001 through 100. Warmth adds a warm tint to brighter surfaces, from 000 through 100. Both use exactly three digits. Only validated integers enter the built-in shader. The pack cannot supply code, paths, binaries, or disc content.

```text
AMPEDUP-DAYLIGHT/1
strength=090
warmth=040
```

Phase 2 now installs ZIPs and generates this small snapshot locally. The manager recognizes an existing phase 1 installation. Back up hand-edited legacy data before removing it.

### 2. Establish the package and update contract

#### Phase 2 implementation · local Windows preview

Open **Manage Alpine Daylight**. Use **Install** for the bundled release or **Open ZIP** for a local copy. Enable the pack, choose High or Soft, and start **Play AMPEDUP Daylight**. Close the game to change versions or presets. **Roll back** restores the previous version and its last preset. **Remove** clears the opt-in, both installed versions and the generated snapshot. It leaves the source downloads and unrelated mods alone.

| Local pack version | Presets | Purpose |
| --- | --- | --- |
| 1.0.0 | High (90% strength, 40% warmth) | Matches the phase 1 sample |
| 1.1.0 | High and Soft (55% strength, 15% warmth) | Adds a lower intensity choice |

These are pack versions, independent of the public game version. This preview recognizes the pinned Daylight host and two trusted SHA-256 release hashes. The game executable stays unchanged. There are no network requests or toolchain downloads. A future release needs an updated trusted catalog. No RecompLauncher or public release changes are included.

- Run `python build-daylight.py <preview>/Daylight-Packs` from `Amped-Host/packaging/windows` to reproduce local archives. Python is only needed to author packages.
- Run `daylight-pack.ps1 -Profile <preview>/daylight-profile -Tools <preview>/tools -Action Status`. Supported actions are Manage, Status, Install, Enable, Disable, Preset, Rollback and Remove. Use `Install -Pack <path.zip>` for explicit upgrades or downgrades and `Preset -Preset soft` to select Soft. A new install is disabled. Upgrades keep activation and the current preset if available.
- The manager verifies the host, archive digest, schema, API range, capability and per-file hashes. It accepts only the manifest and one or two typed lighting presets, at most 64 KiB compressed and 4 KiB per entry. Every other payload, including textures and materials, is excluded at this stage. No archive paths are extracted.
- Under the selected profile, `mods/alpine-daylight/v<version>/package.zip` is immutable. A receipt keyed by the SHA-256 of the native snapshot records the selected and previous version and preset. The manager verifies and flushes staged files before replacing the snapshot. When two versions produce identical bytes, replacing the receipt commits the change. A failed final swap leaves the old snapshot selected. Retry clears the reserved staging file. The game needs only the tiny snapshot. Its built-in shader uses the selected values and the normal shader cache.
- Run `test-daylight-format.ps1`, `test-daylight-pack.ps1 -Tools <preview>/tools` and `test-daylight-zip.ps1 -Tools <preview>/tools -Settings <1.0-settings.toml>`. The last test reads a copy of the supplied profile settings. It uses disposable save, music and unrelated mod fixtures. The tests cover bad archives, unsupported builds, duplicate install, a blocked final swap, retry, downgrade, rollback and removal.
- A muted 4× Snow Summit Air Addict replay was checked after upgrade, rollback and removal. Local receipts are in `zip-results.json` in the preview directory. The active renderer, game 1.0 and Horizon Pines preview hashes remained unchanged. This covers the Windows preview. Actual power failure and a filled disk have not been tested.

#### Future extensions

The future Alpine package could expand the current ZIP layout as follows. Its format is independent of any store.

```text
alpine/
  manifest.json
  presets/
    high.json
    golden.json
    twilight.json
  materials/
    trees.json
  LICENSES.md
```

- Require a stable pack ID, version, schema version, supported host API range, required capabilities, a file inventory with SHA-256 values and a list of presets. Use an allowlist of known parameters, types, ranges and material IDs. Reject unknown required capabilities.
- Validate the download against a trusted release digest. Limit file counts, expanded sizes and texture dimensions. Reject path escapes, links, duplicate paths and executable content. Accept data only. Keep shader source, DLLs, scripts and arbitrary launch arguments out of packs.
- Stage under the installation's existing `profile/mods` tree for manual installs. Use immutable version directories and switch the active version only after verification. Retain the previous working version. Block changes while the game is running. Recovery must tolerate an interrupted write or a full disk.
- Keep pack files outside `Amped-Host/run-game`, `runtime` and the base updater's owned file list. Never overwrite `snow-summit-visible.ahd`. Generate any derivative material locally from the verified copy. Rebuild only affected caches, keyed by pack content, material inputs and renderer version.
- **Exit check** — install, upgrade, interrupt, retry, downgrade and uninstall with a populated 1.0 profile. Test an incompatible host, a damaged pack and a second copy of the same ID. Removing Alpine must leave unrelated mods alone.

### 3. Port the complete look in independently testable groups

1. **Lighting and weather** — Low, Medium, High, High + Snow, Golden Hour, Golden + Snow, Aurora, Aurora + Snow and Twilight. Check skies, clouds, sun halo, snow streaks, pause behavior and the full two-minute cycle.
2. **Slopes and foliage** — frost on branches, matching distant trees, gradual frost transitions, Brighton's snowy pine and surface grain. Preserve the existing tree switch distance. Recheck the crown and center of each target. Do not extend all scenery distances.
3. **Board and materials** — powder blending, board spray, drifting snow, reflected light on riders and rails, and the camera-dependent blur adjustment. Respect the player's motion blur and depth of field settings. Keep menus, video and HUD unaffected.

Replace preview environment switches with one resolved set of host capabilities and pack parameters. The current pine chain depends on `graphics.slope_detail` and some variants require loaded HD textures. Use temporary effective values for the full look, explain them in Graphics and leave the player's saved base choices intact. If required resources are missing, offer the supported subset or explain why activation is unavailable. While Alpine lighting suspends dynamic resolution, make that visible and restore the prior mode on exit.

#### Phase 3 implementation · 13 December 2026 · isolated Windows preview

The private archive uses internal package version **2.0.0** to distinguish the new schema from the Daylight packages. This is separate from the public game and proposed release numbers. No public game, installer, store entry or installed 1.0 profile is changed.

- From the workspace open `diagnostics/upscaling-feasibility-20261209/visual-11/Manage Alpine Edition.cmd`. The preview starts installed and disabled, with **High / Full** selected. Close the preview game before managing packages. Choose a weather and detail combination, click **Apply**, then **Enable**. Use **Play AMPEDUP Alpine Edition.cmd**. The preview has its own `edition-profile`, saves and settings. The game itself can switch the installed pack on or off in **Graphics** with a restart. Weather and detail selection remain in the manager for this phase.
- Lighting uses the player's texture and slope choices. Lighting + slopes also requests HD material data, tree shading, slope filtering and contact shadow filtering. Full adds powder, wind effects, directional reflections and a camera-aware blur limit. Low and Medium use the lighter shader paths. Select High or one of the weather looks for detailed ground snow and frosted branches. The new selector does not increase tree switching distances or turn on motion blur or depth of field.
- The manager recognizes nine weather presets and three cumulative layer masks. `packaging/windows/build-daylight.py <preview>/Daylight-Packs` creates the deterministic ZIP. `daylight-pack.ps1 -Edition` checks the preview executable, release hashes and the weather.v2, slopes.v2 and materials.v2 data contracts. The snapshot at `mods/alpine-daylight.ampmod` uses three lines, `AMPEDUP-ALPINE/2`, `lighting=001` to `009` and `groups=001`, `003` or `007`. The existing v1 reader remains supported. The ZIP selects built-in effects and references locally available HD resources. It contains no executable shaders, game data or HD textures.
- The host resolves settings once on startup using `graphics.alpine_daylight` and the installed snapshot. It validates HD resources before enabling the material layers. Missing data keeps lighting available. Potato Mode suspends the pack. Dynamic resolution pauses while the pack is active. The original lighting, texture, slope and resolution choices remain in the player's settings file. The Graphics page shows effective restrictions.
- The private shortcuts use `bin/edition2.exe`. Rebuilding the host requires validating the new binary and updating the matching preview digest in `daylight-zip.ps1`. The separate Daylight and Horizon Pines preview executables stay available. Keep the public Windows launchers and RecompLauncher unchanged until the following phases.

**Phase 3 evidence.** See `EDITION.md`, `edition-verify.py` and `edition-results.json` in the preview directory. The final executable passed 14 muted replay cases on Snow Summit 2, Brighton 1, Gunny's Gulch and Stratton 2. Thirteen ran at 4× and the Potato Mode check correctly reduced 4× to 1×. The tests covered all nine weather choices, all three layer levels, native and DLAA paths, pause and resume, missing HD resources, disabling and removal. Twilight passed 124.843 seconds of active time with zero advance during a 4.617-second pause. Only the cycle test ran the entire replay. Automated manager tests covered all 27 combinations, form controls and rollback. The launcher test exercised the running-game lock, cancellation, restart and persistence. The host checks passed 17 + 12 + 2 + 2 tests. The disabled native and temporal shader variants in the sheen comparison matched their reference bytes. These are functional checks on one machine. Controller feel, frame pacing and release installation remain separate tests.

### 4. Give all launch paths the same settings

- Keep `profile/settings.toml` as the shared source of player choices. Separate the requested pack and preset from what the renderer can actually apply. Keep `graphics.alpine_lighting` for the preview preset and add an explicit enable flag that defaults to off.
- In **Options → Graphics** and **AMPEDUP! Settings**, show status, enable/disable, lighting preset and restore defaults. Put install, remove and rollback in the desktop launcher. Use one confirmation for all pending changes that need a restart. Preview live lighting changes only when the required resources are already active.
- Preserve `--play`, TV shortcuts and the RecompLauncher preparation flow. A missing pack must never block direct play. Verify controller and keyboard operation, narrow and ultrawide layouts, all five game languages and settings persistence after relaunch.
- **Exit check** — make a change in each interface and verify the other interfaces read it correctly. Turning Alpine off must remove active effects and clear stale temporal history.

#### Phase 4 implementation · 13 December 2026 · shared Windows preview settings

The isolated preview lives in `diagnostics/upscaling-feasibility-20261209/visual-11` under the workspace root. Use **Alpine-Preview/AMPEDUP! Settings.lnk** for the desktop launcher or **Alpine-Preview/Play AMPEDUP!.lnk** for direct play. The shortcuts live in that directory only. They use the existing Windows bootstrap and two small preview adapters. The launcher offers **Visual packs** for install, repair, rollback and removal. **Graphics → Alpine** edits the same settings the game uses. The old Daylight and phase 3 preview profiles remain separate. The integrated profile starts with High and Full selected and Alpine off.

- `integrated-profile/settings.toml` is the player file. The game reads `graphics.alpine_daylight` (enabled, default false), `graphics.alpine_weather` (one of nine weather IDs) and `graphics.alpine_detail` (`lighting`, `slopes` or `full`). `graphics.alpine_lighting` remains the base preview preference. Version 2 snapshots supply initial choices if profile keys are missing. The native reader resolves resources on launch. Graphics exposes temporary overrides, missing HD materials and suspension. Restore Alpine defaults turns the pack off and selects High / Full without resetting unrelated graphics options.
- In the game, change weather live when Alpine is active. Lighting is part of the temporal history key. Use **Apply changes and restart** or leave the overlay to confirm the batch. **No** discards the restart changes and keeps live adjustments. A restart is required to activate, disable or change active resource layers. Editing weather or detail while the pack is off only prepares the next activation. The host blocks the autosave timer from writing an unconfirmed restart batch.
- The manager uses `daylight-pack.ps1 -Integrated` and the existing 2.0.0 ZIP. The installation snapshot stays fixed when changing preferences or installing the same version again. Keep the integrated host digest in `daylight-zip.ps1` aligned with the verified `bin/edition3.exe`. The two prior previews retain their own host checks. The installer, public player profile and RecompLauncher metadata have not been updated.
- Verify with both variants of `test-alpine-edition.ps1 -Tools <preview>/tools` (with and without `-Integrated`), the Daylight suites, launcher regression and host tests. In the preview directory, see `PHASE4.md` for screenshots, QA fixtures and limitations. Do not run game tests concurrently with package changes.

### 5. Integrate RecompLauncher in two steps

The [RecompLauncher SDK](https://recomplauncher.com/sdk) describes mod discovery via Thunderstore or GameBanana. The [manifest schema](https://recomplauncher.com/schema/recomplauncher.json) lists GameBanana loaders `nrm`, `otr` and `hmm`. Our current manifest has no `mods` entry. A generic ZIP or an AHD file has no confirmed one-click route.

1. **Baseline** — verify the manual pack in both standalone and managed installations. Expose compatible settings through `recomplauncher.json`. Check behavior when the pack is absent. Update the managed runtime revision and preparation checks together for the new host. Keep optional pack files out of `prepare.done`.
2. **Mods tab feasibility test** — first verify whether an AMPEDUP! Thunderstore community or GameBanana game ID is available. Test an inert sample using a supported format and inspect the actual install path, layout, uninstall behavior and updates in RecompLauncher. Do not disguise a ZIP with a different extension. If compatible, add a read-only discovery path for launcher-managed packs and let that provider own removal. Reject ambiguous duplicate IDs. If incompatible, keep manual installation and document the limitation.

**Exit check** — run a fresh managed setup and an upgrade from 1.0 using the real desktop app. Confirm that replacing `runtime` preserves the profile and pack, and that uninstalling the pack restores the player's choices. Advertise the Mods tab only after a real install, update and removal pass.

#### Phase 5 implementation · 13 December 2026 · local Windows packages

The private preview uses the same pack in the standalone and managed packages. The ZIP is 2,823 bytes of preset data under `tools/visual-packs`. It stays inactive until the player opts in. The renderer and locally generated resources belong to the game build. There is no separate download on first activation.

1. In RecompLauncher settings choose **Alpine Edition → On**, select **Weather** and **Detail**, then play. Alternatively open **AMPEDUP! Settings → Graphics → Alpine**. Both use `profile/settings.toml`. Off, High and Full are the defaults. The installed snapshot supplies fallback values for older profiles.
2. **Open Mods Folder** targets `{install}/profile/mods`. For manual installation, run `AMPEDUP!.exe` without `--play` and choose **Visual packs → Install** or **Open ZIP**. A new manual installation starts disabled. Only known pack versions and digests are accepted.
3. Switch Alpine off to keep it installed and restore base graphics. Potato Mode suspends it. **Visual packs → Remove** disables it and removes its own files. Weather, detail and unrelated mods remain intact. Simply deleting the snapshot while leaving Alpine enabled requests installation again.

The [SDK folder action](https://github.com/elripalda/RecompLauncher/blob/main/docs/DEVELOPERS.md#folders-actions-and-exit_codes) is separate from [provider discovery](https://github.com/elripalda/RecompLauncher/blob/main/docs/DEVELOPERS.md#mods). On 13 December the Thunderstore community list and GameBanana name search yielded no matching AMPEDUP! entry. No provider, loader or third-party ZIP discovery is declared. Recheck before promising a Mods tab.

The 1.1 candidate uses **r19**. The first preparation replaces the 1.0 runtime (r17) or the earlier private preview (r18) and records the local executable digest in the readiness marker. Optional content is outside both `prepare.done` and the runtime swap. Standalone installs use the existing native build receipt. Run `Amped-Host/packaging/windows/test-alpine-installed.ps1 -InstallRoot <prepared-folder>` on each package to check the settings contract against a disposable profile.

**Local checks.** The 1.0 download was prepared from the extracted disc and upgraded through the managed commands. The first upgrade preserved 13 fixture files. A separate interrupted upgrade restored r17, rejected missing input, then accepted the extracted disc and preserved the enabled pack, unrelated mod, settings and replay. Fresh managed XISO setup, upgraded folder setup and standalone XISO setup produced the same game executable. The schema check and all 27 preset/detail combinations passed. Muted launches covered no pack, missing archive, automatic activation, Potato Mode, disabling and removal. The standalone updater repaired a missing bundled ZIP with an empty tool cache and unchanged native executable. A second run skipped the update.

**Replay checks.** The packaged game executable ran Snow Summit 2, Air Addict at 4× with dummy audio. The base case passed pause and resume. With the upgraded profile's installed pack and Twilight / Full, the overlay reported all three settings, the renderer activated all groups, and the full replay passed pause and resume and returned to Replay Theater after 124.41 seconds. Both processes exited 0. See `diagnostics/phase5-alpine` and the `p5-off` and `p5-twilight` cases under the Phase 4 diagnostics path. These functional checks do not measure performance.

**Outstanding before release.** Exercise the real desktop client's local build import, settings persistence, folder action and Play on a fresh install and a 1.0 upgrade. Direct calls to the managed commands and the manifest-driven test cannot prove desktop behavior. The release-wide matrix below remains separate. These are private preview packages from the working tree. Build publishable artifacts from a reviewed revision.

## Engineering map

| Area | Starting points under `Amped-Host` unless noted |
| --- | --- |
| Native rendering | `toolkit/src/d3d/nv2a_pb_vulkan.c`, `nv2a_alpine*.inc`, `d3d8_combiners_glsl.c`, `nv2a_temporal_runtime.inc` |
| Settings | `toolkit/src/overlay/xbox_settings.c`, `overlay_ui.cpp`, `packaging/windows/launcher-graphics.ps1`, root `recomplauncher.json` |
| Launch and update | `packaging/windows/launch.ps1`, `prepare-for-launcher.ps1`, `build-from-disc.ps1`, `update-core.ps1`, [standalone update contract](STANDALONE-UPDATER.md) |
| Assets | `packaging/release/visual/generate.py` and the 1.0 HD material inventory |

## Release checks

- **Compatibility** — compare the actual prior 1.0 executable with the new host and Alpine off. Check original and HD separately, empty and warm caches, old profiles, saves, replays, music, shortcuts, launcher repair and base updates.
- **Appearance** — compare Alpine on with Horizon Pines using matched camera positions. Include Snow Summit 2 Air Addict by the red jump, Brighton 1 Just Chillin by the red target and Gunny’s Gulch No Limits. Check motion, tree silhouettes, snow, rider edges, glass, pause/resume and replay exit. Review the other disc replays for unintended material matches.
- **Performance** — alternate control, candidate, candidate, control at 4× with audio muted. Record the two pre-HUD intervals plus the first ten HUD intervals, then steady frame p99, GPU time and intervals over 25 ms. Investigate repeatable regressions before promotion. Repeat complete 6× Brighton and Snow Summit runs. Verify fallback without DLAA and on lower-end hardware before making compatibility claims.
- **Packaging** — inspect the release archive and licenses, confirm there are no disc files, personal data or test hosts, and verify a pack-only update with an empty build-tool cache. Test rollback after an intentional failure. Publish only after review.

**First implementation milestone** — a local daylight pack that installs, changes a visible parameter and uninstalls cleanly without modifying the game executable. Defer additional mod types and a public store listing until that works.
