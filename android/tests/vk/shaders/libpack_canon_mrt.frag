// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location = 1) out vec4 base;
layout(location = 3) out vec4 velocity;
void main() {
    base = vec4(1., 0., 0., 1.);
    velocity = vec4(0., 1., 0., 1.);
}
