#!/usr/bin/env bash
# 门禁只看：android/native/gfx_plat/nvk_shader.c android/tests/shader_input_sig_test.c android/tests/nvk_shader_pool_test.c android/tests/nvk_shader_pool_test.py tests/android_shader_input_sig_test.sh
# Python 入口在预期反例前后输出「【负对照开始】」「【负对照结束】」。
set -euo pipefail
cd "$(dirname "$0")/.."
python3 android/tests/nvk_shader_pool_test.py --input-sig mutants
