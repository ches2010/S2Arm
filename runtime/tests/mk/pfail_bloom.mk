# 生产绘制与前瞻的失败筛选，用后端替身计数。源码插桩和变异只发生在临时副本。
NATIVE_TEST_OWN += pfail_bloom
.PHONY: native-test-pfail_bloom
native-test-pfail_bloom:
	CC="$(CC)" python3 graphics/nvn/tests/pfail_bloom_mutation_test.py
TEST_TARGETS += native-test-pfail_bloom
