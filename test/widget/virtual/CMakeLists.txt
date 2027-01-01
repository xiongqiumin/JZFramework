# 不创建真实窗口; 目前不从 ctest 跑(exe 仍保留供手动运行)。
# ⚠ main.cpp 用 JZVirtualProcess (在 jz_virtual_process 里, 其源文件要 <windows.h>) 且
#   POST_BUILD 要拷 widget/dist —— 非 Windows 下 jz_virtual_process 是空库(缺 JZVirtualProcess
#   符号)且 dist 未必生成 ⇒ 整个测试只在 Windows 编。
if(WIN32)
add_executable(test_virtual_device main.cpp)
target_link_libraries(test_virtual_device JZFramework)
# 虚拟桌面 (虚拟显示器 + 窗口管理器) 在 binary/virtual_device, 是应用侧的库;
# 虚拟进程 (一个窗口一个线程 + 一份 JS 运行时) 在 jz_virtual_process (它拉一整套运行时源文件)
target_link_libraries(test_virtual_device jz_virtual_process)

# ⚠ jz_virtual_process 里编着"**编入 ONNX Runtime**"版的 __jz.onnx，而 jz_onnx_enable 是
#   **属性式**接线、不随库传播 ⇒ 最终 exe 必须自己再接一次，否则链接期 OrtGetApiBase 未解析。
#   与 binary/virtual_device 的 virtual_device exe、code_runtime 同款。
jz_onnx_enable(test_virtual_device)
# 末段用例在引擎里 new 控件/窗口(验证"JS 建的窗口也是虚拟的"), 控件类层靠它定位:
# widget/dist/index.js 是引擎按 libraryDir 加载的包(见 JZJSEngine 的 builtinModules)。
set(JZ_JS_WRAPPER_DIR "${CMAKE_SOURCE_DIR}/JZJSEngine/js_wrapper")
target_compile_definitions(test_virtual_device PRIVATE JZ_JS_WRAPPER_DIR="${JZ_JS_WRAPPER_DIR}")

# 虚拟进程里的引擎是**按 exe 目录**找 JS 包 (JZEngineRuntime: <appDir>/js_wrapper/...),
# 所以把控件类层按**与源码同构的位置**部署到测试 exe 边上(<exe>/js_wrapper/widget/dist)——
# 与 code_agent 那边 copy_jz_js 铺的 js_wrapper 树同一套约定(本测试没有 jz_engine/部署树,
# 所以自带自己需要的那一个包)。
add_custom_command(TARGET test_virtual_device POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${JZ_JS_WRAPPER_DIR}/widget/dist"
            "$<TARGET_FILE_DIR:test_virtual_device>/js_wrapper/widget/dist"
    COMMENT "Deploy widget JS class layer next to test_virtual_device.exe (js_wrapper/widget/dist)")

# 不创建真实窗口; 目前不从 ctest 跑(exe 仍保留供手动运行)
endif()

