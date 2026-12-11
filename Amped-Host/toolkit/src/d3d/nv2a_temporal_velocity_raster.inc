/* Diagnostic only: replay one real skinned mesh into a camera-motion field.
 * W records depth disagreement. The default probe retains hidden fragments for
 * inspection; the explicit filtered probe rejects disagreement over two D32
 * ULPs near 1. Neither mode establishes coverage of every moving object. */
static int temporal_skin_raster(const TemporalSkinRecord *skin, VkBuffer poses)
{
    static const char vertex_shader[] =
        "#version 450\n"
        "layout(location=0) in vec4 currentClip;layout(location=1) in vec4 previousClip;\n"
        "layout(location=0) out vec4 previous;layout(location=1) out vec4 current;\n"
        "void main(){gl_Position=currentClip;previous=previousClip;current=currentClip;}\n";
    static const char fragment_shader[] =
        "#version 450\n"
        "layout(location=0) in vec4 previous;layout(location=1) in vec4 current;\n"
        "layout(set=0,binding=0) uniform sampler2D worldDepth;\n"
        "layout(push_constant) uniform Visibility{uint visibleOnly;uint width;uint height;}visibility;\n"
        "layout(location=0) out vec4 motion;\n"
        "void main(){\n"
        " if(previous.w<=1e-8||current.w<=1e-8)discard;\n"
        " vec2 size=vec2(visibility.width,visibility.height);\n"
        " vec2 pixels=(previous.xy/previous.w-current.xy/current.w)*size*vec2(0.5,-0.5);\n"
        " float z=texelFetch(worldDepth,ivec2(gl_FragCoord.xy),0).r;\n"
        " if(visibility.visibleOnly!=0u&&abs(gl_FragCoord.z-z)>1.1920929e-7)discard;\n"
        " motion=vec4(pixels,2.0,abs(gl_FragCoord.z-z));}\n";
    struct nvk_image *depth = &s_temporal_camera_gpu.depth;
    struct nvk_image *output = &s_temporal_camera_gpu.velocity;
    struct nvk_buffer indices = {0}, readback = {0};
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSet set;
    VkFormat format = VK_FORMAT_R32G32B32A32_SFLOAT;
    VkDeviceSize bytes = (VkDeviceSize)depth->w * depth->h * 4 * sizeof(float);
    int ok = 0;
    if (!poses || !depth->img || !s_temporal_camera_gpu.vectors.buf
        || s_temporal_camera_gpu.frame != s_presents || skin->row.frame != s_presents
        || skin->topology != NV2A_TOPO_TRIANGLES || !bytes
        || bytes > s_temporal_camera_gpu.vectors.size) return 0;
    int initialize = !output->img;
    if ((initialize && !nvk_image_new(output, format, depth->w, depth->h, 1,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT))
        || !nvk_buffer_new(&indices, (VkDeviceSize)skin->index_count * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0) || !indices.map
        || !nvk_buffer_new(&readback, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT) || !readback.map) goto done;
    memcpy(indices.map, skin->indices, (size_t)skin->index_count * sizeof(uint32_t));
    VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo set_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &binding};
    if (vkCreateDescriptorSetLayout(s_dev, &set_info, NULL, &set_layout) != VK_SUCCESS) goto done;
    VkPushConstantRange filter_range = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 3 * sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &set_layout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &filter_range};
    if (vkCreatePipelineLayout(s_dev, &layout_info, NULL, &layout) != VK_SUCCESS) goto done;
    VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size};
    if (vkCreateDescriptorPool(s_dev, &pool_info, NULL, &pool) != VK_SUCCESS) goto done;
    VkDescriptorSetAllocateInfo alloc_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &set_layout};
    if (vkAllocateDescriptorSets(s_dev, &alloc_info, &set) != VK_SUCCESS) goto done;
    VkSamplerCreateInfo sampler_info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    if (vkCreateSampler(s_dev, &sampler_info, NULL, &sampler) != VK_SUCCESS) goto done;
    VkDescriptorImageInfo image_info = {sampler, depth->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &image_info};
    vkUpdateDescriptorSets(s_dev, 1, &write, 0, NULL);
    vs = module_from_glsl(NVK_STAGE_VERTEX, vertex_shader, "temporal velocity replay VS");
    fs = module_from_glsl(NVK_STAGE_FRAGMENT, fragment_shader, "temporal velocity replay FS");
    if (!vs || !fs) goto done;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkVertexInputBindingDescription vertex_binding = {0, 16 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attributes[2] = {
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 8 * sizeof(float)},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 12 * sizeof(float)}};
    VkPipelineVertexInputStateCreateInfo vertex_input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vertex_binding,
        .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = attributes};
    VkPipelineInputAssemblyStateCreateInfo assembly = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo viewport_state = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo raster = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = skin->cull, .frontFace = skin->front, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo multisample = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState blend = {.colorWriteMask = 15};
    VkPipelineColorBlendStateCreateInfo blend_state = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &blend};
    VkDynamicState dynamics[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dynamics};
    VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
    VkGraphicsPipelineCreateInfo pipeline_info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rendering, .stageCount = 2, .pStages = stages, .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &assembly, .pViewportState = &viewport_state,
        .pRasterizationState = &raster, .pMultisampleState = &multisample,
        .pColorBlendState = &blend_state, .pDynamicState = &dynamic, .layout = layout};
    if (vkCreateGraphicsPipelines(s_dev, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline) != VK_SUCCESS) goto done;
    end_encoder(); ensure_cmd();
    if (!s_cmd) goto done;
    VkMemoryBarrier2 reads = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
        .dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT};
    VkDependencyInfo read_ready = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &reads};
    vkCmdPipelineBarrier2(s_cmd, &read_ready);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {depth->w, depth->h, 1}};
    if (initialize) {
        nvk_image_to(s_cmd, output, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(s_cmd, s_temporal_camera_gpu.vectors.buf, output->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    }
    nvk_image_to(s_cmd, output, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo color = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = output->view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo render = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {depth->w, depth->h}}, .layerCount = 1,
        .colorAttachmentCount = 1, .pColorAttachments = &color};
    vkCmdBeginRendering(s_cmd, &render);
    uint32_t rw = s_temporal_world_frame == s_presents ? s_temporal_render_w : depth->w;
    uint32_t rh = s_temporal_world_frame == s_presents ? s_temporal_render_h : depth->h;
    VkViewport viewport = {0, (float)rh, (float)rw, -(float)rh, 0, 1};
    VkRect2D scissor = {{0, 0}, {rw, rh}};
    vkCmdSetViewport(s_cmd, 0, 1, &viewport);
    vkCmdSetScissor(s_cmd, 0, 1, &scissor);
    vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    uint32_t visibility[3] = {getenv("AMPED_TEST_SKIN_VISIBLE_ONLY") != NULL, rw, rh};
    vkCmdPushConstants(s_cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof visibility, visibility);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(s_cmd, 0, 1, &poses, &offset);
    vkCmdBindIndexBuffer(s_cmd, indices.buf, 0, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(s_cmd, skin->index_count, 1, 0, 0, 0);
    vkCmdEndRendering(s_cmd);
    s_dyn_valid = 0; s_tset_last = VK_NULL_HANDLE;
    nvk_image_to(s_cmd, output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(s_cmd, output->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buf, 1, &copy);
    VkMemoryBarrier2 host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo host_ready = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &host};
    vkCmdPipelineBarrier2(s_cmd, &host_ready);
    VkDeviceSize saved[RING_N]; memcpy(saved, s_ring_pos, sizeof saved);
    uint64_t submit_errors = s_submit_errors;
    if (!flush(1, FL_READBACK) || s_failed || s_submit_errors != submit_errors) return 0;
    memcpy(s_ring_pos, saved, sizeof saved);
    ok = scene_depth_file(".skin-raster.f32", readback.map, (size_t)bytes);
    if (ok) (fprintf)(stderr, "[TEMPORAL_SKIN_RASTER] frame=%llu size=%ux%u shader=%08X; diagnostic depth disagreement, not SDK-ready\n",
                      (unsigned long long)s_presents, depth->w, depth->h, skin->row.shader);
done:
    if (pipeline) vkDestroyPipeline(s_dev, pipeline, NULL);
    if (vs) vkDestroyShaderModule(s_dev, vs, NULL);
    if (fs) vkDestroyShaderModule(s_dev, fs, NULL);
    if (pool) vkDestroyDescriptorPool(s_dev, pool, NULL);
    if (layout) vkDestroyPipelineLayout(s_dev, layout, NULL);
    if (set_layout) vkDestroyDescriptorSetLayout(s_dev, set_layout, NULL);
    if (sampler) vkDestroySampler(s_dev, sampler, NULL);
    nvk_buffer_free(&indices); nvk_buffer_free(&readback);
    return ok;
}
