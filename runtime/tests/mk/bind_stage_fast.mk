# native-test-bind_stage_fast：阶段快退、沿用计数、DRV0 前缀与 DRV2 槽覆盖。
.PHONY: native-test-bind_stage_fast
native-test-bind_stage_fast:
	CC="$(CC)" python3 graphics/nvn/tests/bind_stage_fast_test.py
TEST_TARGETS += native-test-bind_stage_fast
