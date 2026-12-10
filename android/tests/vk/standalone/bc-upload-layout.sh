#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行，单跑用 --bc-upload-layout。
set -euo pipefail
exec bash "$(dirname "$0")/bc-desc-pool.sh" --upload-layout
