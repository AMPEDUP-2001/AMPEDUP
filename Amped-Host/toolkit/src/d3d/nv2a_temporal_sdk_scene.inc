/* Shared, unjittered camera parameters for bounded proof and GPU runtime. */
static int temporal_sdk_camera_parameters(struct nvk_temporal_dispatch *parameters)
{
    double inverse[16], transform[16], undo[16];
    if (!nvk_temporal_inverse(s_temporal_camera.current, inverse)) return 0;
    nvk_temporal_multiply(s_temporal_camera.previous, inverse, transform);
    if (!nvk_temporal_inverse(transform, undo)) return 0;
    struct nvk_temporal_camera_parameters camera;
    if (!nvk_temporal_decompose_camera(s_temporal_camera.current, &camera)) return 0;
    static struct nvk_temporal_camera_parameters anchor;
    static uint64_t anchor_epoch, last_frame = UINT64_MAX;
    uint64_t epoch = 0;
    if (temporal_fast_on()) nvk_temporal_sdk_gameplay((uint32_t)s_presents, &epoch);
    if (last_frame == UINT64_MAX || (last_frame != s_presents && last_frame+1 != s_presents)
        || epoch != anchor_epoch || !nvk_temporal_projection_close(&anchor, &camera)) {
        anchor = camera; anchor_epoch = epoch;
    }
    last_frame = s_presents;
    camera.near_plane = anchor.near_plane; camera.far_plane = anchor.far_plane;
    camera.fov = anchor.fov; camera.aspect = anchor.aspect;
    memcpy(camera.projection, anchor.projection, sizeof camera.projection);
    memcpy(camera.inverse_projection, anchor.inverse_projection, sizeof camera.inverse_projection);
    parameters->camera_near = (float)camera.near_plane; parameters->camera_far = (float)camera.far_plane;
    parameters->camera_fov = (float)camera.fov; parameters->camera_aspect = (float)camera.aspect;
    for (unsigned i = 0; i < 3; ++i) {
        parameters->camera_position[i] = (float)camera.position[i];
        parameters->camera_right[i] = (float)camera.right[i];
        parameters->camera_up[i] = (float)camera.up[i];
        parameters->camera_forward[i] = (float)camera.forward[i];
    }
    for (unsigned i = 0; i < 16; ++i) {
        unsigned row = i % 4, col = i / 4;
        // Common camera reprojection uses image +Y down. SL clip constants use
        // +Y up, so change basis on both sides. Pixel motion itself stays Y down.
        float sign = (row == 1 ? -1.f : 1.f) * (col == 1 ? -1.f : 1.f);
        parameters->clip_to_previous[i] = (float)transform[i] * sign;
        parameters->previous_to_clip[i] = (float)undo[i] * sign;
        parameters->projection[i] = (float)camera.projection[i];
        parameters->inverse_projection[i] = (float)camera.inverse_projection[i];
    }
    return 1;
}

/* Bounded real-game SDK dispatch proof, off screen. This deliberately does not
 * enable a player option: continuous history, jitter and transition handling
 * must be established before production integration. */
static int temporal_sdk_scene(RenderTarget *rt)
{
    static const char pack_source[] =
        "#version 450\nlayout(local_size_x=8,local_size_y=8) in;\n"
        "layout(set=0,binding=0) uniform sampler2D colorIn;\n"
        "layout(set=0,binding=1) uniform sampler2D depthIn;\n"
        "layout(set=0,binding=2) uniform sampler2D motionIn;\n"
        "layout(rgba16f,set=0,binding=3) writeonly uniform image2D colorOut;\n"
        "layout(r32f,set=0,binding=4) writeonly uniform image2D depthOut;\n"
        "layout(rg16f,set=0,binding=5) writeonly uniform image2D motionOut;\n"
        "layout(r8,set=0,binding=6) writeonly uniform image2D reactiveOut;\n"
        "layout(push_constant) uniform Source{uint divisor;}sourceInfo;\n"
        "vec3 linearize(vec3 c){return mix(c/12.92,pow((c+0.055)/1.055,vec3(2.4)),greaterThan(c,vec3(0.04045)));}\n"
        "void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy);\n"
        " if(any(greaterThanEqual(p,imageSize(colorOut))))return;\n"
        " int d=int(sourceInfo.divisor);ivec2 source=p*d,nearest=source;\n"
        " vec3 c=vec3(0);float z=1.0;\n"
        " for(int y=0;y<d;y++)for(int x=0;x<d;x++){ivec2 q=source+ivec2(x,y);\n"
        "  c+=linearize(texelFetch(colorIn,q,0).rgb);float v=texelFetch(depthIn,q,0).r;\n"
        "  if(v<z){z=v;nearest=q;}}\n"
        " vec4 m=texelFetch(motionIn,nearest,0);\n"
        " imageStore(colorOut,p,vec4(c/float(d*d),1));\n"
        " imageStore(depthOut,p,vec4(z));\n"
        " imageStore(motionOut,p,vec4(m.xy/float(d),0,0));\n"
        " imageStore(reactiveOut,p,vec4(m.z<0.5?1.0:0.0));}\n";
    static const char encode_source[] =
        "#version 450\nlayout(local_size_x=8,local_size_y=8) in;\n"
        "layout(set=0,binding=0) uniform sampler2D linearIn;\n"
        "layout(rgba8,set=0,binding=3) writeonly uniform image2D encodedOut;\n"
        "void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy);\n"
        " if(any(greaterThanEqual(p,imageSize(encodedOut))))return;\n"
        " vec3 c=max(texelFetch(linearIn,p,0).rgb,vec3(0));\n"
        " vec3 s=mix(c*12.92,1.055*pow(c,vec3(1.0/2.4))-0.055,greaterThan(c,vec3(0.0031308)));\n"
        " imageStore(encodedOut,p,vec4(clamp(s,0.0,1.0),1));}\n";
    struct nvk_image *depth = &s_temporal_camera_gpu.depth;
    struct nvk_image *velocity = &s_temporal_camera_gpu.velocity;
    struct nvk_image images[6] = {0};
    const VkFormat formats[6] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT,
        VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM};
    struct nvk_buffer readback = {0};
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkShaderModule module = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkShaderModule encode_module = VK_NULL_HANDLE;
    VkPipeline encode_pipeline = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSet set, encode_set;
    const int apply = getenv("AMPED_TEST_TEMPORAL_APPLY") != NULL;
    int ok = 0;
    if (!depth->img || !velocity->img || s_temporal_camera_gpu.frame != s_presents) return 1;
    if (!getenv("AMPED_TEST_SKIN_VISIBLE_ONLY") || !getenv("AMPED_TEST_SKIN_ALL")) return 0;
    struct nvk_temporal_dispatch parameters = {0};
    if (!temporal_sdk_camera_parameters(&parameters)) return 0;
    uint32_t input_w = rt->hw / temporal_input_divisor(), input_h = rt->hh / temporal_input_divisor();
    for (unsigned i = 0; i < (apply ? 6u : 5u); ++i)
        if (!nvk_image_new(&images[i], formats[i], i >= 4 ? rt->hw : input_w, i >= 4 ? rt->hh : input_h, 1,
                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT)) goto done;
    VkDeviceSize bytes = (VkDeviceSize)rt->hw * rt->hh * 8;
    if (!nvk_buffer_new(&readback, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT) || !readback.map) goto done;
    VkDescriptorSetLayoutBinding bindings[7] = {0};
    for (unsigned i = 0; i < 7; ++i)
        bindings[i] = (VkDescriptorSetLayoutBinding){i, i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                                   1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo si = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 7, .pBindings = bindings};
    if (vkCreateDescriptorSetLayout(s_dev, &si, NULL, &set_layout) != VK_SUCCESS) goto done;
    VkPushConstantRange source_range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &source_range};
    if (vkCreatePipelineLayout(s_dev, &li, NULL, &layout) != VK_SUCCESS) goto done;
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8}};
    VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 2, .poolSizeCount = 2, .pPoolSizes = sizes};
    if (vkCreateDescriptorPool(s_dev, &pi, NULL, &pool) != VK_SUCCESS) goto done;
    VkDescriptorSetLayout layouts[2] = {set_layout, set_layout};
    VkDescriptorSet sets[2];
    VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool, .descriptorSetCount = 2, .pSetLayouts = layouts};
    if (vkAllocateDescriptorSets(s_dev, &ai, sets) != VK_SUCCESS) goto done;
    set = sets[0]; encode_set = sets[1];
    VkSamplerCreateInfo sampler_info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    if (vkCreateSampler(s_dev, &sampler_info, NULL, &sampler) != VK_SUCCESS) goto done;
    module = module_from_glsl(NVK_STAGE_COMPUTE, pack_source, "temporal SDK input pack");
    if (!module) goto done;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"}, .layout = layout};
    if (vkCreateComputePipelines(s_dev, VK_NULL_HANDLE, 1, &ci, NULL, &pipeline) != VK_SUCCESS) goto done;
    if (apply) {
        encode_module = module_from_glsl(NVK_STAGE_COMPUTE, encode_source, "temporal SDK output encode");
        if (!encode_module) goto done;
        ci.stage.module = encode_module;
        if (vkCreateComputePipelines(s_dev, VK_NULL_HANDLE, 1, &ci, NULL, &encode_pipeline) != VK_SUCCESS) goto done;
        VkDescriptorImageInfo encode_infos[2] = {
            {sampler, images[4].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {VK_NULL_HANDLE, images[5].view, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet encode_writes[2] = {
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = encode_set, .dstBinding = 0, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &encode_infos[0]},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = encode_set, .dstBinding = 3, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &encode_infos[1]}};
        vkUpdateDescriptorSets(s_dev, 2, encode_writes, 0, NULL);
    }
    struct nvk_image *resources[7] = {&rt->im, depth, velocity, &images[0], &images[1], &images[2], &images[3]};
    VkDescriptorImageInfo infos[7]; VkWriteDescriptorSet writes[7];
    for (unsigned i = 0; i < 7; ++i) {
        infos[i] = (VkDescriptorImageInfo){i < 3 ? sampler : VK_NULL_HANDLE, resources[i]->view,
                                         i < 3 ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL};
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = set, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = bindings[i].descriptorType, .pImageInfo = &infos[i]};
    }
    vkUpdateDescriptorSets(s_dev, 7, writes, 0, NULL);
    end_encoder(); ensure_cmd();
    if (!s_cmd) goto done;
    VkImageLayout color_layout = rt->im.layout;
    for (unsigned i = 0; i < 7; ++i) nvk_image_to(s_cmd, resources[i], infos[i].imageLayout);
    vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    uint32_t source_divisor = s_temporal_world_frame == s_presents ? s_temporal_render_w / input_w : rt->hw / input_w;
    vkCmdPushConstants(s_cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof source_divisor, &source_divisor);
    vkCmdDispatch(s_cmd, (input_w + 7) / 8, (input_h + 7) / 8, 1);
    for (unsigned i = 0; i < 4; ++i) nvk_image_to(s_cmd, &images[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    nvk_image_to(s_cmd, &images[4], VK_IMAGE_LAYOUT_GENERAL);
    struct nvk_temporal_dispatch dispatch = parameters;
    dispatch.cmd = s_cmd;
    dispatch.color = &images[0]; dispatch.depth = &images[1]; dispatch.motion = &images[2];
    dispatch.reactive = &images[3]; dispatch.output = &images[4];
    dispatch.color_usage = dispatch.depth_usage = dispatch.motion_usage = dispatch.output_usage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    static uint64_t previous_dispatch = UINT64_MAX;
    dispatch.frame = s_presents; dispatch.frame_ms = 1000.f/60.f;
    dispatch.reset = previous_dispatch == UINT64_MAX || previous_dispatch + 1 != s_presents;
    dispatch.jitter[0] = s_temporal_jitter[0] / source_divisor;
    dispatch.jitter[1] = s_temporal_jitter[1] / source_divisor;
    ok = nvk_temporal_sdk_dispatch(&dispatch);
    s_dyn_valid = 0; s_tset_last = VK_NULL_HANDLE;
    if (ok && apply) {
        nvk_image_to(s_cmd, &images[4], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        nvk_image_to(s_cmd, &images[5], VK_IMAGE_LAYOUT_GENERAL);
        vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, encode_pipeline);
        vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &encode_set, 0, NULL);
        vkCmdDispatch(s_cmd, (rt->hw+7)/8, (rt->hh+7)/8, 1);
        nvk_image_to(s_cmd, &images[5], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        nvk_image_to(s_cmd, &rt->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .srcOffsets = {{0,0,0}, {(int32_t)rt->hw,(int32_t)rt->hh,1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstOffsets = {{0,0,0}, {(int32_t)rt->hw,(int32_t)rt->hh,1}}};
        vkCmdBlitImage(s_cmd, images[5].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      rt->im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        rt->gen = ++s_rt_seq;
    }
    nvk_image_to(s_cmd, &rt->im, color_layout);
    if (ok) {
        nvk_image_to(s_cmd, &images[4], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageExtent = {rt->hw, rt->hh, 1}};
        vkCmdCopyImageToBuffer(s_cmd, images[4].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buf, 1, &copy);
    }
    VkMemoryBarrier2 host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo host_ready = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &host};
    vkCmdPipelineBarrier2(s_cmd, &host_ready);
    VkDeviceSize saved[RING_N]; memcpy(saved, s_ring_pos, sizeof saved);
    uint64_t errors = s_submit_errors;
    if (!flush(1, FL_READBACK) || s_failed || errors != s_submit_errors) return 0;
    memcpy(s_ring_pos, saved, sizeof saved);
    if (ok) {
        previous_dispatch = s_presents;
        ok = scene_depth_file(".sdk-output.f16", readback.map, (size_t)bytes);
    }
    (fprintf)(stderr, "[TEMPORAL_SDK] bounded scene output=%d frame=%llu reset=%d jitter=(%.6g,%.6g) input=%ux%u output=%ux%u near=%.6g far=%.6g fov=%.6g apply=%d; not production reconstruction\n",
              ok, (unsigned long long)s_presents, dispatch.reset, dispatch.jitter[0], dispatch.jitter[1],
              input_w, input_h, rt->hw, rt->hh, dispatch.camera_near, dispatch.camera_far, dispatch.camera_fov, apply);
done:
    if (encode_pipeline) vkDestroyPipeline(s_dev, encode_pipeline, NULL);
    if (encode_module) vkDestroyShaderModule(s_dev, encode_module, NULL);
    if (pipeline) vkDestroyPipeline(s_dev, pipeline, NULL);
    if (module) vkDestroyShaderModule(s_dev, module, NULL);
    if (pool) vkDestroyDescriptorPool(s_dev, pool, NULL);
    if (layout) vkDestroyPipelineLayout(s_dev, layout, NULL);
    if (set_layout) vkDestroyDescriptorSetLayout(s_dev, set_layout, NULL);
    if (sampler) vkDestroySampler(s_dev, sampler, NULL);
    nvk_buffer_free(&readback);
    for (unsigned i = 0; i < 6; ++i) nvk_image_free(&images[i]);
    return ok;
}
