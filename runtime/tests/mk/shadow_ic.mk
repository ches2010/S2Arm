# 宿主回放的池镜像查找计数、清理负对照与并发读/销毁夹具。
NATIVE_TEST_OWN += shadow_ic
.PHONY: native-test-shadow_ic
native-test-shadow_ic:
	CC="$(CC)" python3 graphics/nvn/tests/shadow_ic_mutation_test.py
TEST_TARGETS += native-test-shadow_ic
