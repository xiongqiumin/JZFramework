# =============================================================================
# JZFramework —— WASM / 浏览器(Emscripten) 构建分支
#
# 由根 CMakeLists.txt 在 project() 与 C++ 标准之后 include:
#     if(BUILD_WASM)
#         include("${CMAKE_CURRENT_LIST_DIR}/cmake/wasm.cmake")
#         return()          # ← 必须由**根**文件 return, 这里 return 只退出本 include 文件
#     endif()
#
# 非 BUILD_WASM 构建时本文件第一行就 return, 对 MSVC/Windows 主构建没有任何影响。
#
# 用法(需要 Emscripten SDK, 按你的实际安装位置):
#   call <EMSDK_ROOT>\emsdk_env.bat
#   emcmake cmake -S . -B build_wasm -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_WASM=ON
#   cmake --build build_wasm
#
# 构建范围: JZCore / JZJson / JZXml / JZWidget / JZGame
#   * JZWidget 在 EMSCRIPTEN 下只编 browser/ 的三个后端(见 JZWidget.cmake), 主源列表里
#     JZWindow/JZScreen/JZAbstractTextEdit/... 还带 Win32 实现, 没有 __EMSCRIPTEN__ 分支;
#   * 所以 JZGame 目前只编到**静态库**, 链接出完整应用还缺上面那批平台分支;
#   * JZNet 已纳入: 浏览器侧传输只有 WebSocket(JZNetClient), 监听服务端只"能编不可用"
#     (浏览器不能开监听); JZNet 包协议的加密走 JZCore 内置 SHA256 + ChaCha20-Poly1305
#     (JZCore/crypto/JZSha256.cpp / JZChaCha20Poly1305.cpp 在无 OpenSSL 时用
#      JZPortableCrypto.*, 与原生 EVP 实现逐字节一致);
#   * 未纳入: JZHttpServer/JZJSEngine(依赖 mongoose/quickjs/系统 OpenSSL)、
#     JZAudio/JZCamera/... (平台设备)。
# =============================================================================
# 由根 CMakeLists.txt 的 -DBUILD_WASM=ON 打开; 这里再判一次, 让本文件单独被
# include 时也不会误伤主构建。
if(NOT BUILD_WASM)
    return()
endif()

if(NOT EMSCRIPTEN)
    message(FATAL_ERROR
        "-DBUILD_WASM=ON 必须配 Emscripten 工具链(emcmake)。正确用法:\n"
        "  emcmake cmake -S . -B build_wasm -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_WASM=ON")
endif()

# 浏览器侧没有 DLL 那一套: 静态库, 最终由宿主 exe 链成 .wasm/.js。
# 必须 FORCE: JZFramework.cmake 里该选项默认 ON。
set(JZFRAMEWORK_DYNAMIC OFF CACHE BOOL "Build JZFramework as a static lib (wasm)" FORCE)

# 主工程靠 MSVC 的 /utf-8 保证源码按 UTF-8 解析; emcc 默认就是 UTF-8, 无需额外开关。

# JZWidget/browser 的后端用 embind(<emscripten/val.h>), 它硬性要求 C++17
# (报 "embind requires -std=c++17 or newer")。主工程仍是 C++14, 这里只影响 wasm 分支。
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 双线程: main() 跑在 worker(PROXY_TO_PTHREAD), 浏览器主线程只做 DOM/Canvas 回放。
# 业务循环 JZWebThread::run() 在 worker 上阻塞等待, 主线程不能阻塞。
# 同步原语(JZMutex/JZConditionVariable)与 JZThread 都走 std/pthread(见 JZGlobal.h)。
# 浏览器侧要求 SharedArrayBuffer: 部署页面必须带 COOP/COEP 头, 否则 pthread 起不来。
add_compile_options(-pthread)
add_link_options(-pthread -sPROXY_TO_PTHREAD=1 -sPTHREAD_POOL_SIZE=4)

include("${CMAKE_CURRENT_LIST_DIR}/../JZFramework.cmake")

jzframework_use_modules(JZCore JZJson JZXml JZWidget JZNet SHARED_MODULES JZGame)

message(STATUS "[JZFramework-wasm] 模块: ${JZFRAMEWORK_ADDED_MODULES} | JZGame(静态): ${JZ_SHARED_MODULES_BUILT}")

# ---------------------------------------------------------------------------
# wasm 宿主: JZNet 的 WebSocket 客户端(浏览器 ↔ 本机原生服务端联调, 见 test/net/ws)
#   · -pthread / -sPROXY_TO_PTHREAD 由上面的全局链接选项给: main() 跑在 worker,
#     主线程留给 DOM/WebSocket(jz_net_bridge.js 在那里跑);
#   · INVOKE_RUN=0: 页面先把桥装好再 callMain, 否则第一次 wsOpen 时 JZNet 还没定义;
#   · 产物 jznet_ws_client.{js,wasm,worker.js} 落在 <build>/bin, 由 test/net/ws/serve.py 提供页面。
# ---------------------------------------------------------------------------
set(_jz_ws_host_dir "${CMAKE_CURRENT_LIST_DIR}/../test/net/ws")
if(EXISTS "${_jz_ws_host_dir}/wasm_client_main.cpp")
    add_executable(jznet_ws_client "${_jz_ws_host_dir}/wasm_client_main.cpp")
    target_link_libraries(jznet_ws_client PRIVATE JZFramework)
    set_target_properties(jznet_ws_client PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    # -lembind: JZNetObjectBrowser 在主线程侧用 emscripten::val 调 JS 桥(val 依赖 embind 的
    # _emval_*); JZWidget 的 Canvas2D 后端也会被静态库带进来, 同样要它。
    # 桥本身由页面 <script> 引入(和 JZWidget 的 jz_browser_bridge.js 一样是"静态事实"):
    # 所有 JS 调用都已经 MAIN_THREAD_EM_ASM 落到主线程, worker 里不需要桥副本。
    target_link_options(jznet_ws_client PRIVATE
        "-lembind"
        "-sMODULARIZE=1" "-sEXPORT_NAME=JZNetWsClient"
        "-sEXPORTED_FUNCTIONS=['_main','_jz_net_on_event','_malloc','_free']"
        "-sEXPORTED_RUNTIME_METHODS=['ccall','callMain','HEAPU8']"
        "-sINVOKE_RUN=0" "-sALLOW_MEMORY_GROWTH=1")
    set_property(TARGET jznet_ws_client APPEND PROPERTY LINK_DEPENDS
                 "${_jz_ws_host_dir}/index.html")
    # 页面跟产物放同一目录: test/net/ws/serve.py 直接服务 <build>/bin 就有完整用例
    add_custom_command(TARGET jznet_ws_client POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_jz_ws_host_dir}/index.html" "${CMAKE_BINARY_DIR}/bin/index.html")
    message(STATUS "[JZFramework-wasm] JZNet WS 联调宿主: jznet_ws_client(test/net/ws)")
endif()
unset(_jz_ws_host_dir)

# ---------------------------------------------------------------------------
# install (wasm): 静态库 + 公共头 + CMake package + jz_proto.py
#   cmake --install build_wasm --prefix <prefix>
#   消费方(外部工程)同样用 find_package(JZFramework CONFIG REQUIRED) 链接静态库,
#   而不是 add_subdirectory 源码。
# ---------------------------------------------------------------------------
include(CMakePackageConfigHelpers)

install(TARGETS JZFramework
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib)

if(TARGET JZGame)
    install(TARGETS JZGame
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib)
    # JZGame 是 SHARED_MODULE, 不在 JZFRAMEWORK_ADDED_MODULES 里, 头要单独装。
    install(DIRECTORY "${JZFRAMEWORK_ROOT_DIR}/JZGame/"
        DESTINATION "include/JZFramework/JZGame"
        FILES_MATCHING
            PATTERN "*.h"
            PATTERN "*.hpp"
            PATTERN "*.inl")
endif()

foreach(_jz_mod ${JZFRAMEWORK_ADDED_MODULES})
    if(EXISTS "${JZFRAMEWORK_ROOT_DIR}/${_jz_mod}")
        install(DIRECTORY "${JZFRAMEWORK_ROOT_DIR}/${_jz_mod}/"
            DESTINATION "include/JZFramework/${_jz_mod}"
            FILES_MATCHING
                PATTERN "*.h"
                PATTERN "*.hpp"
                PATTERN "*.inl"
                PATTERN "*.inc")
    endif()
endforeach()
unset(_jz_mod)

install(FILES "${JZ_VERSION_HEADER}"
    DESTINATION "include/JZFramework/generated" OPTIONAL)
install(FILES "${CMAKE_BINARY_DIR}/generated/JZFrameworkConfig.h"
    DESTINATION "include/JZFramework/generated" OPTIONAL)

# jz_proto: 参数包生成器随 make install 一同发布 (与 Windows 主构建一致)。
install(PROGRAMS "${JZFRAMEWORK_ROOT_DIR}/tools/jz_proto.py" DESTINATION bin)

set(JZ_INSTALL_MODULE_DEFS "")
foreach(_jz_mod ${JZFRAMEWORK_ADDED_MODULES})
    string(APPEND JZ_INSTALL_MODULE_DEFS "HAS_${_jz_mod};")
endforeach()
unset(_jz_mod)

set(JZ_INSTALL_JZGAME_STATIC FALSE)
set(JZ_HAS_APPMIN FALSE)   # wasm 无 Win32 GUI 入口
if(TARGET JZGame)
    # wasm 下 JZGame 是静态库; 由 config 走 STATIC IMPORTED 分支。
    set(JZ_INSTALL_JZGAME_STATIC TRUE)
endif()

configure_package_config_file(
    "${JZFRAMEWORK_ROOT_DIR}/cmake/JZFrameworkConfig.cmake.in"
    "${CMAKE_BINARY_DIR}/JZFrameworkConfig.cmake"
    INSTALL_DESTINATION "lib/cmake/JZFramework")
install(FILES "${CMAKE_BINARY_DIR}/JZFrameworkConfig.cmake"
    DESTINATION "lib/cmake/JZFramework")

message(STATUS "[JZFramework-wasm] install: 静态库 + 头 + package + jz_proto.py -> <prefix>")
