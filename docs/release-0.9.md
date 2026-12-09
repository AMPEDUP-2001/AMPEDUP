# AMPEDUP! 0.9

This update focuses on CPU efficiency, build tooling and a separate updater for
existing Windows installations. The original and optional 34-material HD Pack,
4:3/16:9/21:9 modes, custom music folders, graphics settings, saves and replays
remain available. Original textures remain the fresh-install default.

## Efficiency and reliability

- **Texture preparation:** decode compressed textures in blocks, reducing repeated
  palette work while preserving the original pixels, including small mip levels
  and partial blocks. The tested 1024-square DXT1/3/5 decoding operations went from
  about 7.03/7.86/10.45 ms to 1.72/1.59/2.31 ms. This is a decoder measurement,
  not a fourfold increase in game FPS.
- **Shader constant uploads:** copy contiguous runs together, preserving split
  packets and the existing cursor rules. The isolated upload operation used about
  56% less CPU time in the longer alternating comparisons.
- **Interrupt handling:** avoid redundant ownership checks when the relevant
  interrupt is absent and preserve an interrupt raised after a snapshot. Timeout
  clocks and the existing polling policy are unchanged.
- **Faster source generation:** reuse complete function decodes between translation
  passes. The measured generation stage fell from roughly 54–55 seconds to
  37–38 seconds, with all 79 baseline outputs byte-identical. This stage uses
  more Python memory: roughly 758 MiB peak in the measured process, compared with
  121 MiB before. This is not a reduction in total installation time by 32%.
- **Analysis-cache correctness:** include the observed execution seed set in
  cache validity, so changed evidence cannot silently reuse stale analysis.

These changes reduce specific CPU costs. The tested course sections stayed close
to the existing 60 FPS range; a general FPS increase or a locked frame rate on
low-end hardware has not been established. Minimum hardware requirements remain
unverified. Potato Mode remains available at original resolution with a 30 FPS cap.

## Updating

For an existing **standalone installation**, use `Update-AMPEDUP-0.9.exe` from this
release. Close the game and select the existing folder containing `AMPEDUP!.exe`.
The updater verifies the retained original game files and builds the new version
locally. A healthy supported installation does not need its ISO again.

Saves, settings, replays, custom music, shortcuts and unknown user files stay in
place. Changed program files are backed up, unchanged program files are skipped,
and the launcher can recover an interrupted update. Build tools may be downloaded
on the first update; verified archives are cached for later releases. This is a
separate per-release download, not a background self-updater or instant binary patch.
See [update and recovery details](STANDALONE-UPDATER.md).

For **RecompLauncher**, use its Update action. Preparation revision 14 rebuilds the
runtime from your supported ISO or extracted folder when requested, keeping the
profile outside the rebuilt runtime. The standalone updater does not manage these
installations. Discover may take time to pick up the GitHub release.

New installations can choose the Online installer or the all-in-one installer.
Neither edition distributes original game files or a prebuilt game executable;
setup uses the player's supported European multilingual disc files.

## Validation and remaining limits

The selected tooling changes passed 668 tests and 114 subtests, the combined native
candidate passed 13 checks, and the 79 baseline generation outputs and 27 discovery
outputs matched their reference hashes. The decoder comparison checked more than
three million output pixels. Muted 4x course comparisons and short 4:3/16:9/21:9
replay sections were checked before the GPU pause.

Updater testing includes atomic replacement interruptions, real Windows EXE
recovery, changed inputs, protected paths, junctions, managed-mode refusal, download
retries/timeouts, cache reuse, repeat updates and data preservation. The test
wizard reaches 100% and Finish, and failures retain actionable error messages.

Installation checks for this release are CPU/disk/network work. No new long
controller/audio/full-course playtest is claimed at publication: game launches
and GPU workloads are paused at the maintainer's request. Earlier short replay
and startup checks do not prove every route, controller action or audio mix.
The experimental division-lifting change and unhelpful caching experiments were
left out of this release.
