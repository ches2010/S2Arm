// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location = 0) in vec2 vertex;
layout(location = 2) in vec4 instance;
void main() { gl_Position = vec4(vertex + instance.xy, 0., 1.); }
