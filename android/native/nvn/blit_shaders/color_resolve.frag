// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(set = 0, binding = 0) uniform sampler2DMS source_image;
layout(push_constant) uniform CopyRect {
    ivec2 source_begin;
    ivec2 source_end;
    ivec2 target_begin;
    ivec2 target_size;
} rect;
layout(location = 0) out vec4 color;

void main() {
    // NVN 的 MSAA 变换按目标纹素中心挑一个源纹素，再平均其全部样本。
    // 交换源端点后仍用正向比率，避免负数整数除法向零截断。
    uvec2 center = 2u * uvec2(ivec2(gl_FragCoord.xy) - rect.target_begin) + 1u;
    ivec2 span = rect.source_end - rect.source_begin;
    uvec2 doubled_size = 2u * uvec2(rect.target_size);
    uvec2 position = mix(center, doubled_size - center, lessThan(span, ivec2(0)));
    ivec2 coord = min(rect.source_begin, rect.source_end) + ivec2(position * uvec2(abs(span)) / doubled_size);
    int samples = textureSamples(source_image);
    vec4 sum = vec4(0.0);
    for (int i = 0; i < samples; ++i)
        sum += texelFetch(source_image, coord, i);
    color = sum / float(samples);
}
