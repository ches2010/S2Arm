#!/usr/bin/env bash
# 门禁只看：graphics/nvn/replay/rp_draw.c graphics/nvn/tests/draw_prep_fixture.c graphics/nvn/tests/draw_prep_mutation_test.py tests/rp_draw_prep_test.sh
# Python 入口在预期反例前后输出「【负对照开始】」「【负对照结束】」。
set -euo pipefail
cd "$(dirname "$0")/.."
python3 graphics/nvn/tests/draw_prep_mutation_test.py "$@"
