# native-test-exec_list_fastpath：有 / 无 epoch 平台入口、并发发布、正常与坏记录退出的绘制账。
.PHONY: native-test-exec_list_fastpath
native-test-exec_list_fastpath:
	CC="$(CC)" python3 graphics/nvn/tests/exec_list_fastpath_test.py
TEST_TARGETS += native-test-exec_list_fastpath
