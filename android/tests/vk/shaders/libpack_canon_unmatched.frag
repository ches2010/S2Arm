// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location = 7) in vec4 unmatched;
layout(location = 0) out vec4 color;
void main() { color = unmatched; }
