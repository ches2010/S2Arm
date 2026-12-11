// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include <stdbool.h>
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#define vkCreateBuffer backend_fixture_create_buffer
#define vkDestroyBuffer backend_fixture_destroy_buffer
#include "t_backend_vk.c"
#undef vkDestroyBuffer
#undef vkCreateBuffer
#undef nvn_plat_flag
#undef main

enum { SCRATCH_USAGE = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                       VK_BUFFER_USAGE_TRANSFER_DST_BIT };
enum { BIG_SIDE = 1024, BIG_BLOCKS = BIG_SIDE * BIG_SIDE, PAYLOAD = 16 };
static int scratch_off, inject_oom;
static _Atomic int hold_fence;
static unsigned attempts, creates, maps, device_allocs;
static _Thread_local bool allocate_scratch;
static _Atomic unsigned destroys, fills, war_edges;
static VkBuffer scratch_handles[16];
static _Atomic bool track_update;
static VkDescriptorBufferInfo output;
static PFN_vkCmdPipelineBarrier real_barrier;
static PFN_vkCmdFillBuffer real_fill;
static PFN_vkUpdateDescriptorSets real_update;
extern uint64_t nvn_vk_dbg_dq_recs(void);
int bc1_fixture_open(void);
int bc1_fixture_encode(nvn_gpu_cmd, nvn_gpu_tex, nvn_gpu_buf, VkExtent3D);
void bc1_fixture_header(nvn_gpu_cmd, VkDescriptorBufferInfo, nvn_gpu_buf);
int bc1_fixture_mapped(VkBuffer);
void bc1_fixture_drain(void);
int bc1_fixture_wait_idle(void);

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_bc1_astc_scratch") && scratch_off) return 0;
    return backend_fixture_flag(name, dflt);
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateBuffer(VkDevice d, const VkBufferCreateInfo *ci,
        const VkAllocationCallbacks *a, VkBuffer *buf) {
    if (ci->usage != SCRATCH_USAGE) return backend_fixture_create_buffer(d, ci, a, buf);
    ++attempts;
    VkResult rc = backend_fixture_create_buffer(d, ci, a, buf);
    allocate_scratch = rc == VK_SUCCESS;
    pthread_mutex_lock(&g_bc_track_mu);
    if (rc == VK_SUCCESS && creates < sizeof scratch_handles / sizeof scratch_handles[0])
        scratch_handles[creates++] = *buf;
    pthread_mutex_unlock(&g_bc_track_mu);
    return rc;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyBuffer(VkDevice d, VkBuffer buf, const VkAllocationCallbacks *a) {
    // 只在 case 执行入口线程建设，退休/close 可能在完成线程销毁。
    pthread_mutex_lock(&g_bc_track_mu);
    for (unsigned i = 0; i < creates; i++) {
        if (scratch_handles[i] == buf) {
            scratch_handles[i] = VK_NULL_HANDLE;
            atomic_fetch_add(&destroys, 1);
            break;
        }
    }
    pthread_mutex_unlock(&g_bc_track_mu);
    backend_fixture_destroy_buffer(d, buf, a);
}

VKAPI_ATTR VkResult VKAPI_CALL __real_vkAllocateMemory(VkDevice, const VkMemoryAllocateInfo *,
        const VkAllocationCallbacks *, VkDeviceMemory *);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo *info,
        const VkAllocationCallbacks *a, VkDeviceMemory *mem) {
    if (allocate_scratch) {
        allocate_scratch = false;
        device_allocs++;
        if (inject_oom) {
            inject_oom = 0;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    }
    return __real_vkAllocateMemory(d, info, a, mem);
}

VKAPI_ATTR VkResult VKAPI_CALL __real_vkMapMemory(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize,
        VkMemoryMapFlags, void **);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkMapMemory(VkDevice d, VkDeviceMemory m, VkDeviceSize off,
        VkDeviceSize size, VkMemoryMapFlags flags, void **out) {
    if (track_update) maps++;
    return __real_vkMapMemory(d, m, off, size, flags, out);
}

static void VKAPI_CALL observe_update(VkDevice d, uint32_t n, const VkWriteDescriptorSet *writes,
        uint32_t copies, const VkCopyDescriptorSet *copy) {
    if (track_update && n == 2 && writes[1].dstBinding == 1 &&
        writes[1].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
        output = *writes[1].pBufferInfo;
    real_update(d, n, writes, copies, copy);
}

static void VKAPI_CALL observe_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
        VkDependencyFlags flags, uint32_t nm, const VkMemoryBarrier *m, uint32_t nb,
        const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *im) {
    if (src == VK_PIPELINE_STAGE_TRANSFER_BIT && dst == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
        nb == 1 && b[0].offset == 16 && b[0].size == PAYLOAD && b[0].srcAccessMask == VK_ACCESS_TRANSFER_READ_BIT &&
        b[0].dstAccessMask == VK_ACCESS_SHADER_WRITE_BIT)
        atomic_fetch_add(&war_edges, 1);
    real_barrier(cb, src, dst, flags, nm, m, nb, b, ni, im);
}

static void VKAPI_CALL observe_fill(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkDeviceSize n, uint32_t v) {
    if (!off && n == 16 && !v) atomic_fetch_add(&fills, 1);
    real_fill(cb, b, off, n, v);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __real_vkGetDeviceProcAddr(VkDevice, const char *);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice d, const char *name) {
    PFN_vkVoidFunction f = __real_vkGetDeviceProcAddr(d, name);
    if (f && !strcmp(name, "vkCmdPipelineBarrier")) {
        if (!real_barrier) real_barrier = (PFN_vkCmdPipelineBarrier)f;
        return (PFN_vkVoidFunction)observe_barrier;
    }
    if (f && !strcmp(name, "vkUpdateDescriptorSets")) {
        if (!real_update) real_update = (PFN_vkUpdateDescriptorSets)f;
        return (PFN_vkVoidFunction)observe_update;
    }
    if (f && !strcmp(name, "vkCmdFillBuffer")) {
        if (!real_fill) real_fill = (PFN_vkCmdFillBuffer)f;
        return (PFN_vkVoidFunction)observe_fill;
    }
    return f;
}

static int fence_held(VkFence fence) {
    (void)fence;
    return atomic_load(&hold_fence);
}

static int commit(nvn_gpu_cmd cmd, uint64_t serial) {
    nvn_gpu_err err = {0};
    int ok = OK(nvn_gpu_cmd_commit(cmd, serial, on_done, NULL, &err));
    CHECK(ok, "ASTC scratch submit: %s", err.why);
    return ok;
}

static VkDescriptorBufferInfo record(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_buf src, unsigned side) {
    output = (VkDescriptorBufferInfo){0};
    track_update = true;
    CHECK(bc1_fixture_encode(c, t, src, (VkExtent3D){side, side, 1}), "ASTC encode record");
    bc1_fixture_drain();
    track_update = false;
    CHECK(output.buffer && output.range == 16 + (uint64_t)side * side * PAYLOAD, "ASTC output descriptor");
    return output;
}

static void read_payload(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_buf dst, unsigned side, size_t off) {
    nvn_gpu_copy_tex_buf(c, t, 0, 0, NULL, dst, off, side * PAYLOAD, side * side * PAYLOAD);
}

// Lavapipe 未启用 ASTC LDR。用 16 B/texel 的 RGBA32UI 图像承载真实编码的字节，只做传输回读。
static int matrix(uint8_t expect[2 * PAYLOAD], int fallback) {
    const uint32_t transparent[2] = {0xf80007e0u, 0xffffffffu};
    const uint32_t opaque[2] = {0x07e0f800u, 0u};
    nvn_gpu_buf src_a = make_buf(sizeof transparent, NVN_GPU_MEM_SHARED, transparent);
    nvn_gpu_buf src_b = make_buf(sizeof opaque, NVN_GPU_MEM_SHARED, opaque);
    nvn_gpu_buf rb = make_buf(3 * PAYLOAD, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_tex a = make_tex(1, 1, NVN_FORMAT_RGBA32UI, NVN_GPU_TEX_SAMPLED);
    nvn_gpu_tex b = make_tex(1, 1, NVN_FORMAT_RGBA32UI, NVN_GPU_TEX_SAMPLED);
    nvn_gpu_tex other = make_tex(1, 1, NVN_FORMAT_RGBA32UI, NVN_GPU_TEX_SAMPLED);
    if (!src_a || !src_b || !rb || !a || !b || !other) return 0;

    const unsigned fills_before = atomic_load(&fills);
    const unsigned maps_before = maps, allocs_before = device_allocs;
    const unsigned war_before = atomic_load(&war_edges);
    nvn_gpu_cmd first = begin_cmd();
    if (fallback) inject_oom = 1;
    const VkDescriptorBufferInfo ra = record(first, a, src_a, 1);
    const VkDescriptorBufferInfo rb_desc = record(first, b, src_b, 1);
    if (!ra.buffer || !rb_desc.buffer) return 0;
    if (scratch_off)
        CHECK(ra.buffer != rb_desc.buffer || ra.offset != rb_desc.offset, "arena uses two slices");
    else if (fallback)
        CHECK(inject_oom == 0 && bc1_fixture_mapped(ra.buffer) && !bc1_fixture_mapped(rb_desc.buffer),
              "ASTC allocation OOM must cleanly fall back and retry on the next encode");
    else {
        CHECK(ra.buffer == rb_desc.buffer && !ra.offset && !rb_desc.offset, "ASTC same-segment reused descriptor");
        CHECK(!bc1_fixture_mapped(ra.buffer), "ASTC scratch must be device-local and unmapped");
    }
    bc1_fixture_header(first, rb_desc, rb);
    read_payload(first, a, rb, 1, PAYLOAD);
    read_payload(first, b, rb, 1, 2 * PAYLOAD);

    atomic_store(&hold_fence, !scratch_off && !fallback);
    if (!commit(first, 1)) return 0;
    VkBuffer second_buffer = VK_NULL_HANDLE;
    if (!scratch_off && !fallback) {
        nvn_gpu_cmd abandoned = begin_cmd();
        const VkDescriptorBufferInfo ra2 = record(abandoned, other, src_b, 1);
        CHECK(ra2.buffer != ra.buffer, "ASTC submitted segment holds its buffer until retirement");
        // 这笔不为取描述符而主动排队。abort 自己须先排空，再让下一段拿到同一块。
        CHECK(bc1_fixture_encode(abandoned, other, src_b, (VkExtent3D){1, 1, 1}), "ASTC pending abort encode");
        nvn_gpu_cmd_abort(abandoned);
        nvn_gpu_cmd second = begin_cmd();
        const VkDescriptorBufferInfo ra3 = record(second, other, src_a, 1);
        CHECK(ra2.buffer == ra3.buffer && ra3.buffer != ra.buffer, "ASTC abort returns only its own lease");
        second_buffer = ra3.buffer;
        if (!commit(second, 2)) return 0;
    }
    atomic_store(&hold_fence, 0);
    if (!bc1_fixture_wait_idle()) return 0;
    if (!scratch_off && !fallback) {
        nvn_gpu_cmd next = begin_cmd();
        const VkDescriptorBufferInfo rx = record(next, other, src_b, 1);
        CHECK(rx.buffer == ra.buffer || rx.buffer == second_buffer, "ASTC fence retirement makes a lease reusable");
        nvn_gpu_cmd_abort(next);
        CHECK(atomic_load(&war_edges) - war_before == 2, "ASTC payload WAR edge missing");
    }
    const unsigned expected_fills = scratch_off ? 0 : (fallback ? 1 : 6);
    CHECK(atomic_load(&fills) - fills_before == expected_fills, "ASTC header clear count");
    const uint8_t *readback = buf_cpu(rb);
    static const uint8_t zero[PAYLOAD];
    CHECK(!memcmp(readback, zero, PAYLOAD), "ASTC header clear removes preceding transparent marker");
    CHECK(memcmp(readback + PAYLOAD, readback + 2 * PAYLOAD, PAYLOAD) != 0, "ASTC payloads exercise distinct blocks");
    if (scratch_off) memcpy(expect, readback + PAYLOAD, 2 * PAYLOAD);
    else CHECK(!memcmp(expect, readback + PAYLOAD, 2 * PAYLOAD), "ASTC image payload byte parity");

    nvn_gpu_buf_release(src_a, NULL, NULL);
    nvn_gpu_buf_release(src_b, NULL, NULL);
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_tex_release(a);
    nvn_gpu_tex_release(b);
    nvn_gpu_tex_release(other);
    if (!scratch_off && !fallback) {
        CHECK(device_allocs - allocs_before == 2, "ASTC two overlapping leases need two device allocations");
        CHECK(maps == maps_before, "ASTC scratch vkMapMemory count");
    }
    printf("ASTC scratch matrix off=%d oom=%d creates=%u allocs=%u maps=%u fills=%u war=%u bytes=%d\n",
           scratch_off, fallback, creates, device_allocs - allocs_before, maps - maps_before,
           atomic_load(&fills) - fills_before, atomic_load(&war_edges) - war_before, 2 * PAYLOAD);
    return 1;
}

static void oversize(const uint8_t expect[2 * PAYLOAD]) {
    nvn_gpu_buf input = make_buf(BIG_BLOCKS * 8, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rb = make_buf(BIG_BLOCKS * PAYLOAD, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_tex tex = make_tex(BIG_SIDE, BIG_SIDE, NVN_FORMAT_RGBA32UI, NVN_GPU_TEX_SAMPLED);
    if (!input || !rb || !tex) return;
    uint32_t *words = (uint32_t *)buf_cpu(input);
    for (unsigned i = 0; i < BIG_BLOCKS; i++) {
        words[2 * i] = 0x07e0f800u;
        words[2 * i + 1] = 0;
    }
    const unsigned prev_attempts = attempts, prev_fills = atomic_load(&fills);
    nvn_gpu_cmd c = begin_cmd();
    const VkDescriptorBufferInfo large = record(c, tex, input, BIG_SIDE);
    CHECK(large.buffer && bc1_fixture_mapped(large.buffer), "ASTC 16 MiB plus header takes the original arena");
    read_payload(c, tex, rb, BIG_SIDE, 0);
    if (!commit(c, 3) || !bc1_fixture_wait_idle()) return;
    CHECK(prev_attempts == attempts && prev_fills == atomic_load(&fills), "ASTC oversize must bypass scratch completely");
    unsigned different = 0;
    for (unsigned i = 0; i < BIG_BLOCKS; i++)
        different += memcmp(buf_cpu(rb) + (size_t)i * PAYLOAD, expect + PAYLOAD, PAYLOAD) != 0;
    CHECK(!different, "ASTC oversize payload mismatches=%u", different);
    printf("ASTC scratch oversize=%llu payload=%u mismatches=%u\n",
           (unsigned long long)large.range, BIG_BLOCKS * PAYLOAD, different);
    c = begin_cmd();
    const VkDescriptorBufferInfo small = record(c, tex, input, 1);
    const VkDescriptorBufferInfo grown = record(c, tex, input, 129);   // 输出跨过 256 KiB 桶
    CHECK(small.buffer && grown.buffer && small.buffer != grown.buffer &&
          bc1_fixture_mapped(small.buffer) == 0 && bc1_fixture_mapped(grown.buffer) == 0,
          "ASTC growth retains the old device buffer until the fence");
    if (commit(c, 4) && bc1_fixture_wait_idle()) {
        nvn_gpu_cmd next = begin_cmd();
        const VkDescriptorBufferInfo reused = record(next, tex, input, 129);
        CHECK(reused.buffer == grown.buffer, "ASTC bounded idle cache retains the largest lease");
        nvn_gpu_cmd_abort(next);
    }
    nvn_gpu_buf_release(input, NULL, NULL);
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_tex_release(tex);
}

int main(int argc, char **argv) {
    const int full = argc == 1;
    const int oom = argc == 2 && !strcmp(argv[1], "--oom");
    char why[256];
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "ASTC scratch fixture device: %s\n", why);
        return 2;
    }
    printf("device: %s ASTC_LDR=%u\n", g_dev.properties.deviceName, g_dev.core_features.textureCompressionASTC_LDR);
    g_desc.host_device = &g_dev;
    g_desc.app_label = "bc1-astc-scratch";
    g_fence_held = fence_held;
    uint8_t expect[2 * PAYLOAD] = {0};
    nvn_gpu_err err = {0};
    for (scratch_off = 1; scratch_off >= 0; scratch_off--) {
        if (!open_backend() || !bc1_fixture_open() || !matrix(expect, !scratch_off && oom)) {
            atomic_store(&hold_fence, 0);
            return 2;
        }
        if (!scratch_off && full) oversize(expect);
        const int dq = getenv("S2A_TEST_NVK_DQ") != NULL;
        const unsigned long long records = nvn_vk_dbg_dq_recs();
        CHECK((records != 0) == dq, "ASTC scratch DQ=%d records=%llu", dq, records);
        if (!OK(nvn_gpu_close(5000000000ull, &err))) {
            fprintf(stderr, "ASTC scratch close: %s\n", err.why);
            return 2;
        }
        CHECK(creates == atomic_load(&destroys), "ASTC scratch close zero live buffers");
        printf("ASTC scratch close dq=%d off=%d records=%llu creates=%u destroys=%u\n",
               dq, scratch_off, records, creates, atomic_load(&destroys));
    }
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "ASTC scratch fixture device destroy");
    printf("ASTC scratch failures=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
