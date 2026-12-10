// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

static void color_resolve_blit(struct nvn_gpu_cmd_s *c, nvn_gpu_view sv, nvn_gpu_view dv,
                               const VkImageBlit *region) {
    struct nvn_gpu_tex_s *s = sv->tex, *d = dv->tex;
    nvn_fmt_info sf, df;
    VkFormatProperties source_features, target_features;
    s2a_vk_format_properties(g.phys, s->sample_format, &source_features);
    s2a_vk_format_properties(g.phys, d->format, &target_features);
    if (s->image == d->image || !(s->usage & VK_IMAGE_USAGE_SAMPLED_BIT) ||
        !(source_features.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
        !(target_features.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ||
        !(g.dev->properties.limits.sampledImageColorSampleCounts & (VkSampleCountFlags)s->samples) ||
        !nvn_fmt_info_of(s->nvn_format, &sf) || !nvn_fmt_info_of(d->nvn_format, &df) ||
        sf.bw != 1 || sf.bh != 1 || sf.kind == NVN_FMT_UINT || sf.kind == NVN_FMT_SINT ||
        df.kind == NVN_FMT_UINT || df.kind == NVN_FMT_SINT ||
        !exact_color_view(d, d->nvn_format, d->format)) {
        set_sticky(c, NVN_GPU_E_UNSUPPORTED, "颜色 MSAA 拷贝需要浮点或归一化采样源和可渲染的单采样目标");
        return;
    }

    nvn_gpu_err err = {0};
    nvn_gpu_samp sampler = NULL;
    nvn_gpu_rc status = dtx_blit_sampler(0, &sampler, &err);
    if (!rc_is(status, NVN_GPU_OK)) {
        set_sticky(c, status.code, "颜色 MSAA 拷贝采样器：%s", err.why);
        return;
    }
    // 数组逐层取二维视图。拷贝按存储的颜色解释，不使用游戏设给着色器的 swizzle。
    view_t view = {.set_target = 1, .target = NVN_TEXTURE_TARGET_2D_MULTISAMPLE,
                   .set_levels = 1, .base_level = sv->base_level, .nlevels = 1,
                   .set_layers = 1, .min_layer = sv->base_layer, .nlayers = 1,
                   .set_swizzle = 1, .swz = {2, 3, 4, 5}};
    nvn_gpu_view source = NULL, target = NULL;
    status = nvn_gpu_view_create(s, &view, &source, &err);
    if (rc_is(status, NVN_GPU_OK)) {
        view.target = NVN_TEXTURE_TARGET_2D;
        view.base_level = dv->base_level;
        view.min_layer = dv->base_layer;
        status = nvn_gpu_view_create_color_attachment(d, &view, &target, &err);
    }
    if (!rc_is(status, NVN_GPU_OK)) {
        set_sticky(c, status.code, "颜色 MSAA 拷贝视图：%s", err.why);
        goto release;
    }

    const struct dtx_key key = {.cfmt = {d->nvn_format}, .samples = 1, .cmask = 15, .msaa_resolve = 1};
    const char *why = "";
    pthread_mutex_lock(&g_dtx_mu);
    const VkPipeline pipe = dtx_pipe_get(c, &key, NULL, &why);
    const VkPipelineLayout layout = g_dtx.msaa_layout;
    const VkDescriptorSetLayout dsl = g_dtx.dsl;
    pthread_mutex_unlock(&g_dtx_mu);
    if (!pipe) {
        set_sticky(c, NVN_GPU_E_UNSUPPORTED, "颜色 MSAA 拷贝管线：%s", why);
        goto release;
    }

    VkDescriptorSet set;
    if (!alloc_sets(c, &dsl, 1, &set, NULL, 0, 0)) {
        if (rc_is(c->sticky, NVN_GPU_OK)) set_sticky(c, NVN_GPU_E_OOM, "颜色 MSAA 拷贝描述符组分配失败");
        goto release;
    }
    cmd_ref(c, source, REF_VIEW);
    cmd_ref(c, sampler, REF_SAMP);
    if (!rc_is(c->sticky, NVN_GPU_OK)) goto release;
    const VkDescriptorImageInfo image = {sampler->sampler, source->view, VK_IMAGE_LAYOUT_GENERAL};
    const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &image};
    vkUpdateDescriptorSets(g.d, 1, &write, 0, NULL);

    const VkOffset3D *from = region->srcOffsets, *to = region->dstOffsets;
    const int32_t width = to[1].x - to[0].x, height = to[1].y - to[0].y;
    const VkViewport viewport = {(float)to[0].x, (float)to[0].y, (float)width, (float)height, 0, 1};
    const VkRect2D scissor = {{to[0].x, to[0].y}, {(uint32_t)width, (uint32_t)height}};
    const int32_t push[8] = {from[0].x, from[0].y, from[1].x, from[1].y, to[0].x, to[0].y, width, height};
    nvn_gpu_pass_desc pass = {.w = d->w >> dv->base_level, .h = d->h >> dv->base_level, .layers = 1, .ncolor = 1};
    if (!pass.w) pass.w = 1;
    if (!pass.h) pass.h = 1;
    pass.color[0] = (nvn_gpu_att){.view = target, .load = NVN_GPU_LOAD_LOAD, .store = NVN_GPU_STORE_STORE};
    full_barrier(c);
    image_barrier(c, s, VK_IMAGE_LAYOUT_GENERAL);
    nvn_gpu_pass_begin(c, &pass);
    if (rc_is(c->sticky, NVN_GPU_OK)) {
        pass_materialize(c);
        xfb_pause(c);
        vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
        vkCmdSetViewport(c->cb, 0, 1, &viewport);
        vkCmdSetScissor(c->cb, 0, 1, &scissor);
        vkCmdPushConstants(c->cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, push);
        vkCmdDraw(c->cb, 3, 1, 0, 0);
        nvn_gpu_pass_end(c);
        image_barrier(c, d, VK_IMAGE_LAYOUT_GENERAL);
        full_barrier(c);
        es_reset(c);
        memset(c->dsh_ok, 0, sizeof c->dsh_ok);
        c->desc_point = 0;
    }
release:
    nvn_gpu_view_release(target);
    nvn_gpu_view_release(source);
}
