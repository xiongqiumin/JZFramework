# ---------------------------------------------------------------------------
# JS 引擎测试: 一个区域一个 exe / 一条 ctest
#
#   test_jsengine 一个进程内顺序跑全部用例(含 computer-use), 模式同 test/net:
#   一个 main、一个 JZApplication、一次 jzco_init, 各用例只负责自己的断言。
#   保留 test_jsengine <case> 的手动入口, 方便单跑定位。
# ---------------------------------------------------------------------------
file(TO_CMAKE_PATH "${CMAKE_SOURCE_DIR}/JZJSEngine/js_wrapper" JZ_JS_WRAPPER_DIR)

add_executable(test_jsengine
    main.cpp
    test_jsengine.cpp
    test_jsnet.cpp
    test_jssqlite.cpp
    test_jsmodbus.cpp
    test_jsworker.cpp)
target_link_libraries(test_jsengine JZFramework)
# 让用例能按固定路径 import js_wrapper 的编译产物(net/sqlite/modbus/worker 都要)
target_compile_definitions(test_jsengine PRIVATE JZ_JS_WRAPPER_DIR="${JZ_JS_WRAPPER_DIR}")

# 以下 UI / computer-use 用例需要自绘 UI(JZWidget) 支持, 未启用该模块时整个跳过。
if(HAS_JZWidget)
    target_sources(test_jsengine PRIVATE
        test_jsui.cpp
        test_load_ui.cpp
        ${JZFRAMEWORK_ROOT_DIR}/binary/agent_cli/desktop/JZScreenShot.cpp)
    target_include_directories(test_jsengine PRIVATE ${JZFRAMEWORK_ROOT_DIR}/binary/agent_cli/desktop)
    target_link_libraries(test_jsengine jz_virtual_device)
    target_compile_definitions(test_jsengine PRIVATE
        JZ_TEST_HAS_WIDGET=1
        JZ_TEST_LOAD_UI_BASIC="${CMAKE_CURRENT_BINARY_DIR}/data/basic_window.xml"
        JZ_TEST_LOAD_UI_MENUBAR="${CMAKE_CURRENT_BINARY_DIR}/data/main_menubar.xml"
        JZ_TEST_LOAD_UI_CONTAINERS="${CMAKE_CURRENT_BINARY_DIR}/data/containers.xml")
    # 把 UI 描述资源拷到构建目录, 供 uiLoader.loadFile 测试
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/timer_ui.xml
                   ${CMAKE_CURRENT_BINARY_DIR}/timer_ui.xml COPYONLY)
    file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/data DESTINATION ${CMAKE_CURRENT_BINARY_DIR})
    # computer-use (JZComputerUse.h 引 <windows.h>, 目前只有 Win32 实现):
    # 非 Windows 跳过 jscu 用例 (JZ_TEST_HAS_CU 不定义 -> main.cpp 的 kCases 不含它)。
    if(WIN32)
        target_sources(test_jsengine PRIVATE
            test_jscu.cpp
            ${JZFRAMEWORK_ROOT_DIR}/JZJSEngine/JZJSComputerUseModule.cpp
            ${JZFRAMEWORK_ROOT_DIR}/JZComputerUse/JZComputerUse.cpp)
        target_compile_definitions(test_jsengine PRIVATE JZ_TEST_HAS_CU=1)
    endif()
endif()

# ---- ctest: 一个区域一条, 进程内跑全部用例 ----
add_test(NAME jsengine.test_jsengine COMMAND test_jsengine)
set_tests_properties(jsengine.test_jsengine PROPERTIES TIMEOUT 1800 LABELS "slow")
