#!/usr/bin/env bash
# 门禁只看：graphics/nvn/replay/rp_res.c graphics/nvn/tests/t_res_tls.c graphics/nvn/tests/res_tls_mutation_test.py tests/res_tls_test.sh
set -euo pipefail
cd "$(dirname "$0")/.."
python3 graphics/nvn/tests/res_tls_mutation_test.py "$@"
