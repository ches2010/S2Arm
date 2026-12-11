// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// BC1 源块与 ASTC 目标块均按块行紧排。计算输出先进段内缓冲，由传输命令写入压缩图像。

static void bc1_astc_close(void) {
    if (g_bc1_astc.pipe) vkDestroyPipeline(g.d, g_bc1_astc.pipe, NULL);
    if (g_bc1_astc.layout) vkDestroyPipelineLayout(g.d, g_bc1_astc.layout, NULL);
    if (g_bc1_astc.dsl) vkDestroyDescriptorSetLayout(g.d, g_bc1_astc.dsl, NULL);
    memset(&g_bc1_astc, 0, sizeof g_bc1_astc);
}

static int bc1_astc_open(void) {
    const VkDescriptorSetLayoutBinding bindings[] = {
        { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
    };
    const VkDescriptorSetLayoutCreateInfo di = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings,
    };
    VkShaderModule shader = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(g.d, &di, NULL, &g_bc1_astc.dsl) != VK_SUCCESS) goto fail;
    const VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t) };
    const VkPipelineLayoutCreateInfo li = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &g_bc1_astc.dsl,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
    };
    if (vkCreatePipelineLayout(g.d, &li, NULL, &g_bc1_astc.layout) != VK_SUCCESS) goto fail;
    const VkShaderModuleCreateInfo mi = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof nvk_bc1_astc_spv, .pCode = nvk_bc1_astc_spv,
    };
    if (vkCreateShaderModule(g.d, &mi, NULL, &shader) != VK_SUCCESS) goto fail;
    const VkComputePipelineCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = g_bc1_astc.layout,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main" },
    };
    VkResult result = plc_create_aux_compute(&pi, &g_bc1_astc.pipe);
    vkDestroyShaderModule(g.d, shader, NULL);
    if (result == VK_SUCCESS) return 1;
fail:
    bc1_astc_close();
    return 0;
}

static int bc1_astc_can_encode(uint64_t blocks) {
    const VkPhysicalDeviceLimits *limits = &g.dev->properties.limits;
    return blocks && blocks <= UINT32_MAX &&
        16 + blocks * 16 <= limits->maxStorageBufferRange &&
        (blocks + 63) / 64 <= limits->maxComputeWorkGroupCount[0] &&
        limits->minStorageBufferOffsetAlignment <= UINT32_MAX;
}

static int bc1_astc_storage(uint32_t nvn_format, const nvn_gpu_tex_desc *d, VkImageType type,
                            uint32_t layers, VkImageCreateFlags flags, VkFormat *format) {
    if (!(d->usage & NVN_GPU_TEX_BC1_OPAQUE) ||
        !(d->usage & NVN_GPU_TEX_SAMPLED) || (d->usage & (NVN_GPU_TEX_RENDER | NVN_GPU_TEX_STORAGE)) ||
        (nvn_format != NVN_FORMAT_RGBA_DXT1 && nvn_format != NVN_FORMAT_RGBA_DXT1_SRGB) ||
        type != VK_IMAGE_TYPE_2D || d->d.samples > 1 ||
        !bc1_astc_supported(&g.dev->core_features)) return 0;
    if (!d->d.width || !d->d.height || !bc1_astc_can_encode(((uint64_t)d->d.width + 3) / 4 * (((uint64_t)d->d.height + 3) / 4))) return 0;
    const VkFormat astc = nvn_format == NVN_FORMAT_RGBA_DXT1_SRGB ? VK_FORMAT_ASTC_4x4_SRGB_BLOCK : VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (d->usage & NVN_GPU_TEX_VIEW_FMT) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkImageFormatProperties props;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g.phys, astc, &fp);
    const VkFormatFeatureFlags required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((fp.optimalTilingFeatures & required) != required ||
        vkGetPhysicalDeviceImageFormatProperties(g.phys, astc, type, VK_IMAGE_TILING_OPTIMAL, usage, flags, &props) != VK_SUCCESS ||
        (uint32_t)d->d.width > props.maxExtent.width || (uint32_t)d->d.height > props.maxExtent.height ||
        (uint32_t)d->d.levels > props.maxMipLevels || layers > props.maxArrayLayers) return 0;
    pthread_mutex_lock(&g_submit_mu);
    int ready = g_bc1_astc.pipe || bc1_astc_open();
    pthread_mutex_unlock(&g_submit_mu);
    if (!ready) {
        nvn_plat_log(NVN_PLAT_LOG_RED, "tex", "BC1 ASTC 计算管线创建失败，BC1 使用原 RGBA8 解码");
        return 0;
    }
    *format = astc;
    return 1;
}

static int bc1_astc_image(const struct nvn_gpu_tex_s *t) {
    return t->bc_decoded && (t->format == VK_FORMAT_ASTC_4x4_UNORM_BLOCK || t->format == VK_FORMAT_ASTC_4x4_SRGB_BLOCK);
}

// GPU 编码器也标记这同一条件，供离线对拍。
static int bc1_astc_block_opaque(uint32_t endpoints, uint32_t selectors) {
    return (endpoints & 0xffffu) > (endpoints >> 16) ||
           !((selectors & (selectors >> 1)) & 0x55555555u);
}

static int bc1_astc_opaque(const void *source, uint64_t bytes) {
    const uint8_t *data = source;
    for (uint64_t at = 0; at < bytes; at += 8) {
        uint32_t block[2];
        memcpy(block, data + at, sizeof block);
        if (!bc1_astc_block_opaque(block[0], block[1])) return 0;
    }
    return 1;
}

// 从源抓一次块，核准同一份字节后写暂存。Mali 的映射暂存可能无 CPU 缓存，写后再读代价很高。
static int bc_pack_slice(uint8_t *dst, const uint8_t *src, uint64_t packed_row,
                         uint64_t rows, uint64_t row_bytes, int verify_opaque) {
    if (!verify_opaque) {
        for (uint64_t y = 0; y < rows; y++)
            memcpy(dst + y * packed_row, src + y * row_bytes, (size_t)packed_row);
        return 1;
    }
    for (uint64_t y = 0; y < rows; y++) {
        const uint8_t *row = src + y * row_bytes;
        uint8_t *packed = dst + y * packed_row;
        for (uint64_t at = 0; at < packed_row; at += 8) {
            uint32_t block[2];
            memcpy(block, row + at, sizeof block);
            if (!bc1_astc_block_opaque(block[0], block[1])) return 0;
            memcpy(packed + at, block, sizeof block);
        }
    }
    return 1;
}

static uint32_t bc1_astc_alignment(void) {
    uint32_t align = (uint32_t)g.dev->properties.limits.minStorageBufferOffsetAlignment;
    return align < 16 ? 16 : align;
}

// 段完成后归还最大的块。扩容过程中，老命令仍可引用小块。
static void bc1_astc_scratch_retire(struct nvn_gpu_cmd_s *c) {
    struct bc1_astc_scratch *head = c->bc1_astc_scratch;
    struct bc1_astc_scratch *discard = head->next;
    pthread_mutex_lock(&g_mu);
    if (!g.bc1_astc_spare || g.bc1_astc_spare->buf->bytes < head->buf->bytes) {
        if (g.bc1_astc_spare) {
            g.bc1_astc_spare->next = discard;
            discard = g.bc1_astc_spare;
        }
        head->next = NULL;
        g.bc1_astc_spare = head;
    } else {
        discard = head;
    }
    pthread_mutex_unlock(&g_mu);
    while (discard) {
        struct bc1_astc_scratch *next = discard->next;
        nvn_gpu_buf_release(discard->buf, NULL, NULL);
        free(discard);
        discard = next;
    }
}

static struct bc1_astc_scratch *bc1_astc_scratch_take(struct nvn_gpu_cmd_s *c, uint64_t bytes) {
    pthread_mutex_lock(&g_mu);
    struct bc1_astc_scratch *slot = g.bc1_astc_spare;
    if (slot && slot->buf->bytes >= bytes) g.bc1_astc_spare = NULL;
    else slot = NULL;
    pthread_mutex_unlock(&g_mu);
    if (!slot) {
        slot = malloc(sizeof *slot);
        if (!slot) return NULL;
        uint64_t cap = VK_ARENA_MIN;
        while (cap < bytes) cap *= 2;   // 每段扩容留下的总容量小于最后一块的两倍
        nvn_gpu_err err = {0};
        if (!rc_is(buf_create_impl(cap, NVN_GPU_MEM_DEVICE, NULL, BUF_ASTC_SCRATCH, &slot->buf, &err), NVN_GPU_OK)) {
            free(slot);
            return NULL;
        }
    }
    slot->next = c->bc1_astc_scratch;
    c->bc1_astc_scratch = slot;
    return slot;
}

static void bc1_astc_scratch_prepare(struct nvn_gpu_cmd_s *c, VkBuffer buffer, uint64_t bytes, int reuse) {
    VkBufferMemoryBarrier header = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer, .offset = 0, .size = 16,
    };
    if (reuse) {
        header.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        header.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &header, 0, NULL);
        // 上一次拷贝读完输出块，再让编码器覆盖本次的块区间。
        VkBufferMemoryBarrier payload = header;
        payload.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        payload.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        payload.offset = 16;
        payload.size = bytes - 16;
        vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, NULL, 1, &payload, 0, NULL);
    }
    vkCmdFillBuffer(c->cb, buffer, 0, 16, 0);
    header.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    header.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, NULL, 1, &header, 0, NULL);
}

// 源来自已拷入本段且不会再动的 BC 块。仅在该快照被证明不透明后准入采样存储。
static int bc1_astc_encode(struct nvn_gpu_cmd_s *c, struct nvn_gpu_tex_s *t, VkBuffer src, uint64_t offset,
                           uint64_t blocks, uint32_t level, uint32_t layer, VkOffset3D off, VkExtent3D ext) {
    if (!bc1_astc_can_encode(blocks)) {
        set_sticky(c, NVN_GPU_E_OOM, "BC1 ASTC 编码超出设备范围");
        return 0;
    }
    const uint64_t bytes = 16 + blocks * 16;
    nvn_gpu_slice output = {0};
    int reuse = 0;
    if (g.bc1_astc_scratch_on && bytes <= TEX_STG_MAX) {
        struct bc1_astc_scratch *slot = c->bc1_astc_scratch;
        reuse = slot && slot->buf->bytes >= bytes;
        if (!reuse) slot = bc1_astc_scratch_take(c, bytes);
        if (slot) output.buf = slot->buf;
    }
    if (!output.buf) {
        nvn_gpu_err err = {0};
        if (!rc_is(nvn_gpu_arena_alloc(c, bytes, bc1_astc_alignment(), &output, &err), NVN_GPU_OK)) {
            set_sticky(c, NVN_GPU_E_OOM, "BC1 ASTC 输出暂存不可用：%s", err.why);
            return 0;
        }
        memset(output.cpu, 0, 16);
    }
    VkDescriptorSet set;
    if (!alloc_sets(c, &g_bc1_astc.dsl, 1, &set, NULL, 0, 0)) {
        set_sticky(c, NVN_GPU_E_OOM, "BC1 ASTC 描述符集分配失败");
        return 0;
    }
    const VkDescriptorBufferInfo buffers[] = {
        {src, offset, blocks * 8}, {output.buf->buffer, output.off, bytes},
    };
    const VkWriteDescriptorSet writes[] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffers[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffers[1] },
    };
    vkUpdateDescriptorSets(g.d, 2, writes, 0, NULL);
    if (!output.cpu) bc1_astc_scratch_prepare(c, output.buf->buffer, bytes, reuse);
    const uint32_t count = (uint32_t)blocks;
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_bc1_astc.pipe);
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_bc1_astc.layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(c->cb, g_bc1_astc.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof count, &count);
    int time_query = bc_time_begin(c, BC_TIME_ASTC, t->nvn_format, blocks);
    vkCmdDispatch(c->cb, (count + 63) / 64, 1, 1);
    bc_time_end(c, time_query);
    const VkBufferMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = output.buf->buffer, .offset = output.off + 16, .size = blocks * 16,
    };
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 1, &barrier, 0, NULL);
    image_barrier(c, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkBufferImageCopy copy = {
        .bufferOffset = output.off + 16, .imageOffset = off, .imageExtent = ext,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1},
    };
    vkCmdCopyBufferToImage(c->cb, output.buf->buffer, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    image_barrier(c, t, VK_IMAGE_LAYOUT_GENERAL);
    es_reset(c);
    c->desc_layout = VK_NULL_HANDLE;
    c->desc_dirty = 0xfu;
    cmd_ref(c, t, REF_TEX);
    return 1;
}
