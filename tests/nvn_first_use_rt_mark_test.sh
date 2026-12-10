#!/usr/bin/env bash
# 门禁只看：graphics/nvn/gfx/nvn/nvn_first_use.c android/tests/nvn_first_use_test.c android/tests/first_use_rt_mark_mutation_test.py tests/nvn_first_use_rt_mark_test.sh
# Python 入口在预期反例前后输出「【负对照开始】」「【负对照结束】」。
set -euo pipefail
cd "$(dirname "$0")/.."
python3 android/tests/first_use_rt_mark_mutation_test.py "$@"
