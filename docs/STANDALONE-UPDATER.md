# Updating an existing Windows installation

Each source-based standalone package now produces `Update-AMPEDUP.exe` alongside
`Setup-AMPEDUP.exe`. The updater is a separate, smaller download. It contains the
release source and runtime support, without the original game files, a prebuilt
game executable, or the large compiler archives.

1. Close AMPEDUP!.
2. Download the updater from the desired official GitHub release. The standalone
   launcher's **Updates** button opens the latest release page.
3. Run it, select the existing folder containing `AMPEDUP!.exe`, and choose **Update**.
4. Wait for the updater to finish, then start the game normally.

If only the launcher, documentation or release media changed, the updater
verifies and reuses the game executable, HD pack, menus and HUD manifest.
This path works with an empty tool cache. A change to native source, build
tools or disc inputs triggers a local rebuild. An installation from 0.9.6
also rebuilds once to establish a record of its native inputs and outputs.
Later updates check that record and rebuild if a generated file is missing or
changed. A rebuild may download tools. Matching archives in
`.ampedup-update-cache/tool-archives` are reused after SHA-256 verification.

The updater verifies all original files in `Amped-Host/run-game` against the
release's disc manifest. It uses the retained `default.xbe` and never requires the
ISO again for a healthy supported installation. If original files are missing or
modified, repair from the supported disc rather than overwriting them silently.

## Data and recovery

The `profile` tree (including saves, replays, settings and custom music), original
disc tree, shortcuts and unknown user files stay in place. Only an explicit set
of program paths may be replaced. Existing unknown files are never pruned. Mods
that replace an owned program file may be superseded, with the old bytes retained
in the update backup; unrelated mod files are left alone.

The new version is built separately. Atomic file replacements retain old bytes,
and a flushed journal records the transaction. The recovery-aware launcher is
replaced first. After an interrupted update, its embedded helper waits for the
launcher process to exit before restoring the old executable and other files.
An interruption after the commit is verified and completed instead of reverted.
Unexpected edits or invalid backups stop recovery with an actionable error.

Generated build/source workspaces are removed after the attempt. Build logs and
backups of changed program files remain in `.ampedup-update-<id>` for diagnosis.
Recovery after an interrupted file replacement also removes its generated build
and stage directories. If the machine stops during compilation before a transaction
is started, an unfinished workspace may remain; keep its build log when reporting
the problem. This does not change the working installation or player profile.
The updater and game share a named mutex, so an active game or another update
prevents a new transaction. A junction or symbolic link along an update path is
rejected. This first updater does not remove obsolete program files or provide a
user-facing downgrade button.

RecompLauncher owns updates for its installations. The standalone updater refuses
them (manifest or `RECOMPLAUNCHER=1`); the standalone update action is disabled
there. This work does not change RecompLauncher's data location or prepare schema.

## Building and checks

Use the existing `build-package.ps1 -Online` or `-ToolArchives <directory>` command.
The complete source, including new files, must be committed for a public package.
`-ReleaseVersion x.y.z.0` sets
the packaged bootstrap version without changing the source file. Explicit
`-PreviewSource` includes the current nonignored working tree for **local QA**,
marks the embedded recipe as a preview, and never modifies the Git index. Do not
publish a preview package as a release.

Unattended QA: `Update-AMPEDUP.exe --install <folder> --noninteractive`.
Transaction/recovery tests: Windows PowerShell 5.1 `-File test-update.ps1`.
The tests include interruption boundaries, SHA mismatches, protected data/path
rejection, unknown user edits, and recovery of a real mapped Windows EXE.
`test-update-downloads.py` exercises the cache and retry/timeout behavior against
a local HTTP server. `test-update-worker.py` checks orchestration with a tiny
builder fixture; `test-bootstrap.py` covers standalone/managed/setup/update entry
points. `test-update-wizard.ps1` runs a simulated worker in the wizard and checks
the 100%/Finish state without installing software. Test output paths must be new.

Local integration QA updated a copied 0.8.4 installation using all 610 retained
disc files, fresh analysis/generation and compilation. All 610 originals and 14
tracked player/unknown files were byte-identical afterward. A second full update
also preserved all 25 player files present then, including private sparse disks.
The updated game passed a muted 4x/21:9 HD/SMAA launch, settings-overlay and Quit
smoke test. The tests do not replace full-course, physical-controller, audio or
lower-memory acceptance before the public 0.9 release.

Release automation must upload the separate updater asset as well as both setup
editions; generating the file does not itself publish it. Signing/distribution
authentication and a future in-launcher download flow are separate work. The
current Updates button opens the official release page; it does not install code
in the background.
