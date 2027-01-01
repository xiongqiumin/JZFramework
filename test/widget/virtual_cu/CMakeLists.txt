# 整条链路: computer-use -> 虚拟桌面 -> 应用。
# 不建任何真实窗口; 目前不从 ctest 跑(exe 仍保留供手动运行)。
#
# 注: JZComputerUse 目前只在 code_agent 的 runtime 里编 (它依赖 JZScreenShot 抓屏/编码),
#     这里显式带上这两个源文件 —— 与 binary/code_agent/runtime/CMakeLists.txt 同一套依赖。
# ⚠ JZComputerUse.h / main.cpp 引 <windows.h> (CU 只有 Win32 实现) ⇒ 只在 Windows 编。
if(WIN32)
add_executable(test_cu_virtual
    main.cpp
    ${JZFRAMEWORK_ROOT_DIR}/JZComputerUse/JZComputerUse.cpp
    ${JZFRAMEWORK_ROOT_DIR}/binary/agent_cli/desktop/JZScreenShot.cpp)

target_include_directories(test_cu_virtual PRIVATE ${JZFRAMEWORK_ROOT_DIR}/binary/agent_cli/desktop)
target_link_libraries(test_cu_virtual JZFramework)
# 虚拟桌面 (JZComputerUse::setVirtualDesktop 用的就是它)
target_link_libraries(test_cu_virtual jz_virtual_device)
endif()

