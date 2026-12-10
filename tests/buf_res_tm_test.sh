#!/usr/bin/env bash
# 门禁只看：graphics/nvn/replay/rp_buf.c graphics/nvn/tests/t_buf_res_tm.c graphics/nvn/tests/buf_res_tm_mutation_test.py tests/buf_res_tm_test.sh
set -euo pipefail
cd "$(dirname "$0")/.."
python3 graphics/nvn/tests/buf_res_tm_mutation_test.py "$@"
