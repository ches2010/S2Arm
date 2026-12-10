// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

static void run_t2t_msaa(struct s2a_vk_device *device, const char *dir) {
    enum { W = 8, H = 6, PIXELS = W * H, BYTES = PIXELS * 4 };
    static const uint8_t outside[] = {9, 17, 25, 33}, other[] = {41, 49, 57, 65};
    static const struct {
        const char *name;
        uint32_t flags;
        int width, height, convert, native;
    } cases[] = {
        {"native-resolve", 0, W, H, 0, 1},
        {"scale", 0, 5, 4, 0, 0},
        {"mirror-x", NVN_COPY_FLAGS_MIRROR_X_BIT, 3, 2, 0, 0},
        {"mirror-y", NVN_COPY_FLAGS_MIRROR_Y_BIT, 3, 2, 0, 0},
        {"scale-mirror-xy", NVN_COPY_FLAGS_MIRROR_X_BIT | NVN_COPY_FLAGS_MIRROR_Y_BIT |
                            NVN_COPY_FLAGS_LINEAR_FILTER_BIT, 5, 4, 0, 0},
        {"convert", 0, 3, 2, 1, 0},
    };
    nvn_gpu_open_desc open = {.host_device = device, .app_label = "t2t-msaa"};
    GPU(nvn_gpu_open(&open, &err));
    REQUIRE(device->core_features.sampleRateShading);

    nvn_gpu_shader vs = shader(dir, "depth_state.vert", NVN_GPU_SH_VS, NULL);
    nvn_gpu_shader fs = shader(dir, "t2t_msaa_seed.frag", NVN_GPU_SH_FS, NULL);
    nvn_gpu_pipe_desc pd = {.samples = 4, .prim = NVN_DRAW_PRIMITIVE_TRIANGLES,
                            .origin_ll = 1, .cfmt = {NVN_FORMAT_RGBA8}};
    pd.poly.mode = NVN_POLYGON_MODE_FILL;
    pd.color.logic_op = 3;
    pd.chmask.mask = 15;
    pd.st[NVN_GPU_SH_VS].sh = vs;
    pd.st[NVN_GPU_SH_FS].sh = fs;
    nvn_gpu_pipe pipe = NULL;
    GPU(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err));
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);

    nvn_gpu_tex_desc td = {.d = {.target = NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY,
                                 .format = NVN_FORMAT_RGBA8, .width = W, .height = H,
                                 .depth = 3, .levels = 1, .samples = 4},
                           .usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED};
    tex_t source = {.d = td.d, .serial = 100};
    GPU(nvn_gpu_tex_create(&td, &mirror_images[0], &err));
    nvn_gpu_tex_info info = {0};
    nvn_gpu_tex_info_get(mirror_images[0], &info);
    REQUIRE(info.samples == 4 && info.layers == 3);
    view_t rendered = {.set_levels = 1, .nlevels = 1, .set_layers = 1, .min_layer = 2, .nlayers = 1,
                       .set_target = 1, .target = NVN_TEXTURE_TARGET_2D_MULTISAMPLE};
    nvn_gpu_view source_view = NULL;
    GPU(nvn_gpu_view_create(mirror_images[0], &rendered, &source_view, &err));
    nvn_gpu_cmd fill = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &fill, &err));
    nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
    pass.color[0] = (nvn_gpu_att){.view = source_view, .load = NVN_GPU_LOAD_CLEAR,
                                  .store = NVN_GPU_STORE_STORE};
    nvn_gpu_pass_begin(fill, &pass);
    nvn_gpu_set_pipe(fill, pipe);
    nvn_gpu_dyn dyn = {.origin_ll = 1, .nvp = 1, .has_sc = 1};
    dyn.vp[0][2] = W; dyn.vp[0][3] = H; dyn.vp[0][5] = 1;
    dyn.sc[2] = W; dyn.sc[3] = H;
    nvn_gpu_set_dyn(fill, &dyn);
    const nvn_gpu_draw_args draw = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    nvn_gpu_draw(fill, &draw);
    nvn_gpu_pass_end(fill);
    GPU(nvn_gpu_cmd_commit(fill, 1, done, NULL, &err));
    GPU(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &err));

    unsigned bad = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const unsigned level = cases[i].native ? 0 : 1;
        td.d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D_ARRAY,
                             .format = cases[i].convert ? NVN_FORMAT_BGRA8 : NVN_FORMAT_RGBA8,
                             .width = W << level, .height = H << level, .depth = 2,
                             .levels = level + 1, .samples = 1};
        tex_t destination = {.d = td.d, .serial = 101 + i};
        mirror_objects[0] = &source;
        mirror_objects[1] = &destination;
        mirror_view_count = 0;
        GPU(nvn_gpu_tex_create(&td, &mirror_images[1], &err));

        uint8_t seed[BYTES], spare[BYTES];
        for (unsigned j = 0; j < PIXELS; j++) {
            memcpy(seed + 4 * j, outside, 4);
            memcpy(spare + 4 * j, other, 4);
        }
        nvn_gpu_buf output = buffer(2 * BYTES, NULL);
        nvn_gpu_cmd cmd = NULL;
        GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
        NVNcopyRegion full = {0, 0, 0, W, H, 1};
        nvn_gpu_tex_upload(cmd, mirror_images[1], level, 1, &full, seed, W * 4, BYTES);
        nvn_gpu_tex_upload(cmd, mirror_images[1], level, 0, &full, spare, W * 4, BYTES);
        p_copy_t2t op = {.src = &source, .dst = &destination, .has_sv = 1, .has_dv = 1,
                         .sv = {.set_levels = 1, .nlevels = 1,
                                .set_layers = 1, .min_layer = 1, .nlayers = 2},
                         .dv = {.set_levels = 1, .base_level = level, .nlevels = 1,
                                .set_layers = 1, .nlayers = 2},
                         .sr = {1, 1, 1, 3, 2, 1}, .dr = {2, 1, 1, cases[i].width, cases[i].height, 1},
                         .flags = cases[i].flags};
        nvn_unimpl_reset();
        if (cases[i].native) {
            op.sv.min_layer = 2;
            op.dv.min_layer = 1;
            op.sr = op.dr = full;
            op.flags = DM_COPY_RESOLVE;
        }
        rp_op_copy_t2t(cmd, &op, &op);
        const unsigned rejected = nvn_unimpl_kinds();
        nvn_gpu_copy_tex_buf(cmd, mirror_images[1], level, 1, &full, output, 0, W * 4, BYTES);
        nvn_gpu_copy_tex_buf(cmd, mirror_images[1], level, 0, &full, output, BYTES, W * 4, BYTES);
        nvn_gpu_rc result = nvn_gpu_cmd_commit(cmd, 2 + i, done, NULL, &err);
        unsigned wrong = 0, spare_wrong = 0;
        if (result.code == NVN_GPU_OK) {
            GPU(nvn_gpu_fence_wait(2 + i, S2A_TEST_FENCE_NS, &err));
            const uint8_t *pixels = nvn_gpu_buf_cpu(output);
            REQUIRE(pixels);
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
                uint8_t expected[4];
                memcpy(expected, outside, 4);
                if (x >= op.dr.xoffset && x < op.dr.xoffset + op.dr.width &&
                    y >= op.dr.yoffset && y < op.dr.yoffset + op.dr.height) {
                    int nx = 2 * (x - op.dr.xoffset) + 1, ny = 2 * (y - op.dr.yoffset) + 1;
                    if (op.flags & NVN_COPY_FLAGS_MIRROR_X_BIT) nx = 2 * op.dr.width - nx;
                    if (op.flags & NVN_COPY_FLAGS_MIRROR_Y_BIT) ny = 2 * op.dr.height - ny;
                    const int sx = op.sr.xoffset + nx * op.sr.width / (2 * op.dr.width);
                    const int sy = op.sr.yoffset + ny * op.sr.height / (2 * op.dr.height);
                    // Each channel's four sample terms are an arithmetic progression.
                    uint8_t r = 32 + 11 * sx, g = 36 + 13 * sy, b = 28 + 3 * sx + 5 * sy;
                    expected[0] = cases[i].convert ? b : r;
                    expected[1] = g;
                    expected[2] = cases[i].convert ? r : b;
                    expected[3] = 230;
                }
                const unsigned offset = 4 * (y * W + x);
                wrong += memcmp(pixels + offset, expected, 4) != 0;
                spare_wrong += memcmp(pixels + BYTES + offset, other, 4) != 0;
            }
        }
        printf("t2t-msaa %s rc=%d unimplemented=%u wrong-pixels=%u spare-layer=%u\n",
               cases[i].name, result.code, rejected, wrong, spare_wrong);
        bad += result.code != NVN_GPU_OK || rejected || wrong || spare_wrong;
        for (unsigned j = 0; j < mirror_view_count; j++) nvn_gpu_view_release(mirror_views[j]);
        nvn_gpu_tex_release(mirror_images[1]);
        nvn_gpu_buf_release(output, NULL, NULL);
    }

    nvn_gpu_view_release(source_view);
    nvn_gpu_tex_release(mirror_images[0]);
    printf("t2t-msaa cases=%zu failed=%u\n", sizeof cases / sizeof cases[0], bad);
    const uint64_t dq = nvn_vk_dbg_dq_recs();
    REQUIRE(getenv("S2A_REPLAY_INDIRECT_DQ") ? dq > 0 : dq == 0);
    printf("t2t-msaa DQ records=%llu\n", (unsigned long long)dq);
    GPU(nvn_gpu_close(5000000000ull, &err));

    // A sticky recording failure makes the submission timeline terminal.
    unsigned refused = 0, legacy_refused = 0;
    for (unsigned kind = 0; kind < 3; kind++) {
        // 有采样用途的旧 blit 也要维持同尺寸契约。
        const int legacy = kind == 2;
        GPU(nvn_gpu_open(&open, &err));
        nvn_gpu_tex images[2] = {0};
        nvn_gpu_view views[2] = {0};
        td.d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D_MULTISAMPLE, .format = NVN_FORMAT_RGBA8,
                             .width = W, .height = H, .depth = 1, .levels = 1, .samples = 4};
        td.usage = NVN_GPU_TEX_RENDER | (kind ? NVN_GPU_TEX_SAMPLED : 0);
        GPU(nvn_gpu_tex_create(&td, &images[0], &err));
        td.d.target = NVN_TEXTURE_TARGET_2D;
        td.d.samples = 1;
        td.usage = kind == 1 ? NVN_GPU_TEX_SAMPLED : NVN_GPU_TEX_RENDER;
        GPU(nvn_gpu_tex_create(&td, &images[1], &err));
        for (unsigned i = 0; i < 2; i++) GPU(nvn_gpu_view_create(images[i], NULL, &views[i], &err));
        nvn_gpu_cmd cmd = NULL;
        GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
        const NVNcopyRegion from = {0, 0, 0, W, H, 1}, to = {0, 0, 0, W / 2, H / 2, 1};
        if (legacy)
            nvn_gpu_blit(cmd, views[0], &from, views[1], &to, 0);
        else
            REQUIRE(!nvn_gpu_blit_msaa_color(cmd, views[0], &from, views[1], &to));
        nvn_gpu_rc result = nvn_gpu_cmd_commit(cmd, 1, done, NULL, &err);
        if (legacy)
            legacy_refused = result.code == NVN_GPU_E_ARG && strstr(err.why, "尺寸不相同") != NULL;
        else
            refused += result.code == NVN_GPU_E_UNSUPPORTED && strstr(err.why, "颜色 MSAA 拷贝") != NULL;
        for (unsigned i = 0; i < 2; i++) {
            nvn_gpu_view_release(views[i]);
            nvn_gpu_tex_release(images[i]);
        }
        GPU(nvn_gpu_close(5000000000ull, &err));
    }
    printf("t2t-msaa unsupported usages=%u/2 legacy blit refusal=%u/1\n", refused, legacy_refused);
    failures += bad + (2 - refused) + (1 - legacy_refused);
}
