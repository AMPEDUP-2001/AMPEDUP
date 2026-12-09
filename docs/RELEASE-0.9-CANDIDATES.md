# AMPEDUP! 0.9 development selection record

This records candidate selection and measurements leading to 0.9. The stable
0.8.4 checkout and the player's installed profile were kept separate during
testing. See [the release notes](release-0.9.md) for included features and the
validation limits at publication. The tables below preserve the experiment scope.

| Candidate | Status | Evidence / remaining gate |
|---|---|---|
| Reuse whole-function decodes during generation | Included in 0.9 | Two alternating pairs: baseline 55.15 / 54.32 s; candidate 37.21 / 37.49 s. Final iterator-safe revision: 37.48 s; all 79 generated outputs still match the release SHA-256 manifest. Combined tooling checks: 668 tests and 114 subtests pass. Peak working set rises from about 121 MiB to 758 MiB. Subsequent updater integration regenerated and compiled the baseline and callback variants. Fresh installer and constrained-memory checks are separate release validation steps. |
| Include observed-execution evidence in analysis-cache validity | Selected for 0.9 | Earlier private fix was missing from this maintained source snapshot. CLI regression: 3 failures / 2 passes before, all five pass after. Changing which seed addresses were actually observed refreshes analysis; reordering the same set reuses it. All 27 forced retail discovery outputs still match the baseline. |
| Cache immutable section bytes and tail probes | Not selected | Three pairs: baseline 15.60 / 15.47 / 15.47 s; candidate 15.11 / 15.15 / 15.34 s. All 27 outputs match, but the small, declining saving does not justify another persistent cache now. Experimental patch retained privately and removed from the candidate source. |
| Bound kernel-event shadow lookups | Not selected | Real-function fixture passes; sparse misses 940 vs 21 ns. Four muted 4x Miracle Mile runs show no useful pacing improvement. Patch retained as an experiment; removed from candidate source. |
| Decode DXT textures a block at a time | Selected for 0.9 | 3,074,481 actual-backend pixel comparisons, edge blocks, tiny mips, guards and zero dimensions pass. Palette factoring: 1024-square DXT1/3/5 7.03/7.86/10.45 -> 1.72/1.59/2.31 ms at the actual kernel's -O2 setting. Stock Miracle Mile and HD West Ridge comparisons remain near the baseline 60 FPS range. This is a texture-preparation saving, not a 4x whole-game FPS claim. |
| Reduce redundant vblank ownership checks | Selected for 0.9 | Exact-loop tests preserve ordinary bits, vblank ownership and kick bypass. Idle checks 6000 -> 0; a synthetic newly raised interrupt survives where the baseline clears it. Timeout clocks and polling policy remain intact. HD West Ridge comparisons and native regressions pass. |
| Contiguous shader constants | Selected for 0.9 | Preserves our method-based cursor and scalar fallbacks. Identical state hash after 6000 mixed/split packets. Three interleaved pairs: old bulk 0.948-0.991 ns/word, candidate 0.421-0.440. HD West Ridge comparisons and native regressions pass. These are operation costs, not overall CPU/FPS percentages. |
| Division operand snapshot | Candidate for 0.9; deferred from combined build | Five executable instruction cases: baseline fails three aliasing cases, patch passes all five; full patched suite passed 667 + 114 subtests. Full generation changes and manifest/native validation remain outstanding. Patch retained privately; lifter and new test removed from the selected source to keep the existing generation recipe valid. |
| Existing-install standalone updater | Selected for 0.9; local integration passes | Separate source-only updater reuses verified installed disc files and cached tools. Two complete local update/build cycles preserve all 610 original files and tracked player data, including sparse disks. 82 transaction/recovery checks, 11 worker cases, 6 local HTTP cases and 12 bootstrap routes pass; simulated wizard reaches 100%/Finish. Muted 4x/21:9 HD/SMAA settings/Quit smoke passes. See STANDALONE-UPDATER.md. Not yet published; broader 0.9 acceptance remains. |

Private evidence is under workspace `diagnostics/0.9-upstream-20261209`.
The source audit is under workspace `Amped-Host/research/upstream-20261209`.
No upstream benchmark percentage is treated as an AMPEDUP measurement.

The combined runtime passes the established 13 native checks. Five kernel-linked
executables were relinked against its archive; the unaffected tests were copied.
Final combined 4:3 / 16:9 / 21:9 muted replay smoke checks passed at 4x. Original
textures in 4:3; HD enabled in 16:9 and 21:9. The 16-second recording windows
averaged 59.99 / 59.97 / 59.87 CPU-frame FPS, with zero intervals over 25 ms.
These short replay windows do not establish full-course or controller acceptance.
The saved 4:3 end frame was reviewed during release preparation. The remaining
saved captures are retained; no additional rendered run or full motion signoff
is claimed while GPU workloads are paused.
The physical display used for timing is 100 Hz, so its alternating 10/20 ms
intervals must be distinguished from guest/game frame timing near 60 FPS.

Release preparation verifies clean setup and callback regeneration and retains
save/settings compatibility checks. Longer controller/audio/full-course
acceptance remains deferred under the GPU pause and is disclosed in the release
notes. The division-snapshot experiment remains excluded; it is not a dependency
of publishing the selected changes.
