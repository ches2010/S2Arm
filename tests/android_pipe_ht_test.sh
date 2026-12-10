#!/usr/bin/env bash
# 门禁只看：android/native/nvn/backend_vulkan.c android/tests/pipe_ht_fixture.inc android/tests/pipe_ht_test.py tests/android_pipe_ht_test.sh
# Python 测试在预期反例前后输出「【负对照开始】」「【负对照结束】」。
set -euo pipefail
cd "$(dirname "$0")/.."
python3 android/tests/pipe_ht_test.py "$@"
