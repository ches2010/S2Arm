// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location = 0) out vec4 color;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    int i = gl_SampleID;
    color = vec4(20 + 11 * p.x + 8 * i, 30 + 13 * p.y + 4 * i,
                 10 + 3 * p.x + 5 * p.y + 12 * i, 224 + 4 * i) / 255.0;
}
