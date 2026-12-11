# Optional depth of field and per-pixel motion blur

Assessment: 10 December 2026. Requested alongside the isolated 5x/6x upscaling
benchmark. Neither effect is implemented or exposed in Graphics settings yet.
Keep Original/HD defaults and stable DEV unchanged. Both are feasible extensions
of the experimental world-buffer work; neither is a free toggle or a proven
performance/quality improvement.

## Verified inputs already available

- `nv2a_temporal_scene.inc:scene_depth_before_clear` identifies the world colour
  and matching depth before the game clears/reuses depth for HUD. A final-flip
  depth read would mix incompatible layers. Preserve this boundary.
- `nv2a_temporal_sdk_scene.inc:temporal_sdk_camera_parameters` publishes actual
  recovered near/far planes, projection/inverse projection and camera transforms.
  `nv2a_temporal_math.h` independently derives and validates these values.
- `nv2a_temporal_runtime.inc:temporal_fast_init` creates linear RGBA16F world
  colour, R32F depth, RG16F pixel motion, R8 reactive and R8_UINT confidence.
  Camera motion is reconstructed from depth/current/previous transforms; the
  rider overwrites it with motion from the actual previous/current skeletal
  shader inputs. These are vectors per pixel, not a radial speed-blur proxy.
- World processing precedes the original unjittered HUD. Both effects can leave
  scores, stance icons, text and overlays sharp; videos/menus should bypass them.
- The inputs have independent numerical checks on Snow Summit, including a
  1920x1440 ->3840x2880 DLSS check with 11 rider meshes and clean synchronization.
  This establishes input validity there, not complete motion/effect coverage.

## What must be separated first

The current continuous world producer is gated on an active temporal SDK. It
cannot simply be called for native rendering when DLSS/FSR are OFF. Refactor a
small provider-independent world-input packet/owner, then make native effects
and upscalers optional consumers. Depth-only DoF should not pay for skeletal
velocity capture; motion blur should not require a vendor SDK or download.
Retain submission-serial retirement, explicit layouts and history resets.

## Depth of field

Practical first prototype: restrained far-field blur with a broad sharp region
around the rider; stronger foreground/bokeh treatment as an optional later mode.
Use recovered projection to derive linear distance and circle of confusion.
Do not blur directly from raw nonlinear depth values or guess near/far planes.

The installed open FidelityFX SDK includes DoF host/shader source, with Vulkan
support documented by AMD. Its integration, shader feature requirements and
resource lifetime still need a separate build/validation pass. Reusing the
local SDK is possible; it is not already linked into our FSR-only adapter.

Suggested controls: Off / Subtle / Cinematic, focus on rider or manual focus,
strength and maximum radius. Defaults OFF. Keep gameplay visibility first;
replays are a good initial comparison route. A future automatic rider focus
can reduce the visible rider-depth mask on GPU and smooth changes in a small
persistent buffer; do not introduce a CPU readback/stall every frame.

Risks: foreground/background colour bleeding, tree cutout halos, snow-particle
depth disagreement, sky treatment, focus pumping and temporal shimmer. Far blur
cannot reconstruct geometry hidden behind foreground objects. Pixel-aspect
correction matters: our 4:3 framebuffer is presented anamorphically in16:9/21:9;
an uncorrected circular kernel could become visibly elliptical.

## Per-pixel motion blur

Feasible first architecture: velocity TileMax, neighbouring-tile dilation, then
a depth-aware gather/reconstruction pass with bounded tap count and radius.
Use the existing unjittered pixel vectors, scale them to the effect resolution,
and normalize shutter exposure against actual frame duration. Reset/disable on
cuts, menus, pause/resume, missing correspondence or invalid depth. Clamp large
velocities instead of stretching one bad sample across the screen.

Suggested controls: Off / Low / High or shutter angle (for example90/180 degrees)
and radius limit; optionally separate camera contribution later. Defaults OFF.
The rider must use its own motion relative to the camera, so a following camera
does not smear a screen-stationary rider like static background geometry.

Coverage is incomplete. Current confidence distinguishes camera/rider validity,
not an exhaustive semantic mask of moving content. NPCs, board spray/particles,
animated billboards, translucent windows and other moving meshes need correct
vectors or a conservative exclusion mask. Camera-only vectors underneath those
pixels are insufficient for a claim of full scene/object motion blur.

## Ordering and cost: test rather than assume

The invariant is world effects BEFORE HUD, with menus/videos bypassed. For a
motion-blur prototype, start after temporal reconstruction and before the final
world encode/composite, with depth-aware upsampled vectors/depth as needed.
This keeps blurred colour out of temporal history, but runs at output resolution.

AMD's effect-specific DoF guide recommends running its DoF before upscaling,
because depth/CoC are available at render resolution. Its general FSR guidance
places DoF/motion blur after upscaling and explicitly allows application-specific
choices. Compare both DoF placements for stability, edge quality, HUD separation
and cost; do not claim a universal ordering rule. Native/SMAA has no temporal
stabilization, which also needs testing. Do not silently use colour-upscaled
depth as though it were geometrically reconstructed high-resolution depth.

No effect timing has been measured yet. Both add texture reads, intermediate
images and GPU passes, with cost increasing with resolution/radius/sample count.
Half-resolution DoF and tile-based motion blur can reduce work, but quality and
disocclusion must be checked. Upscaling might offset some cost; the current
5x/6x comparison alone does not establish that for these unimplemented effects.

## Validation gates

1. Native world-input capture with SDK OFF, unchanged-image pass and clean
   core/synchronization checks; no new CPU readbacks in the normal path.
2. One effect at a time; original/HD, camera cuts, rider motion, snow, tree
   silhouettes, glass and distant scenery. Inspect full-speed motion, not only
   screenshots. Test4:3/16:9/21:9 and leave HUD/movie aspect behavior intact.
3. Identical replay A/B at1x/4x/6x, capped playtest plus uncapped GPU-stage timing,
   memory accounting and native/DLSS/FSR combinations. Keep effects OFF by
   default; only integrate after quality, correctness and pacing checks pass.

## Sources checked

- [AMD FidelityFX DoF integration, requirements, ordering and limitations](https://gpuopen.com/manuals/fidelityfx_sdk/techniques/depth-of-field/).
- [AMD general temporal-upscaling post-process guidance](https://gpuopen.com/manuals/fsr_sdk/techniques/super-resolution-temporal/).
- [McGuire et al., A Reconstruction Filter for Plausible Motion Blur](https://casual-effects.com/research/McGuire2012Blur/index.html).
- [Unity motion-vector limitations for camera-following objects](https://docs.unity.com/en-us/engine/6000.7/manual/cameras/urp/motion-vectors/troubleshooting).

The academic filter is an architectural reference, not code imported into the
project. No new effect dependency, binary, art asset or default was added.
