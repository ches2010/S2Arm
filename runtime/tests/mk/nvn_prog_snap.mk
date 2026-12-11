# 生产程序快照的宿主夹具与定点变异，无需 GPU。
NATIVE_TEST_OWN += nvn_prog_snap
.PHONY: native-test-nvn_prog_snap
native-test-nvn_prog_snap:
	CC="$(CC)" python3 graphics/nvn/tests/prog_snap_mutation_test.py
TEST_TARGETS += native-test-nvn_prog_snap
