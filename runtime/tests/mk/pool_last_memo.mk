# native-test-pool_last_memo：池最近命中的跨页计数、代际和嵌套区间变异。
.PHONY: native-test-pool_last_memo
native-test-pool_last_memo:
	CC="$(CC)" python3 graphics/nvn/tests/dirty_span_memo_mutation_test.py pool-last
TEST_TARGETS += native-test-pool_last_memo
