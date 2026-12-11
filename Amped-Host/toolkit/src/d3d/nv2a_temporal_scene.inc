/* Experimental pre-HUD capture. Diagnostic threshold only; never an SDK readiness gate. */
/* Measure per-frame GPU copies before the HUD's depth clear. The trial
 * keeps both snapshots on the renderer queue and performs no CPU readback. */
static struct {
    struct nvk_image color, depth;
    uint64_t frame, count;
    int failed;
} s_scene_stream;

static void scene_stream_cleanup(int idle)
{
    if (idle) {
        nvk_image_free(&s_scene_stream.color);
        nvk_image_free(&s_scene_stream.depth);
    }
    memset(&s_scene_stream, 0, sizeof s_scene_stream);
}

static int scene_stream_image(struct nvk_image *out, const struct nvk_image *source,
                              VkImageAspectFlags view)
{
    VkImageFormatProperties props;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    PFN_vkGetPhysicalDeviceImageFormatProperties get_props =
        (PFN_vkGetPhysicalDeviceImageFormatProperties)vkGetInstanceProcAddr(
            C->inst, "vkGetPhysicalDeviceImageFormatProperties");
    if (!get_props
            || get_props(C->phys, source->format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                         usage, 0, &props) != VK_SUCCESS
            || source->w > props.maxExtent.width || source->h > props.maxExtent.height
            || !(props.sampleCounts & VK_SAMPLE_COUNT_1_BIT))
        return 0;
    if (!nvk_image_new(out, source->format, source->w, source->h, 1, usage, view))
        return 0;
    out->aspect = source->aspect;
    return 1;
}

static void scene_stream_copy(struct nvk_image *source, struct nvk_image *dest, VkImageAspectFlags aspect)
{
    VkImageCopy copy = {
        .srcSubresource = {aspect, 0, 0, 1},
        .dstSubresource = {aspect, 0, 0, 1},
        .extent = {source->w, source->h, 1},
    };
    nvk_image_to(s_cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    nvk_image_to(s_cmd, dest, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(s_cmd, source->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dest->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    nvk_image_to(s_cmd, dest, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

static void scene_stream_frame(RenderTarget *rt, DepthTarget *dt, int copy)
{
    if (s_scene_stream.failed || s_scene_stream.frame == s_presents + 1)
        return;
    s_scene_stream.frame = s_presents + 1;
    if (copy) {
        if (!s_scene_stream.color.img) {
            if (!scene_stream_image(&s_scene_stream.color, &rt->im, VK_IMAGE_ASPECT_COLOR_BIT)
                    || !scene_stream_image(&s_scene_stream.depth, &dt->im, VK_IMAGE_ASPECT_DEPTH_BIT)) {
                scene_stream_cleanup(1);
                s_scene_stream.failed = 1;
                (fprintf)(stderr, "[AMPED_SCENE_STREAM] sampled snapshot allocation failed\n");
                return;
            }
            nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
        }
        if (rt->im.w != s_scene_stream.color.w || rt->im.h != s_scene_stream.color.h
                || dt->im.w != s_scene_stream.depth.w || dt->im.h != s_scene_stream.depth.h
                || rt->im.format != s_scene_stream.color.format
                || dt->im.format != s_scene_stream.depth.format) {
            s_scene_stream.failed = 1;
            (fprintf)(stderr, "[AMPED_SCENE_STREAM] source extent or format changed\n");
            return;
        }
        end_encoder();
        ensure_cmd();
        if (!s_cmd) {
            s_scene_stream.failed = 1;
            (fprintf)(stderr, "[AMPED_SCENE_STREAM] command buffer unavailable\n");
            return;
        }
        scene_stream_copy(&rt->im, &s_scene_stream.color, VK_IMAGE_ASPECT_COLOR_BIT);
        scene_stream_copy(&dt->im, &s_scene_stream.depth, VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    ++s_scene_stream.count;
    if (s_scene_stream.count == 1 || s_scene_stream.count % 200u == 0)
        (fprintf)(stderr, "[AMPED_SCENE_STREAM] copy=%d count=%llu guest=%u host=%ux%u\n",
                  copy, (unsigned long long)s_scene_stream.count, nv2a_pb_gpu_state()->flips, rt->hw, rt->hh);
}

/* One-frame research capture before a clear erases the world depth. The
 * HUD can reuse the same attachment after that clear. */
static const char *s_scene_probe_prefix;
static int s_temporal_play;
static int s_scene_probe_checked, s_scene_probe_armed, s_scene_probe_done;
static int s_scene_probe_pairs, s_scene_capture_index;
static unsigned s_scene_capture_limit = 1;
static int temporal_fast_on(void);
static uint64_t s_scene_last_capture;
static int s_scene_stream_mode;
typedef struct {
    DepthTarget *depth;
    VkImage color_image, depth_image;
    uint64_t frame, generation;
    unsigned draws;
    uint64_t indices;
} SceneDepthCandidate;
static SceneDepthCandidate s_scene_depth[RT_MAX][DT_MAX];

static int scene_depth_enabled(void)
{
    if (!s_scene_probe_checked) {
        s_scene_probe_checked = 1;
        s_scene_probe_prefix = getenv("AMPED_TEST_SCENE_DEPTH_PREFIX");
#ifdef AMPED_TEMPORAL_SDK
        s_temporal_play = getenv("AMPED_TEMPORAL_PLAY") != NULL && nvk_temporal_sdk_ready();
#endif
        const char *pairs = getenv("AMPED_TEST_SCENE_PAIRS");
        s_scene_probe_pairs = pairs && !strcmp(pairs, "2");
        s_scene_capture_limit = s_scene_probe_pairs ? 2 : 1;
        const char *frames = getenv("AMPED_TEST_TEMPORAL_FRAMES");
        if (frames && *frames) {
            char *end; unsigned long count = strtoul(frames, &end, 10);
            if (!*end && count >= 2 && count <= (temporal_fast_on() ? 36000u : 64u)) s_scene_capture_limit = (unsigned)count;
        }
        const char *mode = getenv("AMPED_TEST_SCENE_STREAM_MODE");
        if (mode && !strcmp(mode, "observe"))
            s_scene_stream_mode = 1;
        else if (mode && !strcmp(mode, "copy"))
            s_scene_stream_mode = 2;
    }
    if (world_fx_on() || s_temporal_play) {
        s_scene_probe_armed = 1;
        return 1;
    }
    return s_scene_probe_prefix && *s_scene_probe_prefix && !s_scene_probe_done;
}

static int scene_depth_slot(const RenderTarget *rt)
{
    for (int i = 0; i < RT_MAX; ++i)
        if (rt == &s_rt[i])
            return i;
    return -1;
}

static void scene_depth_record(const RenderTarget *rt, DepthTarget *dt, unsigned indices)
{
    if (!scene_depth_enabled() || !rt || !dt || rt->w != 640 || rt->h != 480)
        return;
    int pos = scene_depth_slot(rt);
    if (pos < 0)
        return;
    SceneDepthCandidate *candidate = &s_scene_depth[pos][dt - s_dt];
    if (candidate->frame != s_presents + 1 || candidate->color_image != rt->im.img
            || candidate->depth_image != dt->im.img) {
        *candidate = (SceneDepthCandidate){
            .depth = dt, .color_image = rt->im.img, .depth_image = dt->im.img, .frame = s_presents + 1
        };
    }
    candidate->generation = dt->amped_write_gen;
    ++candidate->draws;
    candidate->indices += indices;
}

static int scene_depth_file(const char *suffix, const void *data, size_t len)
{
    char path[1024];
    int written = snprintf(path, sizeof path, "%s%s%s", s_scene_probe_prefix,
                            s_scene_capture_index ? ".next" : "", suffix);
    if (written < 0 || (size_t)written >= sizeof path)
        return 0;
    FILE *file = fopen(path, "wb");
    if (!file)
        return 0;
    int ok = fwrite(data, 1, len, file) == len;
    return fclose(file) == 0 && ok;
}

static const uint8_t *host_readback(RenderTarget *rt);
static void amped_depth_probe(DepthTarget *dt, int after_clear, float clear_value, int scene);
static int scene_depth_sample(DepthTarget *dt);
static int temporal_fast_on(void);
static int temporal_camera_sample(DepthTarget *dt);
static int temporal_skin_sample(void);
#ifdef AMPED_TEMPORAL_SDK
static int temporal_sdk_scene(RenderTarget *rt);
static int temporal_fast_scene(RenderTarget *rt, DepthTarget *dt);
#endif

static void scene_depth_arm(void)
{
    if (!scene_depth_enabled() || s_scene_probe_armed || s_presents % 30u)
        return;
    char path[1024];
    int n = snprintf(path, sizeof path, "%s.ready", s_scene_probe_prefix);
    if (n < 0 || (size_t)n >= sizeof path)
        return;
    FILE *file = fopen(path, "rb");
    if (file) {
        s_scene_probe_armed = 1;
        fclose(file);
    }
}

static void scene_depth_before_clear(RenderTarget *rt, DepthTarget *dt)
{
    if (!scene_depth_enabled() || s_scene_last_capture == s_presents + 1
            || rt->hw < 640 || rt->hh < 480
            || rt->hw > 3840 || rt->hh > 2880
            || rt->im.format != VK_FORMAT_B8G8R8A8_UNORM)
        return;
    int pos = scene_depth_slot(rt);
    if (pos < 0)
        return;
    SceneDepthCandidate candidate = s_scene_depth[pos][dt - s_dt];
    s_scene_depth[pos][dt - s_dt].frame = 0;
    /* Reject small batches before the full terrain/rider pass. The sample
     * threshold is specific to the diagnostic route, not a gameplay gate. */
    if (!s_scene_probe_armed || candidate.frame != s_presents + 1
            || candidate.indices < ((world_fx_on() || s_temporal_play) ? 1u : 100000u) || candidate.color_image != rt->im.img
            || candidate.depth != dt || candidate.depth_image != dt->im.img || dt->fresh
            || dt->amped_write_gen != candidate.generation
            || dt->amped_write_flip != s_presents + 1 || !dt->amped_readback
            || dt->hw != rt->hw || dt->hh != rt->hh)
        return;
#ifdef AMPED_TEMPORAL_SDK
    if (temporal_fast_on() && ((!nvk_temporal_sdk_ready() && !world_fx_on())
        || !nvk_temporal_sdk_gameplay((uint32_t)s_presents, NULL))) return;
#endif

    if (s_scene_stream_mode) {
        scene_stream_frame(rt, dt, s_scene_stream_mode == 2);
        return;
    }
#ifdef AMPED_TEMPORAL_SDK
    if (world_fx_on() || s_temporal_play) {
        if (dt->zeta != 0x0061C000u || (rt->offset != 0x00874000u && rt->offset != 0x00748000u)
            || !nvk_temporal_sdk_gameplay((uint32_t)s_presents, NULL)) return;
        s_scene_last_capture = s_presents + 1;
        temporal_fast_scene(rt,dt);
        return;
    }
#endif
    s_scene_probe_done = 1;
    s_scene_last_capture = s_presents + 1;
    (fprintf)(stderr, "[AMPED_SCENE_DEPTH] backend=%llu guest=%u color=%08X zeta=%08X last_attached=%08X gen=%llu host=%ux%u writes=%u indices=%llu\n",
              (unsigned long long)s_presents, nv2a_pb_gpu_state()->flips, rt->offset,
              dt->zeta, rt->dt ? rt->dt->zeta : 0u,
              (unsigned long long)dt->amped_write_gen, dt->hw, dt->hh, candidate.draws,
              (unsigned long long)candidate.indices);
    uint64_t submit_errors = s_submit_errors;
#ifdef AMPED_TEMPORAL_SDK
    if (temporal_fast_on()) {
        if (!temporal_fast_scene(rt, dt)) {
            (fprintf)(stderr, "[TEMPORAL_FAST] producer failed\n");
            return;
        }
        goto capture_complete;
    }
#endif
    amped_depth_probe(dt, 0, 0.0f, 1);
    if (s_failed || s_submit_errors != submit_errors) {
        (fprintf)(stderr, "[AMPED_SCENE_DEPTH] direct readback submission failed\n");
        return;
    }
    if (getenv("AMPED_TEST_SCENE_GPU_SAMPLE") && !scene_depth_sample(dt)) {
        (fprintf)(stderr, "[AMPED_SCENE_DEPTH] failed to sample the copied depth image\n");
        return;
    }
    if (getenv("AMPED_TEST_CAMERA_MOTION") && !temporal_camera_sample(dt)) {
        (fprintf)(stderr, "[TEMPORAL_CAMERA] motion compute failed\n");
        return;
    }
    if (getenv("AMPED_TEST_SKIN_MOTION") && !temporal_skin_sample()) {
        (fprintf)(stderr, "[TEMPORAL_SKIN] pose compute failed\n");
        return;
    }
#ifdef AMPED_TEMPORAL_SDK
    if (nvk_temporal_sdk_ready() && !temporal_sdk_scene(rt)) {
        (fprintf)(stderr, "[TEMPORAL_SDK] scene probe failed; original color retained\n");
        return;
    }
#endif
    const uint8_t *pixels = host_readback(rt);
    if (!pixels || s_failed || s_submit_errors != submit_errors
            || !scene_depth_file(".bgra", pixels, (size_t)rt->hw * rt->hh * 4u)) {
        (fprintf)(stderr, "[AMPED_SCENE_DEPTH] failed to save paired color\n");
        return;
    }
capture_complete:
    if ((unsigned)s_scene_capture_index + 1 < s_scene_capture_limit) {
        ++s_scene_capture_index;
        s_scene_probe_done = 0;
    }
}
