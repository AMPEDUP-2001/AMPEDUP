/* Native, SDR gameplay only. Keep the allocated color/depth targets, shrink
 * the world viewport, then restore color at the pre-HUD depth clear. */
#include "amped_resolution.h"

static struct {
    struct amped_resolution policy;
    struct nvk_image scratch;
    VkImage source;
    uint64_t frame, resolved;
    unsigned width, height, eligible, reduced, misses, samples, initial;
    int warm;
} s_drs;

static void drs_cleanup(int idle)
{
    if (idle) nvk_image_free(&s_drs.scratch);
    memset(&s_drs, 0, sizeof s_drs);
}

static void drs_init(void)
{
#ifdef AMPED_TEMPORAL_SDK
    const char *goal = getenv("AMPED_TEST_DYNAMIC_FPS");
    if (!goal || (strcmp(goal, "30") && strcmp(goal, "60"))) return;
    if (!C->timestamp_bits || s_hdr || nvk_temporal_sdk_ready()) {
        (fprintf)(stderr, "[DRS] skipped: requires native SDR and GPU timestamps\n");
        return;
    }
    VkFormatProperties format;
    vkGetPhysicalDeviceFormatProperties(C->phys, VK_FORMAT_B8G8R8A8_UNORM, &format);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((format.optimalTilingFeatures & needed) != needed) return;
    amped_resolution_reset(&s_drs.policy, (unsigned)atoi(goal));
    /* Reproducible recovery check on GPUs that never cross the threshold. */
    if (preview_flag("AMPED_TEST_DRS_START_LOW")) s_drs.initial = 12;
    (fprintf)(stderr, "[DRS] target=%u\n", s_drs.policy.target);
#endif
}

static unsigned drs_step(RenderTarget *rt, const DepthTarget *depth)
{
#ifdef AMPED_TEMPORAL_SDK
    if (!s_drs.policy.target || !depth || s_hdr || depth->zeta != 0x0061C000u ||
        (rt->offset != 0x00874000u && rt->offset != 0x00748000u) ||
        rt->w != 640 || rt->h != 480 || rt->hw < 1280 || rt->hh < 960 ||
        rt->im.format != VK_FORMAT_B8G8R8A8_UNORM || s_drs.resolved == s_presents + 1)
        return 16;
    if (s_drs.frame != s_presents + 1) {
        s_drs.frame = s_presents + 1;
        s_drs.warm = !world_fx_on() && !nvk_temporal_sdk_ready() &&
            nvk_temporal_sdk_gameplay((uint32_t)s_presents, NULL);
        if (!s_drs.warm) return 16;
        ++s_drs.eligible;
        if (s_drs.initial) {
            s_drs.policy.step = s_drs.initial;
            s_drs.initial = 0;
            s_drs.policy.cooldown = 12;
        }
    }
    if (!s_drs.warm || s_drs.policy.step == 16) return 16;
    if (!s_drs.source) {
        struct nvk_image *im = &s_drs.scratch;
        if (!im->img) {
            /* Allocate once, only when the GPU actually needs relief. */
            if (!nvk_image_new(im, rt->im.format, rt->hw, rt->hh, 1, VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
                s_drs.policy.target = 0;
                return 16;
            }
            nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
        }
        if (im->w != rt->hw || im->h != rt->hh) return 16;
        s_drs.width = rt->hw * s_drs.policy.step / 16;
        s_drs.height = rt->hh * s_drs.policy.step / 16;
        s_drs.source = rt->im.img;
    }
    if (s_drs.source == rt->im.img) return s_drs.policy.step;
#endif
    return 16;
}

static void drs_resolve(RenderTarget *rt)
{
    if (!rt || !s_drs.source || rt->im.img != s_drs.source) return;
    end_encoder();
    ensure_cmd();
    if (!s_cmd) return;
    struct nvk_image *scratch = &s_drs.scratch;
    VkImageLayout layout = rt->im.layout;
    VkImageCopy copy = { .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, .extent = {s_drs.width,s_drs.height,1} };
    nvk_image_to(s_cmd, &rt->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    nvk_image_to(s_cmd, scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    /* Bilinear blits may touch the texel beyond a subregion. Replicate
     * the final row, column and corner in the reusable larger image. */
    VkImageCopy regions[4] = {copy,copy,copy,copy};
    for (unsigned i = 1; i < 4; ++i) {
        if (i & 1) {
            regions[i].extent.width = 1;
            regions[i].srcOffset.x = (int)s_drs.width - 1;
            regions[i].dstOffset.x = (int)s_drs.width;
        }
        if (i & 2) {
            regions[i].extent.height = 1;
            regions[i].srcOffset.y = (int)s_drs.height - 1;
            regions[i].dstOffset.y = (int)s_drs.height;
        }
    }
    vkCmdCopyImage(s_cmd, rt->im.img, rt->im.layout, scratch->img, scratch->layout, 4, regions);
    nvk_image_to(s_cmd, scratch, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    nvk_image_to(s_cmd, &rt->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit blit = { .srcSubresource = copy.srcSubresource, .dstSubresource = copy.dstSubresource,
        .srcOffsets = {{0,0,0},{(int)s_drs.width,(int)s_drs.height,1}},
        .dstOffsets = {{0,0,0},{(int)rt->hw,(int)rt->hh,1}} };
    vkCmdBlitImage(s_cmd, scratch->img, scratch->layout, rt->im.img, rt->im.layout, 1, &blit, VK_FILTER_LINEAR);
    nvk_image_to(s_cmd, &rt->im, layout);
    if (!s_drs.reduced++)
        (fprintf)(stderr, "[DRS] first resolve %ux%u -> %ux%u\n", s_drs.width,s_drs.height,rt->hw,rt->hh);
    s_drs.source = VK_NULL_HANDLE;
    s_drs.resolved = s_presents + 1;
}

static void drs_feedback(double gpu_ms)
{
    if (!s_drs.policy.target) return;
    if (s_drs.frame != s_presents + 1 || !s_drs.warm) {
        /* Count the gap once per flip, never once per draw. */
        amped_resolution_gap(&s_drs.policy);
        return;
    }
    if (gpu_ms > 0) ++s_drs.samples;
    if (amped_resolution_sample(&s_drs.policy, gpu_ms) || s_drs.eligible % 600 == 1)
        (fprintf)(stderr, "[DRS] frame=%llu world=%u/16 gpu=%.2f samples=%u scaled=%u late=%u\n",
            (unsigned long long)s_presents, s_drs.policy.step, gpu_ms, s_drs.samples, s_drs.reduced, s_drs.misses);
}
