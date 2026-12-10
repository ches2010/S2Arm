// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include "nvn_backend.h"
#include "nvn_diag.h"
#include "nvn_plat_vk.h"
#include "vk_device.h"
#include "vk_die.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { REUSES = 64, OCC_SLOTS = 37 };
static nvn_gpu_err err;
static unsigned failures;
static int dq_mode;
static _Thread_local struct {
    VkCommandPool pool;
    VkCommandPoolResetFlags flags[REUSES + 4];
    unsigned count, other_pool;
    int active;
} resets;
static _Thread_local struct {
    VkQueryPool timestamp;
    unsigned created, destroyed, injected;
    int fail_calloc, fail_query;
} failed_begin;
uint64_t nvn_vk_dbg_dq_recs(void);

#define CHECK(message, x) do { if (!(x)) { fprintf(stderr, "FAIL %s\n", message); failures++; } } while (0)
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "fixture failed line %d: %s rc=%d why=%s\n", __LINE__, #x, err.rc.code, err.why); s2a_vk_die(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))

const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) {
    (void)i; (void)w; *s = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT;
}
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { (void)w; (void)x; (void)y; return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *name, int fallback) {
    if (!strcmp(name, "nvk_dq")) return dq_mode;
    if (!strcmp(name, "nvk_diag")) return NVN_DIAG_GPUTIME;
    return fallback;
}
void nvn_plat_log(int level, const char *component, const char *line) {
    (void)level; fprintf(stderr, "[%s] %s\n", component, line);
}

__typeof__(vkAllocateCommandBuffers) __real_vkAllocateCommandBuffers;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateCommandBuffers(VkDevice dev, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *out) {
    const VkResult result = __real_vkAllocateCommandBuffers(dev, info, out);
    if (resets.active && !resets.pool && result == VK_SUCCESS) resets.pool = info->commandPool;
    return result;
}
__typeof__(vkResetCommandPool) __real_vkResetCommandPool;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkResetCommandPool(VkDevice dev, VkCommandPool pool, VkCommandPoolResetFlags flags) {
    if (resets.active) {
        if (pool != resets.pool) resets.other_pool++;
        if (resets.count < sizeof resets.flags / sizeof resets.flags[0]) resets.flags[resets.count] = flags;
        resets.count++;
    }
    return __real_vkResetCommandPool(dev, pool, flags);
}
__typeof__(vkCreateQueryPool) __real_vkCreateQueryPool;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateQueryPool(VkDevice dev, const VkQueryPoolCreateInfo *info,
                                                       const VkAllocationCallbacks *alloc, VkQueryPool *out) {
    if (failed_begin.fail_query && failed_begin.timestamp &&
        info->queryType == VK_QUERY_TYPE_OCCLUSION && info->queryCount == OCC_SLOTS) {
        failed_begin.injected++;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const VkResult result = __real_vkCreateQueryPool(dev, info, alloc, out);
    if ((failed_begin.fail_query || failed_begin.fail_calloc) && result == VK_SUCCESS &&
        info->queryType == VK_QUERY_TYPE_TIMESTAMP && info->queryCount > 2) {
        failed_begin.timestamp = *out;
        failed_begin.created++;
    }
    return result;
}
__typeof__(vkDestroyQueryPool) __real_vkDestroyQueryPool;
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyQueryPool(VkDevice dev, VkQueryPool pool, const VkAllocationCallbacks *alloc) {
    if (failed_begin.timestamp && pool == failed_begin.timestamp) failed_begin.destroyed++;
    __real_vkDestroyQueryPool(dev, pool, alloc);
}
void *__real_calloc(size_t count, size_t bytes);
void *__wrap_calloc(size_t count, size_t bytes) {
    if (failed_begin.fail_calloc && failed_begin.timestamp && count == OCC_SLOTS && bytes == 1) {
        failed_begin.injected++;
        return NULL;
    }
    return __real_calloc(count, bytes);
}

static nvn_gpu_cmd begin(void) {
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    REQUIRE(cmd);
    return cmd;
}

static nvn_gpu_shader shader(const char *dir, const char *name, nvn_gpu_stage stage) {
    char path[1024];
    REQUIRE(snprintf(path, sizeof path, "%s/%s.spv", dir, name) < (int)sizeof path);
    FILE *f = fopen(path, "rb");
    REQUIRE(f && !fseek(f, 0, SEEK_END));
    long bytes = ftell(f);
    REQUIRE(bytes > 0);
    rewind(f);
    void *data = malloc((size_t)bytes);
    REQUIRE(data && fread(data, 1, (size_t)bytes, f) == (size_t)bytes);
    fclose(f);
    const nvn_gpu_shader_src src = {.stage=stage, .kind=NVN_GPU_BLOB_SPIRV, .entry="main", .blob=data, .bytes=(size_t)bytes};
    nvn_gpu_shader out;
    GPU(nvn_gpu_shader_load(&src, &out, &err));
    free(data);
    return out;
}

static void draw_bursts(const char *dir) {
    nvn_gpu_shader vs = shader(dir, "fullscreen.vert", NVN_GPU_SH_VS);
    nvn_gpu_shader fs = shader(dir, "solid_green.frag", NVN_GPU_SH_FS);
    nvn_gpu_pipe_desc pd = {.prim=4, .samples=1};
    pd.poly.mode = NVN_POLYGON_MODE_FILL; pd.color.logic_op = 3; pd.chmask.mask = 15;
    pd.st[NVN_GPU_SH_VS].sh = vs; pd.st[NVN_GPU_SH_FS].sh = fs; pd.cfmt[0] = NVN_FORMAT_RGBA8;
    nvn_gpu_pipe pipe;
    GPU(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err));
    nvn_gpu_tex_desc td = {.usage=NVN_GPU_TEX_RENDER};
    td.d.target = NVN_TEXTURE_TARGET_2D; td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = td.d.height = 4; td.d.depth = td.d.levels = 1;
    nvn_gpu_tex tex;
    nvn_gpu_view view;
    GPU(nvn_gpu_tex_create(&td, &tex, &err));
    GPU(nvn_gpu_view_create(tex, NULL, &view, &err));
    nvn_gpu_pass_desc pass = {.ncolor=1, .w=4, .h=4, .layers=1};
    pass.color[0] = (nvn_gpu_att){.view=view, .load=NVN_GPU_LOAD_CLEAR, .store=NVN_GPU_STORE_STORE};
    nvn_gpu_dyn dyn = {.nvp=1};
    dyn.vp[0][2] = dyn.vp[0][3] = 4;
    dyn.vp[0][5] = 1;
    const nvn_gpu_draw_args draw = {.prim=4, .count=3, .instances=1};
    for (unsigned n = 511; n <= 512; n++) {
        nvn_gpu_cmd cmd = begin();
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, pipe);
        nvn_gpu_set_dyn(cmd, &dyn);
        for (unsigned i = 0; i < n; i++) nvn_gpu_draw(cmd, &draw);
        nvn_gpu_pass_end(cmd);
        // abort 排空录制队列并同步归还池，确保下一笔仍取到同一个池。
        nvn_gpu_cmd_abort(cmd);
    }
    nvn_gpu_cmd_abort(begin());   // 512 之后首次取池释放，第二次恢复零 flag。
    nvn_gpu_cmd_abort(begin());
    nvn_gpu_view_release(view);
    nvn_gpu_tex_release(tex);
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);
}

static void probe_failed_begin(struct s2a_vk_device *device, int fault_calloc) {
    memset(&failed_begin, 0, sizeof failed_begin);
    failed_begin.fail_calloc = fault_calloc;
    failed_begin.fail_query = !fault_calloc;
    const nvn_gpu_cmd_desc desc = {.occlusion_slots=OCC_SLOTS};
    nvn_gpu_cmd cmd = NULL;
    const nvn_gpu_rc rc = nvn_gpu_cmd_begin(&desc, &cmd, &err);
    CHECK("injection reaches begin OOM after the timestamp pool exists",
          !cmd && rc.code == NVN_GPU_E_OOM && failed_begin.injected == 1 && failed_begin.created == 1);
    CHECK("timestamp query pool destroyed exactly once after injected begin OOM", failed_begin.destroyed == 1);
    printf("cmdpool-begin-oom dq=%d fault=%s rc=%d injected=%u timestamp-created=%u destroyed=%u\n",
           dq_mode, fault_calloc ? "calloc" : "query", rc.code, failed_begin.injected,
           failed_begin.created, failed_begin.destroyed);
    if (cmd) nvn_gpu_cmd_abort(cmd);
    // 红测和负控由夹具最后清理遗失句柄，避免把测试进程的泄漏当作新的 VVL 问题。
    if (failed_begin.timestamp && !failed_begin.destroyed)
        __real_vkDestroyQueryPool(device->device, failed_begin.timestamp, NULL);
    memset(&failed_begin, 0, sizeof failed_begin);
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    dq_mode = atoi(argv[2]);
    REQUIRE(dq_mode == 0 || dq_mode == 1);
    struct s2a_vk_device device;
    char why[256];
    if (s2a_vk_device_create(&device, why, sizeof why)) { fprintf(stderr, "%s\n", why); return 2; }
    const nvn_gpu_open_desc open = {.host_device=&device, .app_label="cmdpool-release"};
    GPU(nvn_gpu_open(&open, &err));
    resets.active = 1;
    const uint64_t before = nvn_vk_dbg_dq_recs();
    for (unsigned i = 0; i <= REUSES; i++) nvn_gpu_cmd_abort(begin());
    draw_bursts(argv[1]);
    resets.active = 0;
    const uint64_t records = nvn_vk_dbg_dq_recs() - before;
    CHECK("recording mode matches requested DQ", dq_mode ? records > 0 : records == 0);
    CHECK("same pool reused for all reset observations", resets.pool && resets.count == REUSES + 4 && !resets.other_pool);
    unsigned periodic_bad = 0, releases = 0;
    for (unsigned i = 0; i < REUSES; i++) {
        const VkCommandPoolResetFlags expected = (i + 1) % 32 ? 0 : VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT;
        periodic_bad += resets.flags[i] != expected;
        releases += !!resets.flags[i];
    }
    CHECK("driver receives RELEASE_RESOURCES on reuse 32 and 64 only", !periodic_bad);
    CHECK("511 draws keep blocks; 512 draws release once on next reuse",
          !resets.flags[64] && !resets.flags[65] && resets.flags[66] == VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT &&
          !resets.flags[67]);
    printf("cmdpool-release dq=%d queued=%llu resets=%u other-pool=%u periodic-releases=%u periodic-bad=%u burst-flags=%u/%u/%u/%u\n",
           dq_mode, (unsigned long long)records, resets.count, resets.other_pool, releases, periodic_bad,
           resets.flags[64], resets.flags[65], resets.flags[66], resets.flags[67]);
    probe_failed_begin(&device, 1);
    probe_failed_begin(&device, 0);
    GPU(nvn_gpu_close(5000000000ull, &err));
    REQUIRE(!s2a_vk_device_destroy(&device, 1));
    printf("cmdpool-release failures=%u\n", failures);
    return failures ? 1 : 0;
}
