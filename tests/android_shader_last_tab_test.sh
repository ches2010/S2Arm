#!/usr/bin/env bash
# 门禁只看：android/native/gfx_plat/nvk_shader.c android/tests/nvk_shader_last_tab_test.* android/tests/nvk_shader_pool_test.*
set -euo pipefail
cd "$(dirname "$0")/.."
"${PYTHON:-python3}" android/tests/nvk_shader_last_tab_test.py
