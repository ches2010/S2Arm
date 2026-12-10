# 宿主用例编入 HLE 地址表，独立核对 TLS 备忘、同址复用和并发。
NATIVE_TEST_OWN += nvn_ga2ca_memo

.PHONY: native-test-nvn_ga2ca_memo
native-test-nvn_ga2ca_memo:
	CC="$(CC)" python3 graphics/nvn/tests/ga2ca_memo_test.py --mutations

TEST_TARGETS += native-test-nvn_ga2ca_memo
