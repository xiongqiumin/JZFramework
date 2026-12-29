# 核心功能测试
add_executable(test_core
    test_core.cpp
    test_process.cpp
    test_thread.cpp
    test_mutexpointer.cpp
    test_rwlock.cpp
    test_sender_repro.cpp)
target_link_libraries(test_core JZFramework)
# 同一份 test_sender_repro.cpp 编进 test_core 时不要它的 main(回归用例模式)
target_compile_definitions(test_core PRIVATE JZ_SENDER_REPRO_NO_MAIN)

# 崩溃根因复现程序: 跨线程异步信号槽里 sender() 返回 nullptr
# 见 test/core/test_sender_repro.cpp 顶部说明(对应 agent_cli_server 的
# JZNetServer::onClientPackReceive+0x1A 崩溃)。用法: test_sender_repro [1|2|3]
add_executable(test_sender_repro
    test_sender_repro.cpp)
target_link_libraries(test_sender_repro JZFramework)

# 基础组件基准测试 (独立 exe)
add_executable(test_benchmark
    test_benchmark.cpp)
target_link_libraries(test_benchmark JZFramework)

# IO 相关基准测试 (独立 exe): msleep / JZTimer / JZFile / JZDir / md5
add_executable(test_benchmark_io
    test_benchmark_io.cpp)
target_link_libraries(test_benchmark_io JZFramework)

# JZProcess 已并入 test_core (test_process.cpp -> test_JZProcess), 不再单开目标。

# JZSharedMemory 独立测试 (独立 exe): 含跨进程 attach(起自己当子进程)
add_executable(test_sharedmem
    test_sharedmem.cpp)
target_link_libraries(test_sharedmem JZFramework)

# ---- ctest 注册: 仅含通过判定的功能用例 (test_benchmark* 为无断言基准程序, 不注册) ----
add_test(NAME core.test_core COMMAND test_core)
set_tests_properties(core.test_core PROPERTIES TIMEOUT 720)
