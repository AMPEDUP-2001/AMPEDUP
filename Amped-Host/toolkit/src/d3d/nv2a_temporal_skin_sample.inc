/* Optional cache stage: preserve all proof readbacks while removing repeated
 * compute pipeline/descriptor/buffer creation. Upload slots are retired by the
 * renderer's real submit serial, even though proof mode currently waits sooner. */
typedef struct {
    struct nvk_buffer buffers[6];
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkDescriptorPool pool;
    VkShaderModule module;
    VkPipeline pipeline;
    VkDescriptorSet set;
    uint32_t program[NV2A_VSH_SLOTS][4], start, length;
    uint64_t uploaded[2];
} TemporalSkinGpu;
static uint64_t s_pose_bytes, s_pose_saved, s_pose_checked, s_pose_invalid;
static TemporalSkinGpu s_temporal_skin_gpu[2][16];
static uint64_t s_temporal_skin_retire[2];
static uint64_t s_temporal_skin_prepared[2] = {UINT64_MAX, UINT64_MAX};
static uint64_t s_temporal_skin_gpu_created, s_temporal_skin_gpu_hits;
static int temporal_skin_cache_on(void)
{
    static int checked, enabled;
    if (!checked) { checked = 1; enabled = getenv("AMPED_TEST_TEMPORAL_SKIN_CACHE") != NULL || temporal_fast_on(); }
    return enabled;
}
static void temporal_skin_gpu_release(TemporalSkinGpu *gpu)
{
    if (gpu->pipeline) vkDestroyPipeline(s_dev, gpu->pipeline, NULL);
    if (gpu->module) vkDestroyShaderModule(s_dev, gpu->module, NULL);
    if (gpu->pool) vkDestroyDescriptorPool(s_dev, gpu->pool, NULL);
    if (gpu->layout) vkDestroyPipelineLayout(s_dev, gpu->layout, NULL);
    if (gpu->set_layout) vkDestroyDescriptorSetLayout(s_dev, gpu->set_layout, NULL);
    for (unsigned i = 0; i < 6; ++i) nvk_buffer_free(&gpu->buffers[i]);
    memset(gpu, 0, sizeof *gpu);
}
static void temporal_skin_gpu_cleanup(int idle)
{
    if (!idle) return;
    for (unsigned slot = 0; slot < 2; ++slot)
        for (unsigned mesh = 0; mesh < 16; ++mesh)
            temporal_skin_gpu_release(&s_temporal_skin_gpu[slot][mesh]);
    if (s_temporal_skin_gpu_created || s_temporal_skin_gpu_hits)
        (fprintf)(stderr, "[TEMPORAL_SKIN_CACHE] created=%llu reused=%llu, released after device idle\n",
                  (unsigned long long)s_temporal_skin_gpu_created, (unsigned long long)s_temporal_skin_gpu_hits);
    s_temporal_skin_gpu_created = s_temporal_skin_gpu_hits = 0;
    if (s_pose_bytes)
        (fprintf)(stderr,"[POSE_REUSE] total=%llu saved=%llu checked=%llu invalid=%llu\n",
            (unsigned long long)s_pose_bytes,(unsigned long long)s_pose_saved,
            (unsigned long long)s_pose_checked,(unsigned long long)s_pose_invalid);
    s_pose_bytes=s_pose_saved=s_pose_checked=s_pose_invalid=0;
}

/* Bounded real current/previous skeletal evaluation. All owned snapshots are
 * uniquely matched before replay; ambiguous draws are never guessed. */
static int temporal_skin_evaluate(const TemporalSkinRecord *current,
                                  const TemporalSkinRecord *previous, int export_reference)
{
    NV2AVshProgram parsed;
    char source[65536];
    struct nvk_buffer local_buffers[6] = {0};
    TemporalSkinGpu *cache = NULL;
    unsigned cache_slot = (unsigned)(s_presents % 2);
    if (temporal_skin_cache_on()) {
        ptrdiff_t mesh = current - s_temporal_skin.current;
        if (mesh < 0 || mesh >= 16) return 0;
        if (s_temporal_skin_prepared[cache_slot] != s_presents) {
            if (s_temporal_skin_retire[cache_slot]
                && !serial_wait(s_temporal_skin_retire[cache_slot], NVK_WAIT_FRAME)) return 0;
            s_temporal_skin_prepared[cache_slot] = s_presents;
        }
        cache = &s_temporal_skin_gpu[cache_slot][mesh];
#ifdef AMPED_TEMPORAL_SDK
        nvk_temporal_sdk_set_cleanup(temporal_private_gpu_cleanup);
#endif
    }
    struct nvk_buffer *buffers = cache ? cache->buffers : local_buffers;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkShaderModule module = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    int ok = 0;
    const VkDeviceSize sizes[6] = {sizeof current->row.constants, sizeof current->viewport,
        sizeof previous->row.constants, (VkDeviceSize)current->vertex_count * 64 * sizeof(float),
        (VkDeviceSize)previous->vertex_count * 64 * sizeof(float),
        (VkDeviceSize)current->vertex_count * 16 * sizeof(float)};
    const void *inputs[5] = {current->row.constants, &current->viewport,
        previous->row.constants, current->vertices, previous->vertices};
    if (cache && cache->pipeline) {
        int compatible = cache->start == current->row.start && cache->length == current->length
            && !memcmp(&cache->program[cache->start][0], &current->program[current->row.start][0], (size_t)current->length * 16);
        for (unsigned i = 0; i < 6; ++i) compatible &= cache->buffers[i].size >= sizes[i];
        if (!compatible) temporal_skin_gpu_release(cache); /* slot retire was awaited above */
    }
    if (cache && cache->pipeline) {
        set_layout = cache->set_layout; layout = cache->layout; pool = cache->pool;
        module = cache->module; pipeline = cache->pipeline; set = cache->set;
        ++s_temporal_skin_gpu_hits;
    } else {
    d3d8_vsh_parse(&current->program[current->row.start][0], (int)current->length, &parsed);
    if (d3d8_vsh_generate_motion_glsl(&parsed, source, sizeof source) <= 0) return 0;
    VkDescriptorSetLayoutBinding bindings[6] = {0};
    VkDescriptorBufferInfo infos[6] = {0};
    VkWriteDescriptorSet writes[6] = {0};
    for (unsigned i = 0; i < 6; ++i) {
        VkBufferUsageFlags usage = i < 3 ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (i == 5) usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        /* Explicit autofocus numerical snapshot only; no extra copies in play. */
        const char *focus_capture=getenv("AMPED_TEST_RIDER_FOCUS");
        if(i==5 && focus_capture && !strcmp(focus_capture,"1") && getenv("AMPED_TEST_WORLD_FX_SNAPSHOT"))
            usage|=VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        int device_result = i == 5 && temporal_fast_on();
        if (!nvk_buffer_new(&buffers[i], sizes[i], usage,
                device_result ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                device_result ? 0 : VK_MEMORY_PROPERTY_HOST_CACHED_BIT) || (!device_result && !buffers[i].map)) goto done;
        bindings[i] = (VkDescriptorSetLayoutBinding){i, i < 3 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                    1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    }
    VkDescriptorSetLayoutCreateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 6, .pBindings = bindings};
    if (vkCreateDescriptorSetLayout(s_dev, &set_info, NULL, &set_layout) != VK_SUCCESS) goto done;
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_layout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    if (vkCreatePipelineLayout(s_dev, &layout_info, NULL, &layout) != VK_SUCCESS) goto done;
    VkDescriptorPoolSize pool_sizes[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3}};
    VkDescriptorPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = pool_sizes};
    if (vkCreateDescriptorPool(s_dev, &pool_info, NULL, &pool) != VK_SUCCESS) goto done;
    VkDescriptorSetAllocateInfo alloc_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
        .descriptorSetCount = 1, .pSetLayouts = &set_layout};
    if (vkAllocateDescriptorSets(s_dev, &alloc_info, &set) != VK_SUCCESS) goto done;
    module = module_from_glsl(NVK_STAGE_COMPUTE, source, "temporal rider poses");
    if (!module) goto done;
    VkComputePipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"}, .layout = layout};
    if (vkCreateComputePipelines(s_dev, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline) != VK_SUCCESS) goto done;
    for (unsigned i = 0; i < 6; ++i) {
        infos[i] = (VkDescriptorBufferInfo){buffers[i].buf, 0, sizes[i]};
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = set, .dstBinding = i, .descriptorCount = 1, .descriptorType = bindings[i].descriptorType,
            .pBufferInfo = &infos[i]};
    }
    vkUpdateDescriptorSets(s_dev, 6, writes, 0, NULL);
    if (cache) {
        cache->set_layout = set_layout; cache->layout = layout; cache->pool = pool;
        cache->module = module; cache->pipeline = pipeline; cache->set = set;
        cache->start = current->row.start; cache->length = current->length;
        memcpy(cache->program, current->program, sizeof cache->program);
        ++s_temporal_skin_gpu_created;
    }
    }
    for (unsigned i = 0; i < 5; ++i) {
        if (cache && i>=3) {
            const uint64_t revision=(i==3 ? current : previous)->store->revision;
            if (revision) s_pose_bytes+=sizes[i];
            if (revision && revision==cache->uploaded[i-3]) {
                static int verify=-1;
                if (verify<0) verify=preview_flag("AMPED_TEST_POSE_VERIFY");
                if (verify && (s_presents%61)==0) {
                    ++s_pose_checked;
                    if (memcmp(buffers[i].map,inputs[i],(size_t)sizes[i])) {
                        ++s_pose_invalid;
                        memcpy(buffers[i].map,inputs[i],(size_t)sizes[i]);
                        continue;
                    }
                }
                s_pose_saved+=sizes[i];
                continue;
            }
            cache->uploaded[i-3]=revision;
        }
        memcpy(buffers[i].map, inputs[i], (size_t)sizes[i]);
    }
    end_encoder(); ensure_cmd();
    if (!s_cmd) goto done;
    uint32_t count = current->vertex_count;
    vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(s_cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof count, &count);
    vkCmdDispatch(s_cmd, (count + 31) / 32, 1, 1);
    /* The GPU-resident producer records a vertex-read barrier and stamps the
     * upload-slot retire serial after its accepted submit. No CPU readback. */
    if (temporal_fast_on()) return 1;
    VkMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    vkCmdPipelineBarrier2(s_cmd, &dependency);
    VkDeviceSize saved[RING_N]; memcpy(saved, s_ring_pos, sizeof saved);
    uint64_t submit_errors = s_submit_errors;
    if (!flush(1, FL_READBACK) || s_failed || s_submit_errors != submit_errors) return 0;
    memcpy(s_ring_pos, saved, sizeof saved);
    if (getenv("AMPED_TEST_SKIN_RASTER") && !temporal_skin_raster(current, buffers[5].buf)) goto done;
    if (cache) s_temporal_skin_retire[cache_slot] = s_next_serial - 1;
    if (!export_reference) { ok = 1; goto done; }
    if (!scene_depth_file(".skin-motion-full.f32", buffers[5].map, (size_t)sizes[5])
        || !scene_depth_file(".skin-indices.u32", current->indices, (size_t)current->index_count * sizeof(uint32_t))) goto done;
    float selected_vertices[3][16];
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t index = current->row.vertex_ids[i] - current->first_vertex;
        if (index >= count) goto done;
        memcpy(selected_vertices[i], (const float *)buffers[5].map + (size_t)index * 16, sizeof selected_vertices[i]);
    }
    if (!scene_depth_file(".skin-motion.f32", selected_vertices, sizeof selected_vertices)) goto done;
    char json[2048];
    int n = snprintf(json, sizeof json, "{\"frame\":%u,\"previous_frame\":%u,\"shader\":\"%08X\",\"indices\":%u,\"vertices\":%u,\"gpu_indices\":%u,\"samples\":3,\"cpu_current\":[",
                     current->row.frame, previous->row.frame, current->row.shader, current->row.indices,
                     current->vertex_count, current->index_count);
    if (n < 0 || (size_t)n >= sizeof json) goto done;
    for (unsigned pass = 0; pass < 2; ++pass) {
        const float *values = pass ? &previous->row.projected[0][0] : &current->row.projected[0][0];
        for (unsigned i = 0; i < 12; ++i) {
            int wrote = snprintf(json + n, sizeof json - (size_t)n, "%s%.9g", i ? "," : "", values[i]);
            if (wrote < 0 || (size_t)wrote >= sizeof json - (size_t)n) goto done;
            n += wrote;
        }
        const char *tail = pass ? "]}\n" : "],\"cpu_previous\":[";
        size_t length = strlen(tail);
        if ((size_t)n + length >= sizeof json) goto done;
        memcpy(json + n, tail, length); n += (int)length;
    }
    ok = scene_depth_file(".skin-motion.json", json, (size_t)n);
    if (ok) (fprintf)(stderr, "[TEMPORAL_SKIN] frame=%llu shader=%08X indices=%u evaluated %u current/previous skinned vertices\n",
                      (unsigned long long)s_presents, current->row.shader, current->row.indices, count);
done:
    if (cache && cache->pipeline) return ok; /* owned until its retire serial/idle cleanup */
    if (pipeline) vkDestroyPipeline(s_dev, pipeline, NULL);
    if (module) vkDestroyShaderModule(s_dev, module, NULL);
    if (pool) vkDestroyDescriptorPool(s_dev, pool, NULL);
    if (layout) vkDestroyPipelineLayout(s_dev, layout, NULL);
    if (set_layout) vkDestroyDescriptorSetLayout(s_dev, set_layout, NULL);
    for (unsigned i = 0; i < 6; ++i) nvk_buffer_free(&buffers[i]);
    return ok;
}

static unsigned temporal_skin_match_all(const TemporalSkinRecord **now, const TemporalSkinRecord **old)
{
    unsigned count = 0;
    if (!s_temporal_skin.have || s_temporal_skin.frame != s_presents
        || !s_temporal_skin.previous_count || s_temporal_skin.overflow || s_temporal_skin.previous_overflow) return 0;
    for (unsigned i = 0; i < s_temporal_skin.count; ++i) {
        const TemporalSkinRecord *candidate = &s_temporal_skin.current[i];
        unsigned matches = 0, duplicates = 0, selected = 0;
        for (unsigned j = 0; j < s_temporal_skin.previous_count; ++j)
            if (temporal_skin_same(&candidate->row, &s_temporal_skin.previous[j].row)) { ++matches; selected = j; }
        for (unsigned j = 0; j < s_temporal_skin.count; ++j)
            if (temporal_skin_same(&candidate->row, &s_temporal_skin.current[j].row)) ++duplicates;
        if (matches != 1 || duplicates != 1) continue;
        const TemporalSkinRecord *previous = &s_temporal_skin.previous[selected];
        if (candidate->first_vertex != previous->first_vertex || candidate->vertex_count != previous->vertex_count
            || candidate->length != previous->length
            || memcmp(&candidate->program[candidate->row.start][0], &previous->program[previous->row.start][0], (size_t)candidate->length * 16)
            || candidate->index_count != previous->index_count || candidate->topology != previous->topology
            || memcmp(candidate->indices, previous->indices, (size_t)candidate->index_count * sizeof(uint32_t))) continue;
        now[count] = candidate; old[count] = previous;
        ++count;
    }
    return count;
}

static int temporal_skin_sample(void)
{
    const TemporalSkinRecord *now[16], *old[16];
    unsigned largest = 0;
    if (!s_temporal_skin.have || s_temporal_skin.frame != s_presents
        || !s_temporal_skin.previous_count) return 1;
    unsigned count = temporal_skin_match_all(now, old);
    for (unsigned i = 1; i < count; ++i)
        if (now[i]->row.indices > now[largest]->row.indices) largest = i;
    if (!count) {
        (fprintf)(stderr, "[TEMPORAL_SKIN] no unambiguous consecutive rider draw\n");
        return 0;
    }
    if (getenv("AMPED_TEST_SKIN_ALL")) {
        for (unsigned i = 0; i < count; ++i)
            if (i != largest && !temporal_skin_evaluate(now[i], old[i], 0)) return 0;
    }
    if (!temporal_skin_evaluate(now[largest], old[largest], 1)) return 0;
    (fprintf)(stderr, "[TEMPORAL_SKIN] matched=%u current=%u previous=%u all=%d\n",
              count, s_temporal_skin.count, s_temporal_skin.previous_count, getenv("AMPED_TEST_SKIN_ALL") != NULL);
    return 1;
}
