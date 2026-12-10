// SPDX-License-Identifier: Apache-2.0
// 检查 Vulkan 命令参数和不可送给驱动的错误输入。真实录制和读回由 C208 覆盖。
#include S2A_BIND_BACKEND

static struct nvn_gpu_cmd_s cmd;
static struct nvn_gpu_pipe_s graphics_pipe;
static nvn_gpu_layout_ent vs[2], fs[2], gs[1];
static int16_t vs_dyn[2], fs_dyn[2];
static struct nvn_gpu_view_s texel_view;
static struct reflected_binding texel_ref[2];
static struct {
    unsigned binds, writes, allocs, count, no, first;
    VkPipelineBindPoint point;
    VkPipelineLayout layout;
    VkDescriptorSet sets[4];
    uint32_t offs[32];
} calls;
static unsigned failures;

#define HANDLE(type, id) ((type)(uintptr_t)(id))
#define CHECK(test, label) do { if (!(test)) { puts("FAIL: " label); failures++; } } while (0)

int nvn_plat_flag(const char *name, int dflt) {
    return strcmp(name, "nvk_desc_memo") ? dflt : 0;
}
void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)level; (void)cls; (void)text;
}

static VKAPI_ATTR void VKAPI_CALL record_bind(VkCommandBuffer cb, VkPipelineBindPoint point,
        VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet *sets,
        uint32_t no, const uint32_t *offs) {
    (void)cb;
    calls.binds++; calls.point = point; calls.layout = layout;
    calls.first = first; calls.count = count; calls.no = no;
    if (count <= 4) memcpy(calls.sets, sets, count * sizeof *sets);
    if (no && no <= 32) memcpy(calls.offs, offs, no * sizeof *offs);
}

static VKAPI_ATTR void VKAPI_CALL record_write(VkDevice dev, uint32_t count,
        const VkWriteDescriptorSet *writes, uint32_t nc, const VkCopyDescriptorSet *copies) {
    (void)dev; (void)writes; (void)nc; (void)copies;
    calls.writes += count;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateDescriptorSets(VkDevice dev,
        const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *sets) {
    (void)dev;
    for (unsigned i = 0; i < ai->descriptorSetCount; i++)
        sets[i] = HANDLE(VkDescriptorSet, 40 + ++calls.allocs);
    return VK_SUCCESS;
}

static void init(void) {
    memset(&cmd, 0, sizeof cmd);
    memset(&graphics_pipe, 0, sizeof graphics_pipe);
    memset(&calls, 0, sizeof calls);
    cmd.sticky = rc(NVN_GPU_OK);
    cmd.desc_layout = graphics_pipe.layout = HANDLE(VkPipelineLayout, 1);
    cmd.desc_point = 1;
    cmd.dpool = HANDLE(VkDescriptorPool, 2);
    graphics_pipe.texel_binds = -1;
    graphics_pipe.nset = 3;
    graphics_pipe.dyn_all = 3;
    graphics_pipe.ndyn[0] = 2;
    graphics_pipe.ndyn[2] = 1;
    for (unsigned i = 0; i < graphics_pipe.nset; i++) cmd.desc_sets[i] = HANDLE(VkDescriptorSet, 10 + i);

    vs[0] = (nvn_gpu_layout_ent){.set = 2, .cls = NVN_GPU_RES_UBO};
    vs[1] = (nvn_gpu_layout_ent){.set = 1, .cls = NVN_GPU_RES_TEX};
    fs[0] = (nvn_gpu_layout_ent){.set = 0, .cls = NVN_GPU_RES_UBO, .count = 2};
    fs[1] = (nvn_gpu_layout_ent){.set = 1, .cls = NVN_GPU_RES_SAMP};
    gs[0] = (nvn_gpu_layout_ent){.set = 1, .cls = NVN_GPU_RES_IMAGE};
    vs_dyn[0] = fs_dyn[0] = 0;
    vs_dyn[1] = fs_dyn[1] = -1;
    graphics_pipe.stage_ents[NVN_GPU_SH_VS] = vs;
    graphics_pipe.stage_ents[NVN_GPU_SH_FS] = fs;
    graphics_pipe.stage_ents[NVN_GPU_SH_GS] = gs;
    graphics_pipe.stage_nent[NVN_GPU_SH_VS] = graphics_pipe.stage_nent[NVN_GPU_SH_FS] = 2;
    graphics_pipe.stage_nent[NVN_GPU_SH_GS] = 1;
    graphics_pipe.stage_dyn[NVN_GPU_SH_VS] = vs_dyn;
    graphics_pipe.stage_dyn[NVN_GPU_SH_FS] = fs_dyn;
    cmd.nbinds[NVN_GPU_SH_VS] = cmd.nbinds[NVN_GPU_SH_FS] = 2;
    cmd.nbinds[NVN_GPU_SH_GS] = 1;
    cmd.binds[NVN_GPU_SH_VS][0].b = (nvn_gpu_binding){.cls = NVN_GPU_RES_UBO, .u.b = {.off = 0x100000300ull, .len = 16}};
    cmd.binds[NVN_GPU_SH_VS][1].b = (nvn_gpu_binding){.ent = 1, .cls = NVN_GPU_RES_TEX};
    cmd.binds[NVN_GPU_SH_FS][0].b = (nvn_gpu_binding){.cls = NVN_GPU_RES_UBO, .elem = 1, .u.b = {.off = 0x500, .len = 16}};
    cmd.binds[NVN_GPU_SH_FS][1].b = (nvn_gpu_binding){.ent = 1, .cls = NVN_GPU_RES_SAMP};
    cmd.binds[NVN_GPU_SH_GS][0].b = (nvn_gpu_binding){.cls = NVN_GPU_RES_IMAGE};
    cmd.dyn_off[0][0] = 0x100;
    cmd.dyn_dirty = 1;
}

int main(void) {
    r_vkCmdBindDescriptorSets = record_bind;
    r_vkUpdateDescriptorSets = record_write;
    g.caps.max_ubo_range = 65536;

    init();
    g_draw_tm = 1;
    CHECK(bind_descriptor_groups(&cmd, &graphics_pipe, 0), "dynamic-only succeeds");
    CHECK(g_dyn_rebind == 1 && !g_desc_sets && !g_desc_nw, "diagnostics count only the rebind");
    g_draw_tm = 0;
    const uint32_t want[] = {0x100, 0x500, 0x300};
    CHECK(calls.binds == 1 && calls.no == 3 && memcmp(calls.offs, want, sizeof want) == 0, "offset order and low bits");
    CHECK(calls.first == 0 && calls.count == 3 && calls.point == VK_PIPELINE_BIND_POINT_GRAPHICS
            && calls.sets[1] == HANDLE(VkDescriptorSet, 11), "all sets including non-dynamic set are rebound unchanged");
    CHECK(!cmd.dyn_dirty && !cmd.desc_dirty && !calls.writes && !calls.allocs, "rebind clears dirty and skips writes");
    struct nvn_gpu_pipe_s compatible = graphics_pipe;
    CHECK(bind_descriptor_groups(&cmd, &compatible, 0) && calls.binds == 1, "compatible layout with no changes skips rebind");
    cmd.binds[NVN_GPU_SH_FS][0].b.u.b.off = 0x700;
    cmd.dyn_dirty = 1;
    CHECK(bind_descriptor_groups(&cmd, &compatible, 0) && calls.binds == 2
            && calls.offs[1] == 0x700 && !calls.writes && !calls.allocs, "compatible layout reuses sets with changed offsets");

    init();
    graphics_pipe.layout = HANDLE(VkPipelineLayout, 30);
    // 类型有效的冷路径绑定；IMAGE 的空视图只用于前面的不写路径。
    cmd.nbinds[NVN_GPU_SH_GS] = 0;
    CHECK(bind_descriptor_groups(&cmd, &graphics_pipe, 0) && calls.allocs == 3 && calls.writes == 4, "incompatible layout rewrites every set");
    CHECK(calls.layout == graphics_pipe.layout && calls.binds == 1 && calls.offs[0] == 0, "incompatible layout clears old offsets");

    init();
    graphics_pipe.nset = 0;
    CHECK(bind_descriptor_groups(&cmd, &graphics_pipe, 0) && !calls.binds && !calls.writes,
            "descriptor-free layout ignores retained stage bindings");

    init();
    cmd.pool_active = 1;
    cmd.pool_binds[NVN_GPU_SH_GS][1] = HANDLE(nvn_gpu_pool_table, 1);
    CHECK(!bind_descriptor_groups(&cmd, &graphics_pipe, 0) && rc_is(cmd.sticky, NVN_GPU_E_LAYOUT)
            && strstr(cmd.why, "pool entry missing") && !calls.binds, "dynamic-only still validates active pool entries");

    init();
    graphics_pipe.stage_nent[NVN_GPU_SH_GS] = 0;
    CHECK(!bind_descriptor_groups(&cmd, &graphics_pipe, 0) && rc_is(cmd.sticky, NVN_GPU_E_LAYOUT)
            && strstr(cmd.why, "没有布局项") && !calls.binds && cmd.dyn_dirty, "missing stage layout is sticky without a dynamic table");
    char why[sizeof cmd.why];
    memcpy(why, cmd.why, sizeof why);
    set_sticky(&cmd, NVN_GPU_E_ARG, "later error");
    CHECK(rc_is(cmd.sticky, NVN_GPU_E_LAYOUT) && strcmp(why, cmd.why) == 0, "first layout error is preserved");

    for (unsigned bad = 0; bad < 3; bad++) {
        init();
        if (bad == 0) cmd.binds[NVN_GPU_SH_FS][0].b.elem = 2;
        if (bad == 1) graphics_pipe.ndyn[0] = 1;
        if (bad == 2) fs[0].set = 4;
        CHECK(!bind_descriptor_groups(&cmd, &graphics_pipe, 0) && rc_is(cmd.sticky, NVN_GPU_E_LAYOUT)
                && !calls.binds && cmd.dyn_dirty, "dynamic array or set bounds reject without recording");
    }

    for (unsigned storage = 0; storage < 2; storage++) {
        init();
        // 暖路径首次看见该管线时也必须检查其纹素视图。
        graphics_pipe.texel_binds = 0;
        fs[1].cls = storage ? NVN_GPU_RES_IMAGE_TBUF : NVN_GPU_RES_TBUF;
        graphics_pipe.stage_reflection[NVN_GPU_SH_FS] = texel_ref;
        texel_ref[1].texel_format = VK_FORMAT_R32_SINT;
        texel_view.buffer_format = VK_FORMAT_R32_UINT;
        cmd.binds[NVN_GPU_SH_FS][1].b.cls = fs[1].cls;
        cmd.binds[NVN_GPU_SH_FS][1].b.u.view = &texel_view;
        CHECK(!bind_descriptor_groups(&cmd, &graphics_pipe, 0) && rc_is(cmd.sticky, NVN_GPU_E_LAYOUT)
                && strstr(cmd.why, "texel") && graphics_pipe.texel_binds == 1 && !calls.binds, "texel view format check takes the write path");
    }

    init();
    cmd.desc_point = 2;
    graphics_pipe.nset = graphics_pipe.dyn_all = graphics_pipe.ndyn[0] = 1;
    cmd.nbinds[NVN_GPU_SH_CS] = 1;
    graphics_pipe.stage_nent[NVN_GPU_SH_CS] = 1;
    fs[0].count = 1;
    graphics_pipe.stage_ents[NVN_GPU_SH_CS] = fs;
    graphics_pipe.stage_dyn[NVN_GPU_SH_CS] = fs_dyn;
    cmd.binds[NVN_GPU_SH_CS][0].b = (nvn_gpu_binding){.cls = NVN_GPU_RES_UBO, .u.b.off = 0x900};
    CHECK(bind_descriptor_groups(&cmd, &graphics_pipe, 1) && calls.binds == 1 && calls.no == 1
            && calls.offs[0] == 0x900 && calls.point == VK_PIPELINE_BIND_POINT_COMPUTE, "compute scans only the compute stage");

    printf("%s: bind dynamic offsets (%u failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
