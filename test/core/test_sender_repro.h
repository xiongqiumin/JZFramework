#pragma once

class JZTest;

// 崩溃根因回归: 跨线程异步信号槽里 sender() 必须非空
// 见 test/core/test_sender_repro.cpp 的说明(agent_cli_server 的
// JZNetServer::onClientPackReceive+0x1A 崩溃)。
void test_JZSenderRepro(JZTest *test);
