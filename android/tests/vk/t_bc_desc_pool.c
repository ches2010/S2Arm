// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include <inttypes.h>
#include "nvn_diag.h"

#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#define __wrap_vkAllocateDescriptorSets backend_fixture_allocate_sets
#include "t_backend_vk.c"
#undef __wrap_vkAllocateDescriptorSets
#undef main
#undef nvn_plat_flag

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_diag") && getenv("S2A_TEST_BC_DETAIL")) return NVN_DIAG_LONGFRAME;
    return backend_fixture_flag(name, dflt);
}

enum { BURST = 640, CHUNK = 256, KIT_CACHE = 512, BATCH = 32 };
static pthread_mutex_t pool_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    VkDescriptorPool handle;
    unsigned live;
} pools[BURST + 4];
static unsigned creates, destroys, allocs, alloc_calls, frees, resets, destroyed_sets, layout_bad;
static int fault_index = -1;
static VkResult fault_result;
static unsigned injected;
static int fault_all, fault_large;
static atomic_uint retired_views;
static atomic_uint dispatched;
static PFN_vkCmdDispatch real_dispatch;

static VKAPI_ATTR void VKAPI_CALL track_dispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z) {
    real_dispatch(cmd, x, y, z);
    atomic_fetch_add_explicit(&dispatched, 1, memory_order_relaxed);
}

static PFN_vkCmdCopyBuffer real_copy_buffer;
static atomic_uint capture_shadow, shadow_calls, shadow_regions, pack_calls;
static _Atomic uintptr_t pack_begin, pack_end;

static VKAPI_ATTR void VKAPI_CALL track_copy_buffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst,
                                                   uint32_t count, const VkBufferCopy *regions) {
    if (atomic_load(&capture_shadow)) {
        atomic_fetch_add(&shadow_calls, 1);
        atomic_fetch_add(&shadow_regions, count);
    }
    real_copy_buffer(cmd, src, dst, count, regions);
}

void *__real_memcpy(void *dst, const void *src, size_t bytes);
void *__wrap_memcpy(void *dst, const void *src, size_t bytes) {
    const uintptr_t first = atomic_load(&pack_begin);
    if (first && (uintptr_t)src >= first && (uintptr_t)src < atomic_load(&pack_end))
        atomic_fetch_add(&pack_calls, 1);
    return __real_memcpy(dst, src, bytes);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __real_vkGetDeviceProcAddr(VkDevice, const char *);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice dev, const char *name) {
    PFN_vkVoidFunction proc = __real_vkGetDeviceProcAddr(dev, name);
    if (proc && strcmp(name, "vkCmdDispatch") == 0) {
        real_dispatch = (PFN_vkCmdDispatch)proc;
        return (PFN_vkVoidFunction)track_dispatch;
    }
    if (proc && strcmp(name, "vkCmdCopyBuffer") == 0) {
        real_copy_buffer = (PFN_vkCmdCopyBuffer)proc;
        return (PFN_vkVoidFunction)track_copy_buffer;
    }
    return proc;
}

VkResult __real_vkCreateDescriptorPool(VkDevice, const VkDescriptorPoolCreateInfo *,
                                      const VkAllocationCallbacks *, VkDescriptorPool *);
VkResult __real_vkFreeDescriptorSets(VkDevice, VkDescriptorPool, uint32_t, const VkDescriptorSet *);
VkResult __real_vkResetDescriptorPool(VkDevice, VkDescriptorPool, VkDescriptorPoolResetFlags);
void __real_vkDestroyDescriptorPool(VkDevice, VkDescriptorPool, const VkAllocationCallbacks *);
void __real_vkDestroyImageView(VkDevice, VkImageView, const VkAllocationCallbacks *);
void __wrap_vkDestroyImageView(VkDevice d, VkImageView view, const VkAllocationCallbacks *cb) {
    __real_vkDestroyImageView(d, view, cb);
    atomic_fetch_add(&retired_views, 1);
}

static unsigned pool_index(VkDescriptorPool pool) {
    for (unsigned i = 0; i < creates; ++i)
        if (pools[i].handle == pool) return i;
    return creates;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateDescriptorPool(
    VkDevice dev, const VkDescriptorPoolCreateInfo *info, const VkAllocationCallbacks *cb, VkDescriptorPool *out) {
    VkResult r = __real_vkCreateDescriptorPool(dev, info, cb, out);
    // The only two-binding storage-image/sampled-image pools here belong to BC decode.
    // Exclude the synchronous decoder's independent eight-set pool.
    if (r == VK_SUCCESS && info->maxSets != 8 && info->poolSizeCount == 2 &&
        info->pPoolSizes[0].type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
        info->pPoolSizes[1].type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) {
        pthread_mutex_lock(&pool_mu);
        if (creates == sizeof pools / sizeof pools[0]) abort();
        pools[creates++].handle = *out;
        if (info->maxSets != CHUNK || info->pPoolSizes[0].descriptorCount != CHUNK ||
            info->pPoolSizes[1].descriptorCount != CHUNK ||
            (info->flags & VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT))
            ++layout_bad;
        pthread_mutex_unlock(&pool_mu);
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateDescriptorSets(
    VkDevice dev, const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *sets) {
    pthread_mutex_lock(&pool_mu);
    const unsigned index = pool_index(info->descriptorPool);
    if (index < creates && (fault_all || fault_index == (int)index || (fault_large && info->descriptorSetCount > 1))) {
        ++injected;
        for (unsigned j = 0; j < info->descriptorSetCount; j++) sets[j] = VK_NULL_HANDLE;
        pthread_mutex_unlock(&pool_mu);
        return fault_result;
    }
    pthread_mutex_unlock(&pool_mu);
    VkResult r = __real_vkAllocateDescriptorSets(dev, info, sets);
    pthread_mutex_lock(&pool_mu);
    unsigned i = pool_index(info->descriptorPool);
    if (r == VK_SUCCESS && i < creates) {
        pools[i].live += info->descriptorSetCount;
        allocs += info->descriptorSetCount;
        alloc_calls++;
    }
    pthread_mutex_unlock(&pool_mu);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkFreeDescriptorSets(
    VkDevice dev, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet *sets) {
    VkResult r = __real_vkFreeDescriptorSets(dev, pool, count, sets);
    pthread_mutex_lock(&pool_mu);
    unsigned i = pool_index(pool);
    if (r == VK_SUCCESS && i < creates) {
        if (count > pools[i].live) abort();
        pools[i].live -= count;
        frees += count;
    }
    pthread_mutex_unlock(&pool_mu);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkResetDescriptorPool(
    VkDevice dev, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) {
    pthread_mutex_lock(&pool_mu);
    if (pool_index(pool) < creates) ++resets;
    pthread_mutex_unlock(&pool_mu);
    return __real_vkResetDescriptorPool(dev, pool, flags);
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyDescriptorPool(
    VkDevice dev, VkDescriptorPool pool, const VkAllocationCallbacks *cb) {
    pthread_mutex_lock(&pool_mu);
    unsigned i = pool_index(pool);
    if (i < creates) {
        destroyed_sets += pools[i].live;
        pools[i].handle = VK_NULL_HANDLE;
        ++destroys;
    }
    pthread_mutex_unlock(&pool_mu);
    __real_vkDestroyDescriptorPool(dev, pool, cb);
}

void nvn_vk_bc_pool_trim(void);

static unsigned wait_for_retirement(unsigned expected, int trim) {
    // The fence can be published before the completion worker finishes dropping kit views.
    for (int i = 0; i < 2000 && atomic_load(&retired_views) < expected; ++i) {
        if (trim) nvn_vk_bc_pool_trim();
        nanosleep(&(struct timespec){ .tv_nsec = 1000000 }, NULL);
    }
    return atomic_load(&retired_views);
}

static int submit_wait(nvn_gpu_cmd cmd, uint64_t signal) {
    nvn_gpu_err err = {0};
    int ok = OK(nvn_gpu_cmd_commit(cmd, signal, on_done, NULL, &err)) &&
             OK(nvn_gpu_fence_wait(signal, S2A_TEST_FENCE_NS, &err));
    CHECK(ok, "BC pool submit/wait %" PRIu64 ": %s", signal, err.why);
    return ok;
}

static void decoded_readback(nvn_gpu_cmd cmd, nvn_gpu_tex src, nvn_gpu_tex dst,
                             nvn_gpu_buf readback, unsigned pitch) {
    nvn_gpu_copy_tex(cmd, src, 0, 0, NULL, dst, 0, 0, NULL);
    nvn_gpu_copy_tex_buf(cmd, dst, 0, 0, NULL, readback, 0, pitch, pitch * 4);
}

static void check_pixels(nvn_gpu_buf rb, unsigned count, const uint8_t expected[4]) {
    const uint8_t *p = buf_cpu(rb);
    unsigned bad = 0;
    for (unsigned i = 0; i < count; ++i)
        bad += memcmp(p + i * 4, expected, 4) != 0;
    printf("bc-desc-pool pixels=%u bad=%u\n", count, bad);
    CHECK(bad == 0, "decoded pixels differ");
}

void nvn_vk_bc_pool_trim(void);
uint64_t nvn_vk_dbg_dq_recs(void);

static int prepare_set(struct nvn_vk_bcdec *bc, VkImage image, struct nvn_vk_bcdec_rec *rec) {
    char why[192] = {0};
    return nvn_vk_bcdec_prepare(bc, &g_dev, image, NVN_FORMAT_RGBA_DXT1, 4, 4, 0, 0,
                                rec, why, sizeof why) == 0;
}

static void check_pool_fault(struct nvn_vk_bcdec *bc, VkImage image, VkResult result) {
    struct nvn_vk_bcdec_rec original[BATCH] = {0}, fallback[BATCH] = {0}, reused = {0};
    for (unsigned i = 0; i < BATCH; i++) {
        if (!prepare_set(bc, image, &original[i])) {
            CHECK(0, "BC initial batch fills"); goto done;
        }
    }
    CHECK(creates == 1 && alloc_calls == 1 && pools[0].live == BATCH, "BC initial batch fills");

    fault_result = result;
    fault_index = 0;
    const int ok = prepare_set(bc, image, &fallback[0]);
    CHECK(ok && injected == 1 && creates == 2 && pools[0].live == BATCH && pools[1].live == BATCH,
          "BC exhausted existing block must fall back");
    if (!ok || creates != 2) goto done;

    VkDescriptorSet returned = original[0].ds;
    nvn_vk_bcdec_rec_free(&g_dev, &original[0]);
    for (unsigned i = 1; i < BATCH; ++i) {
        if (!prepare_set(bc, image, &fallback[i])) {
            CHECK(0, "BC fallback spare remains available"); goto done;
        }
    }
    CHECK(prepare_set(bc, image, &reused) && reused.ds == returned && alloc_calls == 2 && injected == 1,
          "BC retired set remains reusable without a driver call after failed expansion");
done:
    fault_index = -1;
    nvn_vk_bcdec_rec_free(&g_dev, &reused);
    for (unsigned i = 0; i < BATCH; i++) {
        nvn_vk_bcdec_rec_free(&g_dev, &original[i]);
        nvn_vk_bcdec_rec_free(&g_dev, &fallback[i]);
    }
    printf("bc-desc-pool fault=%d injected=%u creates=%u alloc_calls=%u frees=%u\n",
           result, injected, creates, alloc_calls, frees);
}

static void check_new_block_failure(struct nvn_vk_bcdec *bc, VkImage image) {
    struct nvn_vk_bcdec_rec rec = {0};
    fault_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    fault_all = 1;
    int ok = prepare_set(bc, image, &rec);
    CHECK(!ok && !rec.ds && !rec.pool_block && creates == 1 && destroys == 1 && injected == 2,
          "BC fresh block failure cleans up and stops retrying");
    fault_all = 0;
    nvn_vk_bcdec_rec_free(&g_dev, &rec);

    fault_large = 1;
    ok = prepare_set(bc, image, &rec);
    CHECK(ok && creates == 2 && pools[1].live == 1 && injected == 3 && alloc_calls == 1,
          "BC fresh batch OOM retries with one set");
    const VkDescriptorSet returned = rec.ds;
    nvn_vk_bcdec_rec_free(&g_dev, &rec);
    ok = prepare_set(bc, image, &rec);
    CHECK(ok && rec.ds == returned && alloc_calls == 1, "BC single-set fallback also reuses");
    fault_large = 0;
    nvn_vk_bcdec_rec_free(&g_dev, &rec);
    printf("bc-desc-pool fresh failure injected=%u creates=%u destroys=%u\n", injected, creates, destroys);
}

static void check_borrowed_destroy(struct nvn_vk_bcdec *bc, VkImage image) {
    struct nvn_vk_bcdec_rec rec[2] = {0};
    const int ok = prepare_set(bc, image, &rec[0]) && prepare_set(bc, image, &rec[1]);
    CHECK(ok && creates == 1 && pools[0].live == BATCH, "BC destroy arm starts with two borrowed sets");
    nvn_vk_bcdec_destroy(&g_dev, bc);
    CHECK(creates == 1 && destroys == 1 && destroyed_sets == BATCH, "BC destroy releases the whole allocation batch");
    // They were never recorded or submitted. The pool has retired the sets;
    // release the test fixture's remaining image resources without returning the sets again.
    for (unsigned i = 0; i < 2; i++) {
        rec[i].pool_block = NULL;
        nvn_vk_bcdec_rec_free(&g_dev, &rec[i]);
    }
}

static int pool_fault_cases(const char *mode) {
    VkDevice device = g_dev.device;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    struct nvn_vk_bcdec *bc = NULL;
    char why[192] = {0};
    const VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {4, 4, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT,
    };
    int ready = 0;
    if (vkCreateImage(device, &image_info, NULL, &image) != VK_SUCCESS) goto done;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, image, &req);
    const VkMemoryAllocateInfo alloc_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = s2a_vk_memory_type(&g_dev, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL),
    };
    if (alloc_info.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(device, &alloc_info, NULL, &memory) != VK_SUCCESS ||
        vkBindImageMemory(device, image, memory, 0) != VK_SUCCESS ||
        nvn_vk_bcdec_create(&g_dev, &bc, why, sizeof why) != 0) goto done;

    ready = 1;
    if (!strcmp(mode, "destroy-borrowed")) {
        check_borrowed_destroy(bc, image);
        bc = NULL;
    } else {
        if (!strcmp(mode, "fresh-failure")) check_new_block_failure(bc, image);
        else check_pool_fault(bc, image, !strcmp(mode, "fragmented") ? VK_ERROR_FRAGMENTED_POOL : VK_ERROR_OUT_OF_POOL_MEMORY);
        nvn_vk_bcdec_destroy(&g_dev, bc);
        bc = NULL;
        CHECK(destroys == creates && destroyed_sets == allocs && !resets && !frees, "BC fallback releases every set with its pool");
    }
done:
    if (bc) nvn_vk_bcdec_destroy(&g_dev, bc);
    if (image) vkDestroyImage(device, image, NULL);
    if (memory) vkFreeMemory(device, memory, NULL);
    s2a_vk_device_destroy(&g_dev, 1);
    if (!ready) {
        fprintf(stderr, "BC fault setup: %s\n", why);
        return 2;
    }
    return g_fail ? 1 : 0;
}

static void check_upload_layout(nvn_gpu_tex tex, nvn_gpu_buf rb, const char *tag, NVNcopyRegion region,
                                unsigned pitch, unsigned want_pack, unsigned want_regions, uint8_t expected[96],
                                uint64_t signal) {
    uint8_t source[128];
    memset(source, 0xee, sizeof source);
    const unsigned cols = (unsigned)region.width / 4, rows = (unsigned)region.height / 4;
    const unsigned row = cols * 8;
    for (unsigned y = 0; y < rows; y++) {
        for (unsigned x = 0; x < cols; x++)
            c697_bc4_block(source + y * pitch + x * 8, (uint8_t)(signal * 10 + y * cols + x));
        memcpy(expected + ((unsigned)region.yoffset / 4 + y) * 24 + (unsigned)region.xoffset / 4 * 8,
               source + y * pitch, row);
    }
    nvn_gpu_cmd cmd = begin_cmd();
    atomic_store(&shadow_calls, 0);
    atomic_store(&shadow_regions, 0);
    atomic_store(&pack_calls, 0);
    atomic_store(&pack_end, (uintptr_t)(source + sizeof source));
    atomic_store(&pack_begin, (uintptr_t)source);
    atomic_store(&capture_shadow, 1);
    nvn_gpu_tex_upload(cmd, tex, 0, 0, &region, source, pitch, (rows - 1) * pitch + row);
    const int submitted = submit_wait(cmd, signal);
    atomic_store(&capture_shadow, 0);
    atomic_store(&pack_begin, 0);
    if (!submitted) return;
    const unsigned calls = atomic_load(&shadow_calls), regions = atomic_load(&shadow_regions);
    const unsigned copies = atomic_load(&pack_calls);

    cmd = begin_cmd();
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, rb, 0, 24, 96);
    if (!submit_wait(cmd, signal + 1)) return;
    printf("BC upload %s shadow_calls=%u regions=%u pack_calls=%u bytes=96\n", tag, calls, regions, copies);
    CHECK(calls == 1 && regions == want_regions, "BC shadow region count for %s", tag);
    CHECK(copies == want_pack, "BC pack copy count for %s", tag);
    CHECK(!memcmp(buf_cpu(rb), expected, 96), "BC upload byte-exact readback for %s", tag);
}

static int upload_layout_cases(void) {
    g_desc.host_device = &g_dev;
    g_desc.app_label = "bc-upload-layout";
    if (!open_backend()) return 2;
    nvn_gpu_tex tex = make_tex(12, 16, NVN_FORMAT_RGTC1_UNORM, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD);
    nvn_gpu_buf rb = make_buf(96, NVN_GPU_MEM_SHARED, NULL);
    if (!tex || !rb) return 2;
    uint8_t expected[96] = {0};
    const NVNcopyRegion full = {0, 0, 0, 12, 16, 1};
    check_upload_layout(tex, rb, "tight", full, 24, 1, 1, expected, 1);
    check_upload_layout(tex, rb, "strided", full, 32, 4, 1, expected, 3);
    check_upload_layout(tex, rb, "partial-full-width", (NVNcopyRegion){0, 4, 0, 12, 8, 1}, 24, 1, 2, expected, 5);
    check_upload_layout(tex, rb, "partial-narrow", (NVNcopyRegion){4, 4, 0, 8, 8, 1}, 24, 2, 2, expected, 7);
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_tex_release(tex);
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "BC upload layout close: %s", err.why);
    s2a_vk_device_destroy(&g_dev, 1);
    return g_fail ? 1 : 0;
}

int main(int argc, char **argv) {
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why) != 0) {
        fprintf(stderr, "create Vulkan device: %s\n", why);
        return 2;
    }
    printf("device: %s (%s) bc_decode_mask=0x%x\n",
           g_dev.properties.deviceName, g_dev.driver_name, g_dev.bc_decode_mask);
    if ((g_dev.bc_decode_mask & (1u << (NVN_FORMAT_RGBA_DXT1 - 0x41))) == 0) return 2;
    if (argc == 2 && !strcmp(argv[1], "upload-layout")) return upload_layout_cases();
    if (argc == 2) return pool_fault_cases(argv[1]);
    g_desc.host_device = &g_dev;
    g_desc.app_label = "bc-desc-pool";
    if (!open_backend()) return 2;
    const uint64_t dq_before = nvn_vk_dbg_dq_recs();
    const uint32_t usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD;
    nvn_gpu_tex burst_tex = make_tex(4, 4, NVN_FORMAT_RGBA_DXT1, usage);
    nvn_gpu_tex keep_tex = make_tex(4, 4, NVN_FORMAT_RGBA_DXT1, usage);
    nvn_gpu_tex abort_tex = make_tex(8, 4, NVN_FORMAT_RGBA_DXT1, usage);
    nvn_gpu_tex refill_tex = make_tex(8, 4, NVN_FORMAT_RGBA_DXT1, usage);
    nvn_gpu_tex rgba = make_tex(4, 4, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED);
    nvn_gpu_tex wide_rgba = make_tex(8, 4, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED);
    nvn_gpu_buf rb = make_buf(128, NVN_GPU_MEM_SHARED, NULL);
    if (!burst_tex || !keep_tex || !abort_tex || !refill_tex || !rgba || !wide_rgba || !rb) return 2;
    static const uint8_t red[8] = {0, 0xf8, 0, 0xf8};
    static const uint8_t blue[16] = {0x1f, 0, 0x1f, 0, 0, 0, 0, 0, 0x1f, 0, 0x1f};
    static const uint8_t want_red[4] = {255, 0, 0, 255}, want_blue[4] = {0, 0, 255, 255};

    nvn_gpu_cmd burst = begin_cmd();
    for (unsigned i = 0; i < BURST; ++i)
        nvn_gpu_tex_upload(burst, burst_tex, 0, 0, NULL, red, 8, 8);
    printf("bc-desc-pool cold sets=%u creates=%u expected=%u layout-bad=%u\n",
           allocs, creates, (BURST + CHUNK - 1) / CHUNK, layout_bad);
    printf("bc-desc-pool cold alloc_calls=%u expected=%u\n", alloc_calls, BURST / BATCH);
    CHECK(alloc_calls == BURST / BATCH, "BC cold set batching");
    CHECK(allocs == BURST && creates == (BURST + CHUNK - 1) / CHUNK && !layout_bad,
          "BC cold chunk count");
    if (g_fail) {
        nvn_gpu_cmd_abort(burst);
        nvn_gpu_err err = {0};
        CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "BC cold arm close: %s", err.why);
        s2a_vk_device_destroy(&g_dev, 1);
        printf("bc-desc-pool cold cleanup creates=%u destroys=%u\n", creates, destroys);
        return 1;
    }
    decoded_readback(burst, burst_tex, rgba, rb, 16);

    nvn_gpu_cmd keep = begin_cmd();
    nvn_gpu_tex_upload(keep, keep_tex, 0, 0, NULL, blue, 8, 8);
    CHECK(allocs == BURST + BATCH && alloc_calls == BURST / BATCH + 1 && creates == 3 && !frees, "BC simultaneous segments share chunks");
    if (!submit_wait(burst, 1)) return 1;
    check_pixels(rb, 16, want_red);
    const unsigned retired = wait_for_retirement(2 * (BURST - KIT_CACHE), 0);
    printf("bc-desc-pool retired views=%u expected=%u\n", retired, 2 * (BURST - KIT_CACHE));
    CHECK(retired >= 2 * (BURST - KIT_CACHE), "BC retires excess kits after GPU completion");

    nvn_gpu_cmd abandoned = begin_cmd();
    unsigned dispatch_before = atomic_load_explicit(&dispatched, memory_order_relaxed);
    nvn_gpu_tex_upload(abandoned, abort_tex, 0, 0, NULL, blue, 16, 16);
    CHECK(alloc_calls == BURST / BATCH + 1 && creates == 3, "BC abort arm uses a spare set");
    nvn_gpu_cmd_abort(abandoned);
    unsigned abort_recorded = atomic_load_explicit(&dispatched, memory_order_relaxed) - dispatch_before;
    CHECK(abort_recorded == 1, "BC abort must complete DQ recording before returning");
    nvn_vk_bc_pool_trim();
    CHECK(wait_for_retirement(2 * (BURST + 1), 1) >= 2 * (BURST + 1) && !resets && !destroys,
          "BC abort/trim must preserve the other segment");

    nvn_gpu_cmd refill = begin_cmd();
    for (unsigned i = 0; i < 2 * BATCH; ++i)
        nvn_gpu_tex_upload(refill, refill_tex, 0, 0, NULL, blue, 16, 16);
    CHECK(alloc_calls == BURST / BATCH + 1 && creates == 3, "BC refill must reuse retired sets");
    decoded_readback(keep, keep_tex, rgba, rb, 16);
    if (!submit_wait(keep, 2)) return 1;
    check_pixels(rb, 16, want_blue);
    decoded_readback(refill, refill_tex, wide_rgba, rb, 32);
    if (!submit_wait(refill, 3)) return 1;
    check_pixels(rb, 32, want_blue);
    const uint64_t dq_records = nvn_vk_dbg_dq_recs() - dq_before;
    const int dq = getenv("S2A_TEST_NVK_DQ") != NULL;
    CHECK(dq ? dq_records > 0 : dq_records == 0, "wrong recording queue mode");

    nvn_gpu_err err = {0};
    if (!OK(nvn_gpu_close(5000000000ull, &err))) {
        fprintf(stderr, "close: %s\n", err.why);
        return 1;
    }
    s2a_vk_device_destroy(&g_dev, 1);
    printf("bc-desc-pool close creates=%u destroys=%u allocs=%u frees=%u resets=%u destroyed_sets=%u dq=%d records=%" PRIu64 "\n",
           creates, destroys, allocs, frees, resets, destroyed_sets, dq, dq_records);
    CHECK(creates == 3 && destroys == creates && allocs == BURST + BATCH && !frees &&
          destroyed_sets == allocs && !resets, "BC close releases all allocated sets");
    return g_fail ? 1 : 0;
}
