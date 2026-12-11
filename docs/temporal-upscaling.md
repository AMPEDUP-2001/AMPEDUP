# Experimental DLSS and temporal FSR

This work is isolated from the released 0.9 runtime. Normal builds retain the
original renderer and do not load vendor components. An optional developer build
now runs bounded, real-game DLSS and open-source FSR 3.1.4 reconstruction tests.
This is not yet a production runtime or a released graphics-menu option. Frame
generation is not part of this implementation. No vendor DLLs are committed.

## Native-resolution DLAA trial

The private `AMPED_TEST_TEMPORAL_NATIVE_AA=1` flag keeps world input equal to
output. With the NGX adapter this selects the actual official DLAA mode; feature
creation logs mode and both extents. It does not lower the world resolution.
The existing model hint also controls the DLAA preset. Normal behavior is
unchanged when this developer flag is absent; no player-menu option exists yet.

Muted strict core/synchronization and independent motion/depth checks pass at
2560x1920 with K, and3840x2880 with K and M:2000 SDK dispatches, no fallbacks,
11 rider meshes per numerical snapshot, pause/resume and all SDK clears
protected. Native-resolution AA still requires the retained per-frame history,
jitter, camera/rider velocities and pre-HUD boundary; it is not a spatial filter.

Native SMAA and DLAA K/M have20-second independent game-window replay captures
at6x, linear presentation, original textures, requested60 cap, audio muted.
Recordings are1706x960, not4K video files. DLAA turns SMAA off in these tests.
Replay cameras/timing are NOT frame-aligned, especially with M; side-by-sides
are references for inspecting the modes, not controlled visual-quality proof.
Same-frame source/output GPU crops show local edge smoothing and some foliage
softening, but the source is jittered and is not unjittered native-SMAA ground
truth. Do not rank presets from different viewpoints or declare a universal win.
Camera-cut/particle quality and practical motion cadence need more testing.

The preceding18-case uncapped4x/5x/6x performance comparison found native GPU
work cheaper at every tested size. At6x, native/DLSS-K/FSR averaged2.334/5.752/
4.268 ms respectively.6x is3840x2880 anamorphic internal output, not UHD2160p;
the swapchain stayed1706x960. User now prioritizes quality. Keep DLAA optional
and experimental until matched-motion, HD/aspect/hardware and UI/package gates
pass. Separate DoF/motion-blur feasibility is in visual-effects-feasibility.md.

## Rendering experiment status

- Verified the real pre-HUD world colour/depth pair on Snow Summit. The world
  depth is reused by HUD drawing, so capturing depth at the final flip is wrong.
- Camera reprojection matches independent CPU calculations; rider motion uses
  owned previous/current skeletal inputs and GPU evaluation of the actual NV
  vertex programs. The bounded sample matches all 11 rider meshes and filters
  hidden fragments against scene depth. Other moving effects still need coverage.
- Both providers dispatch with retained history, actual world-only Halton jitter
  and linear SDR colour. Results are encoded back into the main target before
  the original, unjittered HUD draws. Validation-enabled tests also exercise
  explicit provider shutdown before Windows detaches driver/layer DLLs.
- The native-input trial renders the world at 1280x960 inside the existing target
  and reconstructs to 2560x1920, preserving a 4x HUD. Earlier derived-input tests
  reduced an already full-size world image and did not reduce rendering work.
- The bounded proof captures deliberately synchronize/read back resources. A
  separate GPU-resident producer now reuses images, descriptors, pipelines and
  two upload slots retired through the renderer's actual submission serials.
  Muted validation runs check numerical motion, pause/resume and synchronization.
  An explicitly requested one-shot snapshot independently verifies the resident
  camera/skeletal velocity data. Separate readback/validation-free 4x Snow Summit
  coast screening averaged 59.95 FPS for both providers versus 59.97 original,
  with 2323 DLSS / 2325 FSR reconstructions and no spatial fallbacks. These are
  CPU frame-time averages on this RTX 3070 with a 60 cap, not full-game or
  controlled ABBA evidence of a speedup or a locked frame rate.
  Default DEV is unchanged.

Strict synchronization validation is a separate gate from core Vulkan checks.
Both providers now pass targeted Snow Summit tests, including pause/resume and
the numerical snapshot. The original Streamline path still exposes two internal
NGX initialization hazards; switching SDK version or exposure did not fix them.
The optional `temporal_ngx/` adapter instead uses official NGX Init GIPA/GDPA
callbacks to add real GPU dependencies around the SDK's clears. NVIDIA's signed
310.9.16 runtime stays unmodified. Protection defaults on, and no validation
messages are filtered. A same-adapter negative control reproduces the errors.
The protected adapter passed two validation runs and near60 timing screening;
the existing FSR path also passed regression checks. DEV remains unchanged.

Expanded muted 4x regression found that projected-shadow shader variants were
missing from camera/rider recognition. Captured instructions prove the terrain
FD2A819B and skeleton 2D6A3A79/4EEBAD84 variants preserve the original transforms
and append only projector UV instructions. These verified variants are now
recognized without changing the original shader or disabling shadows.
Eight functional/synchronization cases pass across Brighton 1, Altibahn 1,
Snow Summit 2 and Gunny's Gulch with both SDKs, including menus, pause/resume,
camera changes and full Gunny's replay completion. There were 14107 SDK
dispatches, seven isolated conservative fallback frames, and zero validation
errors/warnings. The independent Brighton numerical snapshot also passes.
These are validation-enabled functional checks, not a new performance benchmark
or exhaustive moving-effect, HD pack, aspect-ratio or hardware coverage.
Graphics profiles and packaging remain integration gates; DEV is unchanged.

Uncapped follow-up on December 10 used the same Snow Summit 2 retail replay,
three muted 4x runs per mode, and direct Vulkan GPU timestamps. Mean GPU work
was 2.14 ms native, 4.60 ms DLSS and 2.72 ms FSR. No performance gain was
demonstrated on this RTX 3070 at these settings. Timestamp-disabled controls
and non-exact replay-frame alignment limit precise FPS comparisons. Keep the
native renderer as the performance baseline; profile and reduce temporal
overhead before advertising acceleration or promoting this experiment to DEV.

Two subsequent isolated overhead trials remain opt-in. The direct colour-pass
resolve (`AMPED_TEST_TEMPORAL_DIRECT_RESOLVE=1`) is pixel/alpha bit-identical
to the original same-frame compute resolve, including a real spatial fallback.
It reduces the final GPU stage by about .07-.08 ms, but its eight-run comparison
does not establish an end-to-end gain. Original compute+blit remains the default.
`AMPED_TEST_TEMPORAL_RESOLVE_ORACLE=1` is an intrusive readback proof and must
never be enabled for performance measurements.

`AMPED_TEST_TEMPORAL_LIGHT_HOOKS=1` reuses the actual shader identity selected
by the renderer, filters irrelevant continuous draws before record allocation,
and only prepares a camera viewport while a valid terrain camera is needed.
Skin inputs remain owned, with the original shader/length retained. Over eight
million independent rehashes match (`AMPED_TEST_TEMPORAL_VERIFY_HOOKS=1`);
DLSS numerical and both-provider lifecycle/synchronization gates pass. An
eight-case ABBA comparison reduces correspondence-hook CPU time by roughly40%,
but overall pacing gains are inconclusive. This is not a native renderer fix.

The NGX adapter also accepts an optional `AMPED_TEST_DLSS_RENDER_PRESET` hint:
`default`, `K` or `M`. Unspecified/default retains SDK choice. This changes the
model hint, not the render resolution or quality profile. Current NVIDIA
guidance suggests K as a lower-cost alternative to M/L for RTX20/30 hardware.
The signed runtime and protected-clear callbacks are unchanged; driver/user
overrides may take precedence. K passes a numerical/synchronization coast with
pause/resume and a full Altibahn replay/menu/camera/return regression, including
all 6586 protected working-image clears and zero core/sync warnings or errors.
Same-resolution default/K/K/default on this RTX3070 reduces measured SDK GPU
cost3.779 ->2.022 ms and total GPU work4.614 ->3.076 ms. Native's earlier2.14 ms
is still cheaper: this is a reduction within DLSS, not a demonstrated advantage
over native. Model choice can affect quality and ghosting; leave it explicit
until broader motion/HD/aspect/hardware tests pass. Do not infer an effective
model solely from a requested hint. A final SDK-disabled native smoke passes.

Build the project-owned MSVC adapter separately against the official external
NGX SDK. Select it only with an absolute `AMPED_TEST_DLSS_NGX_DIRECTORY` and a
writable, isolated `AMPED_TEST_NGX_DATA_DIRECTORY`, alongside the existing
`AMPED_TEST_DLSS_DIRECTORY` for the NVIDIA runtime. An ABI version mismatch fails
closed to native rendering. For diagnostics only,
`AMPED_TEST_NGX_CLEAR_BARRIERS=0` reproduces the unprotected failure. This API
adapter performs no global Vulkan interception or binary patching.

The optional `AMPED_TEMPORAL_SDK` CMake feature is OFF by default. It requires
explicit external `AMPED_STREAMLINE_SDK` and `AMPED_FSR_SDK` roots. Developer
launches must also explicitly select `AMPED_TEST_UPSCALER=dlss|fsr` and absolute
SDK directories. Missing/unsupported components retain original rendering.
The `temporal_inputs` presenter trace remains a separate, non-invasive audit;
backend experiment dispatches are logged independently.

The signed FSR SDK 2.4 runtime selects analytical FSR 3.1.6 on this RTX 3070 but
emits internal typed-storage format warnings under Vulkan validation. It is not
the validated fallback. `toolkit/src/d3d/temporal_fsr3/` instead adapts a pinned
open-source SDK v1.1.4 (FSR 3.1.4), with its documented luma-history GLSL format
corrected. Vendor C++ allocations remain inside the separately built adapter;
only project-owned C structures and borrowed Vulkan resources cross the ABI.
Do not silently label that fallback FSR 4 or ML-based FSR.

Before exposing Graphics settings, broaden gameplay/transition classification,
safe fallback after jitter, particle/reactive
coverage and broad motion/pacing regressions. The requested UI will preserve
Original/Off, vendor choice and supported Quality, Balanced, Performance and
Ultra Performance profiles (plus Native AA or DLAA where available), query SDK
render dimensions and save choices through the established apply/restart flow.
Unsupported options must explain why. Preserve the existing batch-selection
behaviour: changing profile should not force a restart at every intermediate row.

## First implemented stage

`Amped-Host/toolkit/src/video/temporal_upscale.h` and `.c` define a C input
contract and a CPU-only history state machine for later provider adapters:

- Separate render/output sizes, scene and provider-context generations, and
  original game-frame identities rather than host-present counts.
- Required scene colour, depth, motion, jitter, camera, exposure and game-frame
  timing metadata. Each image has its own frame/epoch stamp and dimensions so
  mismatched slots and stale depth/velocity can be rejected.
- Explicit linear SDR/HDR encoding, normal/reversed and finite/infinite depth,
  unjittered camera matrices, and one documented motion-vector convention.
- Preparation without history advancement, successful-submission completion,
  duplicate-frame reuse, stale-completion rejection and conservative resets.
- Rejected redraw metadata changes: changing jitter, camera matrices, exposure or
  game-frame time on an otherwise identical frame ID must not silently reuse the
  previous reconstruction.
- Pixel-space Halton jitter generation, consumed by the optional renderer trial.

The contract validates structure, not the truth of captured data. For example,
finite, nonzero matrices are not proof that the right game camera was captured.
Debug views and in-motion comparisons remain mandatory before an SDK can use them.
The current presenter does not supply enough inputs to pass this contract.

## Vulkan readiness audit

On an isolated test profile, add `temporal_inputs` to `RECOMP_TRACE` before
launching the native game executable. Preserve other required launch settings:

```powershell
$env:RECOMP_TRACE = 'temporal_inputs'
$env:RECOMP_LOG_DIAG = '1'
```

The logging override is needed if the launch harness otherwise forces quiet
logging; this trace respects the existing diagnostic logging gate.
The presenter audits the existing composited colour frame and actual source/game
destination dimensions. It reports readiness changes, then counts observations,
newly observed frame IDs and redraws at shutdown. It performs no image copies,
GPU allocation, SDK dispatch, matrix modification or history commitment. It
does not identify a course or classify gameplay; content remains unknown.
For this audit alone, stream/context IDs are fixed to 1. They are **not** suitable
for a real temporal producer.

Expected today: `inputs=0x1`, missing scene/depth/motion/jitter/camera/time/exposure,
unknown encoding and unknown content. Upscaling eligibility also rejects output
smaller than the source. Thus a 4x internal render downsampled into a smaller
window is not classified as an upscaling candidate. The original blit still runs.
No audit output or extra GPU work occurs when the trace key is absent or `0`.

Issue masks are defined in the header. Bits 0-7 correspond to missing required
inputs; other bits describe malformed values, extents, content or stale resources.
Audit results are diagnostic, not FPS or quality measurements.

## Adapter and resource-lifetime rules

1. Select the main world depth target before it is reused by HUD drawing. Resolve
   temporal world colour before the original HUD pass on the render queue. If
   separate resources are published across threads instead, stamp them with the
   same frame/epoch as scene colour; shadow snapshots are not main world depth.
2. Resources must be available to the consuming command buffer with correct Vulkan
   layouts, usage/features, queue synchronization and ownership. Retain the
   images/views/descriptors until its completion fence, even if a newer game frame
   arrives. The CPU descriptor owns no images and enforces no Vulkan barriers.
3. Use unjittered previous-minus-current motion in render pixels, +X right and +Y
   down. Convert signs, normalization and matrix layout in the provider adapter.
   Include moving/skinned rider, board and NPC motion; camera-only vectors are
   insufficient. Add appropriate reactive/transparency inputs for snow and foliage.
4. Publish jitter that was actually applied to world rendering. Keep guest HUD,
   host overlay, menus and movies on suitable separate paths. Neither jitter nor
   linear colour can safely be inferred from the final composited slot.
5. Call `xr_tu_prepare`. FALLBACK means no SDK work; invalidate history when a
   bypass occurs. REUSE means reuse the retained reconstructed image, never feed
   the same guest frame into the SDK again merely because the display refreshes.
6. On DISPATCH, respect the plan's reset mask. Call `xr_tu_complete` only after
   successful SDK recording and queue submission, retaining all required GPU
   state. Report failure with `success=0`; reset again on later device/queue loss.
   A cut request is consumed once per successfully processed game frame.
7. Reset on resource/context destruction, cuts, loads, replay seeks and bypass.
   Extent, depth/colour, generation and nonconsecutive-frame changes also request
   resets. Use a fresh nonzero config ID for every provider/context incarnation.
   Thread ownership is the render consumer; these helpers provide no locks.

## CPU validation

No Vulkan driver or original game files are needed for these standalone tests:

```powershell
cmake -S Amped-Host/toolkit/tests/temporal_upscale -B Amped-Host/build/temporal-tests
cmake --build Amped-Host/build/temporal-tests
ctest --test-dir Amped-Host/build/temporal-tests --output-on-failure
```

Coverage includes missing/stale inputs, bad numeric values, depth conventions,
native-AA dimensions, history reuse, failed submissions, rejected stale/double
completion, explicit cuts, scene/context changes, resize, frame gaps/rewinds/wrap,
time gaps, deterministic jitter and audit redraw counting. The existing
`present_layout` and `present_cadence` suites remain applicable.

## Next milestones

1. Verify main-scene colour/depth capture and guest HUD boundary, with debug views
   before adding a vendor SDK. Publish a real scene epoch with each source frame.
2. Recover unjittered camera transforms and previous object/skinning transforms;
   generate full motion vectors, apply world-only jitter and validate reprojection.
3. Implement a fence-safe Vulkan input/output packet and SDK-optimal render sizes
   independent of the existing integer internal scale. Audit reset transitions.
4. Integrate FSR 3.1 temporal and DLSS Super Resolution adapters using the same
   validated inputs. Query hardware/runtime support; later FSR versions require
   their own support checks. Verify SDK licenses and build/runtime compatibility.
5. Compare matched replays at fixed output size on Snow Summit and Brighton, then
   test 4:3/16:9/21:9, HUD animation, menus, movies, pause, replay and resizing.
   Record scene/upscale/present GPU times, CPU gaps, frame pacing and memory.
   Promote only after quality, correctness and performance checks pass.

Do not treat this groundwork as a performance improvement: it intentionally
changes no rendered pixels. Keep frame generation separate from reconstruction.

References checked 9 December 2026:
[NVIDIA DLSS integration](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS.md),
[AMD FSR 3.1 integration](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v2.4.0/Kits/FidelityFX/docs/techniques/super-resolution-upscaler.md),
[AMD SDK 2.4 release](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases/tag/v2.4.0).
