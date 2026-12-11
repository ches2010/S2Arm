// Vulkan 驱动管线缓存（VkPipelineCache）的落盘/恢复文件层。
//
// 目的（方案 §8.5.11）：进程内 VkPipelineCache 只在本次会话有效，重开一局所有管线
// 都要重新让驱动编译。这里把驱动返回的 cache 数据原子写到应用私有目录，下次用
// initialData 恢复；是否命中仍由驱动按 pipeline create info（含 SPIR-V）判断。
//
// 隔离：文件名带 pipelineCacheUUID（设备+驱动），并带头里的格式版本；不同驱动/不同
// 缓存格式不会互读。损坏（magic/版本/长度/SHA-256 不符、短读、超上限）一律拒绝，
// 当作没有缓存，绝不把坏数据交给驱动。
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVK_DRIVER_CACHE_MAGIC 0x53324150u   // "S2AP" little-endian
#define NVK_DRIVER_CACHE_VERSION 1u
#define NVK_DRIVER_CACHE_MAX (64u << 20)     // 64 MiB：超过就不落盘/不加载
#define NVK_DRIVER_CACHE_NAME 64

#define NVK_PIPELINE_CACHE_HEADER_BYTES 32u

struct nvk_driver_cache_status {
    uint64_t epoch, created, committed;
    size_t loaded_bytes, saved_bytes, live_bytes;
    uint8_t uuid[16], saved_digest[32];
    int persistent, partial, saving;
};
// 成功返回 1。measure=0 不向驱动取数，只读已有回执。
int nvn_gpu_vk_pipe_cache_status(struct nvk_driver_cache_status *out, int measure);
void nvn_gpu_vk_pipe_cache_flush(uint64_t deadline);
// Backend writer notification. A null previous digest denotes the first complete lineage.
// This runs outside the backend cache lock, before the writer reports completion.
void nvk_shader_driver_cache_saved(uint64_t epoch, uint64_t generation,
                                   const uint8_t previous[32], const uint8_t digest[32], int continued);


static inline int nvk_driver_cache_blob_complete(const struct nvk_driver_cache_status *cache) {
    const uint8_t empty[sizeof cache->saved_digest] = {0};
    return cache->persistent && !cache->partial &&
           cache->saved_bytes > NVK_PIPELINE_CACHE_HEADER_BYTES && cache->saved_bytes <= NVK_DRIVER_CACHE_MAX &&
           memcmp(cache->saved_digest, empty, sizeof empty) != 0;
}

// 回执只适用于驱动实际载入的完整快照。局内写回更换摘要后重新判冷。
static inline int nvk_driver_cache_loaded_complete(const struct nvk_driver_cache_status *cache) {
    return cache->epoch && !cache->committed && cache->loaded_bytes == cache->saved_bytes &&
           nvk_driver_cache_blob_complete(cache);
}

// <uuid 32 hex>-v<版本>.bin；uuid 为 VkPhysicalDeviceProperties.pipelineCacheUUID。
int nvk_driver_cache_name(const uint8_t uuid[16], char out[NVK_DRIVER_CACHE_NAME]);

// 读：成功返回 0，*data = malloc 的负载（调用方 free），*size = 负载字节数。
// partial 可为 NULL；有效时返回该文件是否为驱动裁剪的部分快照。
// 文件不存在返回 1（不是错误）；损坏/超限返回负数并写 why。
int nvk_driver_cache_read(const char *dir, const uint8_t uuid[16], void **data, size_t *size, int *partial,
                          char *why, size_t why_size);

// 核对当前磁盘完整快照仍是已确认的旧负载。流式校验，不额外分配整个 blob。
int nvk_driver_cache_matches(const char *dir, const uint8_t uuid[16], size_t size, const uint8_t digest[32]);

// 写：先写同目录临时文件并 fsync，再 rename 原子替换；失败返回负数并写 why。
// size 为 0 或超过上限直接拒绝（空缓存没有恢复价值）。
// 裁剪快照携带经 SHA-256 校验的 partial 位；完整快照沿用 v1 格式。
int nvk_driver_cache_write(const char *dir, const uint8_t uuid[16], const void *data, size_t size, int partial,
                           char *why, size_t why_size);

#ifdef __cplusplus
}
#endif
