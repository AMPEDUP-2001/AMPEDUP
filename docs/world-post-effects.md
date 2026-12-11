# Optional motion blur and depth of field

Implemented December 10, 2026 in the isolated temporal renderer candidate.
Stable DEV and public releases are unchanged.

## Player controls

Graphics offers **Motion blur: Off / Low / Medium / High** and independent
**Depth of field: 0–100**, in one-point steps or by dragging its slider.
DoF **0 is Off**, and **100 matches the previous High setting**. Both default
to Off. Changes apply immediately,
save in `settings.toml`, and do not request a restart. Potato Mode forces both
off for that launch while preserving the player's normal saved preferences.

```toml
[graphics]
world_motion_blur = "off"
depth_of_field = 0
```

## Rendering

- The existing verified world depth-clear boundary runs these effects before
  the HUD. Title state must be eligible gameplay, with the known world colour
  targets, matching depth attachment/generation and recovered camera matrices.
  Menus and videos are ineligible. Pausing/re-entering invalidates motion
  history; focus is retained when the camera remains continuous.
- Native rendering requires no vendor DLL, diagnostic capture path, ready file
  or selected upscaler. Compilation currently shares `AMPED_TEMPORAL_SDK` and
  its world-input producer in this private branch. This is not yet a standalone
  portable post-effects build option.
- Native effects do not introduce jitter or reduce world resolution. When
  DLSS/FSR is selected, effects consume the reconstructed linear colour before
  gamma encoding. They do not feed blurred colour into upscaler history.
- Motion blur is a bounded, depth-aware, per-pixel velocity gather. Camera
  motion plus matched rider skin poses supply velocities. Levels use 20/35/50%
  shutters at a 60 Hz reference and 8/16/32 maximum gather samples. Shorter
  movement uses a smaller, velocity-dependent sample count while preserving
  the centre/integration weighting. Frame duration
  normalizes exposure; invalid vectors, skin mismatches, reactive pixels,
  large time gaps, camera teleports/large turns and transition frames bypass
  motion blur. This is not radial blur or frame generation.
- Depth of field is a far-field lens blur with a broad sharp foreground range.
  A GPU-only median of 25 depth samples around the rider's screen region drives
  autofocus. Sky/far outliers are ignored; a small deadband, logarithmic
  smoothing and a maximum focus adjustment rate reduce pumping. Strength
  changes and transient title-state gaps preserve focus; camera cuts reset it.
  Strength scales the maximum radius continuously from 0 to 20 pixels at 1080
  render height, scaled with resolution. Previous saved Off/Low/Medium/High
  names migrate to 0/30/60/100, preserving their 0/6/12/20-pixel radii. New saves
  write an integer and values outside the range clamp to 0–100. An up-to-six-level filtered pyramid of premultiplied
  defocused colour replaces the original sparse disk gather. Per-pixel
  interpolation between blur widths and a broader reciprocal-depth transition
  reduce grain and abrupt distance changes. Focused foreground is excluded
  from the far blur layer; source alpha is preserved. Filter offsets account
  for anamorphic pixels via the recovered camera aspect. Only blur levels
  reachable by the selected maximum radius are computed; unused array
  descriptors alias the last valid level.
- Intermediates are linear RGBA16F. Alpha is preserved; depth uses the real
  recovered inverse projection. Resources persist and descriptor sets are
  reused only after their frame slot serial completes. Unchanged effect
  bindings are cached within each retired slot; view/level changes invalidate
  the relevant bindings. Normal play performs
  no CPU GPU-readback. Both Off bypasses effect allocation and dispatch.

## Limits

An opt-in private prototype (`AMPED_TEST_MOTION_EDGES=1`, default Off) adds
trusted-rider TileMax/NeighborMax fields and exterior foreground motion
coverage. It uses each gathered rider sample's actual motion support and
depth; nearer objects, reactive/unknown regions and rider interiors stay
unchanged. Mask-aware colour gathers reject unrelated neighbouring colours.
Coverage is composited after DoF, with defocused rider sources excluded, so
the background's blur radius does not smear sharp foreground motion. It
reuses the baseline pixel in place; neighbour reads use immutable inputs.
This adds GPU work and remains an optional quality experiment, not a speed
optimization or complete silhouette/background-hole reconstruction.

The saved quality key is `graphics.world_motion_blur`; the toolkit's older
numeric `graphics.motion_blur` remains independent. Early private profiles
with string values in the old key migrate when saved. Existing Graphics
motion quality choices and defaults are unchanged. DoF is the independent
0–100 strength slider; it does not change the motion blur setting.

This is a conservative screen-space implementation. Transparency, snow
particles, billboard foliage and other independently animated objects do not
all have separate correct velocities yet. Depth rejection and reactive masks
reduce artifacts but cannot reconstruct missing occluded scenery. DoF uses
screen-region autofocus by default, and currently
blurs distant scenery only. Effects deliberately change the look and stay
optional; visual preference requires a human playtest.

## Direct rider autofocus prototype (December 11)

`AMPED_TEST_RIDER_FOCUS=1` replaces the screen samples with a GPU reduction of
the largest validated, matched rider component. It uses actual indexed
transformed geometry and the recovered inverse projection. XY screen position,
background depth and occluders cannot substitute a different target. The
observed component is the head in the tested Snow Summit scenes; this is not
a hardcoded torso anchor or a general actor-identity API. Other characters,
courses and unusual rider visibility need broader coverage before promotion.

The existing focus deadband, logarithmic smoothing and rate limit remain.
Missing geometry holds the last focus; a camera cut without a target leaves
the scene sharp until reacquisition. Normal gameplay performs no CPU readbacks
or per-vertex CPU autofocus calculation. Native DoF-only now needs rider pose
capture/evaluation when this flag is enabled; that work has a cost. Motion blur
already uses the same pose producer. The flag defaults Off and both public
DEV and the regular FX launcher retain their previous behavior.

Muted opt-in shortcut: `rider-focus-20261211/Start-Rider-Focus.cmd` in the private
study. It uses a separate manual profile, starts new profiles at 4x with DoF
High and motion blur Off, and retains live Graphics quality controls/saves.
`AMPED_TEST_RIDER_FOCUS_PROOF=1`, `AMPED_TEST_RIDER_FOCUS_DROP=a:b` and
`AMPED_TEST_WORLD_FX_SNAPSHOT_FRAME=N` are explicit diagnostic controls. Proof
and snapshots read back the GPU and must be excluded from performance timing.
Ten synthetic GPU cases plus actual indexed-pose CPU comparisons distinguish
real tracking from merely crash-free execution. These live in sibling
`rider-focus-20261211`; see its results for completed regression/timing gates.

## Evidence and continuation

Private logs, same-frame GPU-buffer comparisons, menu state dumps and the
validation matrix are under the active workspace's
`diagnostics/upscaling-feasibility-20261209/world-fx-20261210`.
`test_fx.py` runs muted disposable profiles; `validate_matrix.py` serializes
the GPU cases. `AMPED_TEST_WORLD_FX_SNAPSHOT=1` plus an explicit scene prefix
records one diagnostic before/after pair at effect frame 360; these runs are
excluded from timing comparisons. `check_snapshot.py` checks finite data,
colour range, identical alpha and actual pixel changes.

DoF refinement evidence is in sibling `dof-refine-20261210`. With the explicit
`AMPED_TEST_DOF_REFERENCE=1` flag, the one-shot capture also renders the old
disk gather offscreen from the same input and focus, for a matched old/new
filtering comparison. The normal runtime does not allocate or dispatch that
reference. Raw captures may be removed after checked PNGs/statistics/hashes are
saved to conserve space; regenerate a diagnostic run for raw numeric analysis.

Reference-guided optimization evidence is in `fx-reference-opt-20261210`,
including `REFERENCES.md`, same-input GPU motion/DoF checks and repeated GPU
timestamp comparisons. `AMPED_TEST_WORLD_FX_OPT` privately disables selected
optimizations for A/B comparisons. GPU-timing mode has no validation/readbacks;
its effect-plus-encode stage is not overall frame time. Fixed-percentage FPS
claims cannot be inferred. Optimizing taps does not add missing motion vectors
or implement full TileMax/NeighborMax/silhouette reconstruction.

Edge prototype evidence and conformance fixtures are in sibling
`motion-edges-20261210`. `test_edges.py` and `validate_final.py` use muted,
disposable profiles. The explicit `AMPED_TEST_MOTION_EDGES_PROOF=1` fixture
checks a moving rectangle, nearer occluder, invalid/reactive masks, camera
cut and defocused-source rejection; it performs diagnostic readbacks and
must not be enabled during timing. Reference inspiration:
[TileMax/NeighborMax reconstruction](https://raw.githubusercontent.com/Unity-Technologies/FPSSample/master/Packages/com.unity.postprocessing/PostProcessing/Shaders/Builtins/MotionBlur.shader)
and [motion-blur reconstruction overview](https://www.iryoku.com/next-generation-post-processing-in-call-of-duty-advanced-warfare/).
The prototype is custom and deliberately narrower than those approaches.

Core implementation: `nv2a_world_fx.inc`, `nv2a_world_dof.inc` and
`nv2a_world_motion_edges.inc`; world capture/motion eligibility:
`nv2a_temporal_scene.inc`, `nv2a_temporal_motion_probe.inc` and
`nv2a_temporal_runtime.inc`. Atomic live settings live in
`kernel/nv2a_backend_common.c`; rows and serialization use the existing overlay.

Design references: [depth-aware lens processing](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/depth-of-field/)
and [velocity/depth motion-blur research](https://casual-effects.com/research/McGuire2012Blur/index.html).
The implementation is a small custom compute pass, not AMD FidelityFX DoF.
