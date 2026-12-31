# 核心功能测试
# JZRegExpU8 现在是一份实验产物, 放在 build/regex_bench/JZRegExpU8/ (不进版本库)。
# 目录在就把它编进 test_core 一起测(定义 JZ_HAVE_REGEXP_U8 打开用例); 不在就跳过,
# 保证干净 clone 能编译。
set(JZRegExpU8_DIR "${JZFRAMEWORK_ROOT_DIR}/build/regex_bench/JZRegExpU8")
set(JZ_HAVE_REGEXP_U8 0)
if(EXISTS "${JZRegExpU8_DIR}/jz_libregexp.c")
    set(JZ_HAVE_REGEXP_U8 1)
endif()

if(JZ_HAVE_REGEXP_U8)
    # JZRegExpU8 的引擎 + 包装(单文件 C 实现, 不依赖框架其它部分) ——
    # test_core.cpp 里的 JZRegExpU8 用例直接用它。源码在 build/regex_bench/JZRegExpU8/,
    # 那里也能单独构建(build_cmake.bat), 所以这里只把这两个源文件编进
    # test_core, 不动 JZCore.cmake。
    set(JZ_REGEXP_U8_SRC
        ${JZRegExpU8_DIR}/jz_libregexp.c
        ${JZRegExpU8_DIR}/JZRegExpU8.cpp)
endif()

add_executable(test_core
    test_core.cpp
    test_datetime.cpp
    test_process.cpp
    test_thread.cpp
    test_mutexpointer.cpp
    test_rwlock.cpp
    test_sender_repro.cpp
    ${JZ_REGEXP_U8_SRC})
if(JZ_HAVE_REGEXP_U8)
    target_include_directories(test_core PRIVATE ${JZRegExpU8_DIR})
    target_compile_definitions(test_core PRIVATE JZ_HAVE_REGEXP_U8=1)
endif()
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
