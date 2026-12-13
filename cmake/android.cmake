# =============================================================================
# JZFramework —— Android 构建分支 (未编译验证: 本机无 NDK)
#
# 由根 CMakeLists.txt 在 project() 与 C++ 标准之后 include:
#     if(BUILD_ANDROID)
#         include("${CMAKE_CURRENT_LIST_DIR}/cmake/android.cmake")
#         return()          # ← 必须由**根**文件 return, 这里 return 只退出本 include 文件
#     endif()
#
# 用法(需要 Android NDK, 路径按本机实际改):
#   cmake -S . -B build_android -G Ninja `
#     -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake `
#     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 -DBUILD_ANDROID=ON
#   cmake --build build_android
#
# 构建范围: JZCore / JZJson / JZXml / JZWidget / JZCrashReport (静态库, 由宿主 APK 链接)
#   * JZCore: JZAndroidThread (业务线程, 自泵 processEvents + dealPaint);
#   * JZWidget/android: JNI 桥 + UI 线程 JZAndroidRenderBackend + proxy 后端;
#   * JZCrashReport: JZCrashReportAndroid.cpp(sigaction + bionic backtrace,
#     落盘 <应用数据目录>/crash; Post 上报器因依赖 JZNet 而未纳入)。
#
# 线程/渲染模型 (与 WASM -pthread 同构):
#   · 业务线程(JZAndroidThread) doPaint 产出 JZLayer -> JZAndroidMainThreadRenderBackend
#     同步交给 UI 线程 -> JZAndroidRenderBackend 经 JNI 调 Java JZCanvas2D 回放;
#   · UI 线程由 Choreographer 每帧 nativeFrame() 驱动, 只做回放 + 输入投递。
#
# Java 桥接层 (android/java/com/jz/framework/*.java):
#   JZActivity / JZSurfaceView / JZNative / JZCanvas2D —— 由 Android 工程(javac/d8/aapt2)
#   编译打包, 不在 CMake 里编; so 名必须是 JZFrameworkAndroid(JZNative 的 System.loadLibrary)。
#   本机只有最小 SDK 组件(见 docs/mobile-ui-design.md §11), 无完整 NDK, 故未编译验证。
#
# 未纳入: JZNet/JZHttpServer/JZJSEngine、JZAudio/JZCamera/... (平台设备)。
# =============================================================================
# 由根 CMakeLists.txt 的 -DBUILD_ANDROID=ON 打开; 这里再判一次, 让本文件单独被
# include 时也不会误伤主构建。
if(NOT BUILD_ANDROID)
    return()
endif()

if(NOT ANDROID)
    message(FATAL_ERROR
        "-DBUILD_ANDROID=ON 必须配 Android NDK 工具链(CMAKE_TOOLCHAIN_FILE=android.toolchain.cmake)。")
endif()

# Android 侧没有 DLL 那一套: 静态库, 最终由宿主 APK 链进去。
# 必须 FORCE: JZFramework.cmake 里该选项默认 ON。
set(JZFRAMEWORK_DYNAMIC OFF CACHE BOOL "Build JZFramework as a static lib (android)" FORCE)

include("${CMAKE_CURRENT_LIST_DIR}/../JZFramework.cmake")

# JZCrashReport 默认依赖 "JZCore;JZNet"(Post 上报器需要 JZNetworkAccessManager),
# Android 构建未纳入 JZNet, 且 JZCrashReport.cmake 在 ANDROID 分支已去掉 Post.cpp,
# 所以这里把依赖缩到 JZCore, 避免 jzframework_use_modules 递归拉进 JZNet。
set(MODULE_DEPENDS_JZCrashReport "JZCore")

jzframework_use_modules(JZCore JZJson JZXml JZWidget JZCrashReport)

message(STATUS "[JZFramework-android] 模块: ${JZFRAMEWORK_ADDED_MODULES} | JNI bridge + UI-thread Canvas2D backend | 未编译验证")

# ---------------------------------------------------------------------------
# install (android): 静态库 + 公共头 + CMake package + jz_proto.py
#   cmake --install build_android --prefix <prefix>
#   (Android 工程仍需在外部用 Gradle/JNI 把静态库链成名为 JZFrameworkAndroid 的 so)
# ---------------------------------------------------------------------------
include(CMakePackageConfigHelpers)

install(TARGETS JZFramework
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib)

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
install(PROGRAMS "${JZFRAMEWORK_ROOT_DIR}/tools/jz_proto.py" DESTINATION bin)

set(JZ_INSTALL_MODULE_DEFS "")
foreach(_jz_mod ${JZFRAMEWORK_ADDED_MODULES})
    string(APPEND JZ_INSTALL_MODULE_DEFS "HAS_${_jz_mod};")
endforeach()
unset(_jz_mod)

set(JZ_INSTALL_JZGAME_STATIC FALSE)
set(JZ_HAS_APPMIN FALSE)   # android 无 Win32 GUI 入口
configure_package_config_file(
    "${JZFRAMEWORK_ROOT_DIR}/cmake/JZFrameworkConfig.cmake.in"
    "${CMAKE_BINARY_DIR}/JZFrameworkConfig.cmake"
    INSTALL_DESTINATION "lib/cmake/JZFramework")
install(FILES "${CMAKE_BINARY_DIR}/JZFrameworkConfig.cmake"
    DESTINATION "lib/cmake/JZFramework")

message(STATUS "[JZFramework-android] install: 静态库 + 头 + package + jz_proto.py -> <prefix>")
