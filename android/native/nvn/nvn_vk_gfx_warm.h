// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

#include "nvn_backend.h"

struct nvk_gfx_warm_plan;
int nvk_gfx_warm_begin(struct nvk_gfx_warm_plan **out, int (*stopping)(void *), void *user);
void nvk_gfx_warm_build(struct nvk_gfx_warm_plan *plan, size_t index);
void nvk_gfx_warm_finished(struct nvk_gfx_warm_plan *plan);
void nvk_gfx_warm_persist(struct nvk_gfx_warm_plan *plan);
void nvk_gfx_warm_end(struct nvk_gfx_warm_plan *plan);

// Caller pins both shader handles. The backend never installs or returns a pipeline.
// Both calls honor pipe-call admission during device teardown.
int nvn_gpu_vk_gfx_warm_supported(void);
nvn_gpu_rc nvn_gpu_vk_gfx_warm_pipeline(const nvn_gpu_pipe_desc *desc, int require_nan_guard, nvn_gpu_err *err);
