/* One packed, surveyed X1R5G5B5 light volume. Reuse the normal stage sampler. */
enum { FOLIAGE_SIDE = 64, FOLIAGE_TEXELS = 64 * 64 * 64 };

static struct nvk_image s_foliage;
static uint16_t s_foliage_bytes[FOLIAGE_TEXELS];
static uint32_t s_foliage_offset, s_foliage_flip;

static void foliage_cleanup(int idle)
{
    if (idle)
        nvk_image_free(&s_foliage);
    else
        memset(&s_foliage, 0, sizeof s_foliage);
    s_foliage_offset = s_foliage_flip = 0;
}

static int foliage_format_supported(void)
{
    static VkPhysicalDevice checked;
    static int supported;
    if (checked != C->phys) {
        VkFormatProperties config;
        const VkFormatFeatureFlags features = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        VkImageFormatProperties shape;
        PFN_vkGetPhysicalDeviceImageFormatProperties image_props =
            (PFN_vkGetPhysicalDeviceImageFormatProperties)vkGetInstanceProcAddr(
                C->inst, "vkGetPhysicalDeviceImageFormatProperties");
        vkGetPhysicalDeviceFormatProperties(C->phys, VK_FORMAT_A1R5G5B5_UNORM_PACK16, &config);
        supported = (config.optimalTilingFeatures & features) == features && image_props &&
            image_props(C->phys, VK_FORMAT_A1R5G5B5_UNORM_PACK16, VK_IMAGE_TYPE_3D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                0, &shape) == VK_SUCCESS &&
            shape.maxExtent.width >= FOLIAGE_SIDE && shape.maxExtent.height >= FOLIAGE_SIDE &&
            shape.maxExtent.depth >= FOLIAGE_SIDE;
        checked = C->phys;
        if (!supported)
            (fprintf)(stderr, "[FOLIAGE_VOLUME] packed 3D image unavailable; using stock\n");
    }
    return supported;
}

static int foliage_upload(const uint8_t *guest, uint32_t address, uint32_t flip)
{
    struct nvk_image image = {0};
    VkBufferImageCopy copy = {0};
    VkDeviceSize offset;
    if (!nvk_image_new_volume(&image, VK_FORMAT_A1R5G5B5_UNORM_PACK16, FOLIAGE_SIDE))
        return 0;
    uint16_t *linear = ring_alloc(RING_UP, sizeof s_foliage_bytes, 16, &offset);
    if (!linear) {
        nvk_image_free(&image);
        return 0;
    }
    memcpy(s_foliage_bytes, guest, sizeof s_foliage_bytes);
    unsigned spread[FOLIAGE_SIDE];
    for (unsigned i = 0; i < FOLIAGE_SIDE; ++i) {
        spread[i] = 0;
        for (unsigned bit = 0; bit < 6; ++bit)
            spread[i] |= ((i >> bit) & 1u) << (3 * bit);
    }
    for (unsigned z = 0; z < FOLIAGE_SIDE; ++z)
        for (unsigned y = 0; y < FOLIAGE_SIDE; ++y) {
            const unsigned yz = (spread[z] << 2) | (spread[y] << 1);
            for (unsigned x = 0; x < FOLIAGE_SIDE; ++x)
                *linear++ = s_foliage_bytes[yz | spread[x]] | 0x8000u;
        }
    ensure_up();
    nvk_image_to(s_up, &image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    copy.bufferOffset = offset;
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent = (VkExtent3D){ FOLIAGE_SIDE, FOLIAGE_SIDE, FOLIAGE_SIDE };
    vkCmdCopyBufferToImage(s_up, s_ring[RING_UP].buf, image.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    nvk_image_to(s_up, &image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (s_foliage.img)
        garbage_push(&s_foliage, VK_NULL_HANDLE, NULL);
    s_foliage = image;
    s_foliage_offset = address;
    s_foliage_flip = flip;
    nvk_core_set_diagnostic_idle_cleanup(amped_diagnostic_idle_cleanup);
    static unsigned reported;
    if (reported++ < 8)
        (fprintf)(stderr, "[FOLIAGE_VOLUME] packed upload offset=%08x bytes=%zu flip=%u\n",
                  address, sizeof s_foliage_bytes, flip);
    return 1;
}

static VkImageView foliage_bind(const struct nv2a_pb_vsh *v, uint32_t flip)
{
    const Stage *t = &s_stage[1];
    const uint32_t *regs = nv2a_pb_tex_regs() + 16;
    if (!v->rc_set || !(v->rc_ctl & 255u) || !t->valid || t->mode != 2 ||
            regs[1] != 0x6661033au || regs[2] != 0x00030303u || t->filter != 0x02062000u ||
            !s_stage[0].valid || s_stage[0].mode != 1 || s_stage[0].color != 0x0e || nv2a_texrep_hdr())
        return VK_NULL_HANDLE;
    if (s_foliage.img && s_foliage_offset == t->offset && s_foliage_flip == flip)
        return s_foliage.view;
    const uint64_t end = (uint64_t)t->offset + sizeof s_foliage_bytes;
    if (!t->offset || (end > xbox_GetMappedSize() && (t->offset < NV2A_RT_CONTIG_BASE ||
            end > (uint64_t)NV2A_RT_CONTIG_BASE + NV2A_RT_CONTIG_SIZE)))
        return VK_NULL_HANDLE;
    /* Course data can be replaced at the same guest address between frames. */
    const uint8_t *guest = (const uint8_t *)xbox_GetMemoryOffset() + t->offset;
    if (s_foliage.img && !memcmp(guest, s_foliage_bytes, sizeof s_foliage_bytes)) {
        s_foliage_offset = t->offset;
        s_foliage_flip = flip;
        return s_foliage.view;
    }
    return foliage_format_supported() && foliage_upload(guest, t->offset, flip)
        ? s_foliage.view : VK_NULL_HANDLE;
}
