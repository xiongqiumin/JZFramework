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
#     (浏览器不能开监听); JZNet 包协议的加密用纯 C++ 的 SHA256 + ChaCha20-Poly1305
#     (JZCore/crypto/JZPortableCrypto.*, wasm 下经 JZWebCrypto.cpp 接到 JZCrypto 的接口上);
#   * 未纳入: JZHttpServer/JZJSEngine(依赖 mongoose/quickjs/系统 OpenSSL)、
#     JZCv(OpenCV + ONNX Runtime)、JZAudio/JZCamera/... (平台设备)。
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
