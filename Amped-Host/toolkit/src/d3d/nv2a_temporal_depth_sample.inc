/* Bounded diagnostic compute over an isolated sampled D32 copy. */
static int temporal_depth_compute(DepthTarget *dt, const char *shader, unsigned channels,
                                   const void *push, uint32_t push_bytes, const char *suffix,
                                   struct nvk_image *keep_depth, struct nvk_buffer *keep_output)
{
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkDeviceSize bytes = (VkDeviceSize)dt->hw * dt->hh * sizeof(float) * channels;
    struct nvk_image image = {0};
    struct nvk_buffer data = {0};
    VkShaderModule module = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkSampler sampler_handle = VK_NULL_HANDLE;
    VkImageFormatProperties props;
    VkFormatProperties fp;
    VkDeviceSize saved[RING_N];
    int ok = 0;
    if (!channels || channels > 4 || (push_bytes && !push) || push_bytes % 4
        || push_bytes > C->props.limits.maxPushConstantsSize) return 0;

    PFN_vkGetPhysicalDeviceImageFormatProperties format_props =
        (PFN_vkGetPhysicalDeviceImageFormatProperties)vkGetInstanceProcAddr(
            C->inst, "vkGetPhysicalDeviceImageFormatProperties");
    vkGetPhysicalDeviceFormatProperties(C->phys, dt->im.format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) || !format_props
            || format_props(C->phys, dt->im.format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                            usage, 0, &props) != VK_SUCCESS
            || dt->hw > props.maxExtent.width || dt->hh > props.maxExtent.height
            || !(props.sampleCounts & VK_SAMPLE_COUNT_1_BIT) || bytes > C->props.limits.maxStorageBufferRange)
        return 0;
    if (!nvk_image_new(&image, dt->im.format, dt->hw, dt->hh, 1, usage, VK_IMAGE_ASPECT_DEPTH_BIT)
            || !nvk_buffer_new(&data, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                VK_MEMORY_PROPERTY_HOST_CACHED_BIT) || !data.map)
        goto done;
    /* The view reads depth. The barrier covers both aspects of D32S8. */
    image.aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    VkSamplerCreateInfo sampler_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    if (vkCreateSampler(s_dev, &sampler_info, NULL, &sampler_handle) != VK_SUCCESS)
        goto done;
    VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2, .pBindings = bindings,
    };
    if (vkCreateDescriptorSetLayout(s_dev, &set_info, NULL, &set_layout) != VK_SUCCESS)
        goto done;
    VkPushConstantRange push_range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
    VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &set_layout,
        .pushConstantRangeCount = push_bytes ? 1u : 0u,
        .pPushConstantRanges = push_bytes ? &push_range : NULL,
    };
    if (vkCreatePipelineLayout(s_dev, &layout_info, NULL, &layout) != VK_SUCCESS)
        goto done;
    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = sizes,
    };
    if (vkCreateDescriptorPool(s_dev, &pool_info, NULL, &pool) != VK_SUCCESS)
        goto done;
    VkDescriptorSetAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &set_layout,
    };
    if (vkAllocateDescriptorSets(s_dev, &alloc, &set) != VK_SUCCESS)
        goto done;
    module = module_from_glsl(NVK_STAGE_COMPUTE, shader, "scene depth sample");
    if (!module)
        goto done;
    VkComputePipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main",
        },
        .layout = layout,
    };
    if (vkCreateComputePipelines(s_dev, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline) != VK_SUCCESS)
        goto done;

    VkDescriptorImageInfo input = {sampler_handle, image.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo output = {data.buf, 0, bytes};
    VkWriteDescriptorSet writes[] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &input},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &output},
    };
    vkUpdateDescriptorSets(s_dev, 2, writes, 0, NULL);
    end_encoder();
    ensure_cmd();
    if (!s_cmd)
        goto done;
    nvk_image_to(s_cmd, &dt->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    nvk_image_to(s_cmd, &image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy copy = {
        .srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
        .extent = {dt->hw, dt->hh, 1},
    };
    vkCmdCopyImage(s_cmd, dt->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   image.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    VkImageMemoryBarrier2 ready = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image.img, .subresourceRange = {image.aspect, 0, 1, 0, 1},
    };
    VkDependencyInfo sample_ready = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ready,
    };
    vkCmdPipelineBarrier2(s_cmd, &sample_ready);
    image.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    if (push_bytes) vkCmdPushConstants(s_cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes, push);
    vkCmdDispatch(s_cmd, (dt->hw + 7u) / 8u, (dt->hh + 7u) / 8u, 1);
    VkMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
    };
    VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &barrier,
    };
    vkCmdPipelineBarrier2(s_cmd, &dependency);
    memcpy(saved, s_ring_pos, sizeof saved);
    uint64_t submit_errors = s_submit_errors;
    if (!flush(1, FL_READBACK) || s_failed || s_submit_errors != submit_errors)
        return 0; /* Do not release objects with an outstanding submission. */
    memcpy(s_ring_pos, saved, sizeof saved);
    ok = scene_depth_file(suffix, data.map, (size_t)bytes);
    if (ok && keep_depth) { *keep_depth = image; memset(&image, 0, sizeof image); }
    if (ok && keep_output) { *keep_output = data; memset(&data, 0, sizeof data); }

done:
    if (pipeline) vkDestroyPipeline(s_dev, pipeline, NULL);
    if (module) vkDestroyShaderModule(s_dev, module, NULL);
    if (pool) vkDestroyDescriptorPool(s_dev, pool, NULL);
    if (layout) vkDestroyPipelineLayout(s_dev, layout, NULL);
    if (set_layout) vkDestroyDescriptorSetLayout(s_dev, set_layout, NULL);
    if (sampler_handle) vkDestroySampler(s_dev, sampler_handle, NULL);
    nvk_buffer_free(&data);
    nvk_image_free(&image);
    return ok;
}

static int scene_depth_sample(DepthTarget *dt)
{
    static const char shader[] =
        "#version 450\n"
        "layout(local_size_x=8, local_size_y=8) in;\n"
        "layout(set=0,binding=0) uniform sampler2D src;\n"
        "layout(std430,set=0,binding=1) writeonly buffer Result { float values[]; };\n"
        "void main() {\n"
        "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
        "  ivec2 size = textureSize(src, 0);\n"
        "  if (any(greaterThanEqual(p, size))) return;\n"
        "  values[p.y*size.x+p.x] = texelFetch(src,p,0).r;\n"
        "}\n";
    return temporal_depth_compute(dt, shader, 1, NULL, 0, ".sampled.f32", NULL, NULL);
}

static int temporal_camera_sample(DepthTarget *dt)
{
    static const char shader[] =
        "#version 450\n"
        "layout(local_size_x=8,local_size_y=8) in;\n"
        "layout(set=0,binding=0) uniform sampler2D src;\n"
        "layout(std430,set=0,binding=1) writeonly buffer Result { vec4 values[]; };\n"
        "layout(push_constant) uniform Params {mat4 clipToPrevious; vec4 jitter;} pc;\n"
        "void main(){\n"
        " ivec2 p=ivec2(gl_GlobalInvocationID.xy), textureExtent=textureSize(src,0);\n"
        " if(any(greaterThanEqual(p,textureExtent)))return;\n"
        " ivec2 size=ivec2(pc.jitter.zw);uint index=uint(p.y*textureExtent.x+p.x);\n"
        " if(any(greaterThanEqual(p,size))){values[index]=vec4(0);return;}\n"
        " vec2 current=(vec2(p)+0.5-pc.jitter.xy)/vec2(size)*2.0-1.0;\n"
        " vec4 previous=pc.clipToPrevious*vec4(current,texelFetch(src,p,0).r,1.0);\n"
        " bool valid=previous.w>1e-8&&!any(isnan(previous))&&!any(isinf(previous));\n"
        " vec2 motion=valid?(previous.xy/previous.w-current)*vec2(size)*0.5:vec2(0);\n"
        " values[index]=vec4(motion,valid?1.0:0.0,0.0);\n"
        "}\n";
    double inverse[16], transform[16];
    struct { float matrix[16], jitter[4]; } params = {0};
    params.jitter[0] = s_temporal_jitter[0]; params.jitter[1] = s_temporal_jitter[1];
    params.jitter[2] = s_temporal_world_frame == s_presents ? (float)s_temporal_render_w : (float)dt->hw;
    params.jitter[3] = s_temporal_world_frame == s_presents ? (float)s_temporal_render_h : (float)dt->hh;
    if (!s_temporal_camera.have || !s_temporal_camera.previous_valid
        || s_temporal_camera.frame != s_presents) {
        (fprintf)(stderr, "[TEMPORAL_CAMERA] no preceding matching camera; no motion sample\n");
        return 1;
    }
    if (!nvk_temporal_inverse(s_temporal_camera.current, inverse)) return 0;
    nvk_temporal_multiply(s_temporal_camera.previous, inverse, transform);
    for (unsigned i = 0; i < 16; ++i) {
        if (!isfinite(transform[i]) || fabs(transform[i]) > 1e20) return 0;
        params.matrix[i] = (float)transform[i];
    }
    int keep = getenv("AMPED_TEST_SKIN_RASTER") != NULL;
    /* Earlier samples were synchronously completed. Replacement cannot race a
     * queued consumer in this bounded diagnostic. Continuous use needs fences. */
    if (keep) temporal_motion_gpu_cleanup(1);
    if (!temporal_depth_compute(dt, shader, 4, &params, sizeof params, ".camera-motion.f32",
                                keep ? &s_temporal_camera_gpu.depth : NULL,
                                keep ? &s_temporal_camera_gpu.vectors : NULL)) return 0;
    if (keep) s_temporal_camera_gpu.frame = s_presents;
    char json[2048];
    int n = snprintf(json, sizeof json, "{\"frame\":%llu,\"previous_frame\":%llu,\"width\":%u,\"height\":%u,\"render_width\":%u,\"render_height\":%u,\"jitter\":[%.9g,%.9g],\"camera_only\":true,\"clip_to_previous\":[",
                     (unsigned long long)s_presents, (unsigned long long)(s_presents - 1), dt->hw, dt->hh,
                     (unsigned)params.jitter[2], (unsigned)params.jitter[3], params.jitter[0], params.jitter[1]);
    if (n < 0 || (size_t)n >= sizeof json) return 0;
    for (unsigned i = 0; i < 16; ++i) {
        int wrote = snprintf(json + n, sizeof json - (size_t)n, "%s%.9g", i ? "," : "", params.matrix[i]);
        if (wrote < 0 || (size_t)wrote >= sizeof json - (size_t)n) return 0;
        n += wrote;
    }
    if ((size_t)n + 4 >= sizeof json) return 0;
    memcpy(json + n, "]}\n", 3); n += 3;
    if (!scene_depth_file(".camera-motion.json", json, (size_t)n)) return 0;
    (fprintf)(stderr, "[TEMPORAL_CAMERA] frame=%llu size=%ux%u camera motion sampled; object motion not included\n",
              (unsigned long long)s_presents, dt->hw, dt->hh);
    return 1;
}
