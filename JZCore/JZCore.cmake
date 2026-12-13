set(JZCORE_SOURCES
    JZGlobal.h
    JZGlobal.cpp
	JZUtf8Iterator.h
	JZUtf8Iterator.cpp
	JZRegExp.h
	JZRegExp.cpp
    JZAllocator.h
    JZByteArray.h
    JZByteArray.cpp    
    # 只读视图(纯 header): 零拷贝地"看见"一块字节, 只读语义由类型保证
    JZByteArrayView.h
    JZDataStream.h
    JZDataStream.cpp
	JZTextStream.h
	JZTextStream.cpp
    JZDateTime.h
    JZDateTime.cpp
    JZPlatform.h
    JZPlatform.cpp    
    JZStd.h
    JZStd.cpp
    JZThread.h
    JZThread.cpp
    JZDir.h
    JZDir.cpp
    JZFileInfo.h
    JZFileInfo.cpp
    JZFile.h
    JZFile.cpp
    JZResources.h
    JZResources.cpp
    JZLog.h
    JZLog.cpp
    JZTx.h
    JZTx.cpp
    JZEvent.h
    JZEvent.cpp
    JZSignal.h
    JZSignal.cpp
    JZObject.h
    JZObject.cpp
	JZObjectPointer.h
	JZObjectPointer.cpp
	JZApplication.h
    JZApplication.cpp
    JZDriver.h
    JZDriver.cpp
    JZEventLoop.h
    JZEventLoop.cpp
    JZSemaphore.h
    JZSemaphore.cpp
    JZMutex.h
    JZMutex.cpp
    JZReadWriteLock.h
    JZReadWriteLock.cpp
    crypto/JZMd5.h
    crypto/JZMd5.cpp
    crypto/JZXorShift.h
    crypto/JZSha256.h
    crypto/JZSha256.cpp
    crypto/JZHmac.h
    crypto/JZHmac.cpp
    crypto/JZPbkdf2.h
    crypto/JZPbkdf2.cpp
    crypto/JZAes.h
    crypto/JZAes.cpp
    crypto/JZChaCha20.h
    crypto/JZChaCha20.cpp
    crypto/JZChaCha20Poly1305.h
    crypto/JZChaCha20Poly1305.cpp
    crypto/JZPortableCrypto.h
    crypto/JZPortableCrypto.cpp
    JZCrypto.cpp
    JZCrypto.h
    JZElapsedTimer.h
    JZElapsedTimer.cpp
    JZConditionVariable.h
    JZConditionVariable.cpp
    JZTimer.h
    JZTimer.cpp
    JZFixedTimer.h
    JZFixedTimer.cpp
    JZDebug.h
    JZDebug.cpp
    detail/JZDebugDetail.h
    detail/JZDebugDetail.cpp
    JZUuid.h
    JZUuid.cpp
    JZMeta.h
    JZMeta.cpp
    JZVariant.h
    JZVariant.cpp
    JZSharedBuffer.h
    JZSharedBuffer.cpp
    JZSettings.h
	JZSettings.cpp
	JZResult.h
	JZResult.cpp
	JZOptional.h
	JZOptional.cpp
	JZScopeGuard.h
	JZScopeGuard.cpp
	JZCommandLineParser.h
	JZCommandLineParser.cpp
    JZConsoleInput.h
    JZConsoleInput.cpp
    JZCircleBuffer.cpp
    JZCircleBuffer.h
	JZMutexPointer.h
    JZSharedMemory.h
    JZSharedMemory.cpp
)

if(EMSCRIPTEN)
    # 浏览器主线程: 主循环 = requestAnimationFrame(每帧 processEvents + dealPaint),
    # 与 JZWin32Thread 同构但从不阻塞(见 JZWebThread.h)。
    list(APPEND JZCORE_SOURCES JZWebThread.h)
    list(APPEND JZCORE_SOURCES JZWebThread.cpp)
endif()

# crypto/ 里这几个直接 #include <openssl/evp.h> + 调 EVP_*: wasm(Emscripten sysroot) 与
# android(NDK 只有系统 libcrypto.so, 无头文件) 都没有可编译的 OpenSSL, 先整体排除。
# ⇒ 代价: JZCrypto.cpp / 调用方会缺 JZCrypto::sha256/aes/... 符号。
#    要补的话二选一: ①自己编一份 BoringSSL/OpenSSL; ②这几处换内置实现
#    (mbedtls / 手写 SHA256+AES+ChaCha20)。目前先让其余部分能编过。
if(EMSCRIPTEN OR ANDROID)
    list(REMOVE_ITEM JZCORE_SOURCES
        crypto/JZSha256.cpp
        crypto/JZHmac.cpp
        crypto/JZPbkdf2.cpp
        crypto/JZAes.cpp
        crypto/JZChaCha20.cpp
        crypto/JZChaCha20Poly1305.cpp)
endif()

if(EMSCRIPTEN)
    # wasm 侧把 JZCrypto::sha256 与 JZChaCha20Poly1305 接到纯 C++ 的 Portable 实现上
    # (JZCrypto 的两个符号在 wasm 下没有 OpenSSL 版本) —— JZNet 控制面包要用它们派生密钥/加密。
    list(APPEND JZCORE_SOURCES crypto/JZWebCrypto.cpp)
endif()

if(ANDROID)
    # Android 的 .so 在 dlopen 时立即解析符号, 缺 SHA-256 的实现会 "cannot locate
    # symbol" 直接崩, 所以补一份"用到就明确失败"的占位(见 crypto/JZCryptoAndroidStub.cpp)。
    list(APPEND JZCORE_SOURCES crypto/JZCryptoAndroidStub.cpp)
endif()

if(ANDROID)
    # Android 业务线程: 与 JZWebThread 同构(自泵 processEvents + dealPaint),
    # 渲染同步交给 UI 线程(见 JZWidget/android/JZAndroidMainThreadRenderBackend)。
    list(APPEND JZCORE_SOURCES JZAndroidThread.h)
    list(APPEND JZCORE_SOURCES JZAndroidThread.cpp)
endif()

if(WIN32)
    list(APPEND JZCORE_SOURCES JZPlatformWin32.cpp)
    list(APPEND JZCORE_SOURCES JZProcess.cpp)
    list(APPEND JZCORE_SOURCES JZWin32Thread.cpp)
    list(APPEND JZCORE_SOURCES JZFileSystemWatcher.h)
    list(APPEND JZCORE_SOURCES JZFileSystemWatcher.cpp)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
    # Android 是 Linux 内核, JZProcess.cpp 的 POSIX 分支同样可用
    # (JZCrashReport.cpp 的 addr2line 路径要用 JZProcess::start)。
    list(APPEND JZCORE_SOURCES JZProcess.cpp)
endif()

# 平台驱动
if(ESP_PLATFORM)
    list(APPEND JZCORE_SOURCES JZPlatformWrapperEsp32.cpp)
endif()

# ---- JZPlugin: 仅动态库(SHARED)场景参与编译 ----
# 静态库没有"运行时再加载另一个 .dll/.so"的意义, 故跳过。
# 由 JZFramework.cmake 的 JZFRAMEWORK_DYNAMIC 选项控制(开启时目标为 SHARED)。
if(JZFRAMEWORK_DYNAMIC)
    list(APPEND JZCORE_SOURCES
        JZPlugin.h
        JZPlugin.cpp)
endif()

# ---- base64 (libbase64, 直接源码引用, 非独立库) ----
set(BASE64_DIR "${CMAKE_CURRENT_LIST_DIR}/base64")
list(APPEND JZCORE_SOURCES
    ${BASE64_DIR}/lib/lib.c
    ${BASE64_DIR}/lib/codec_choose.c
    ${BASE64_DIR}/lib/tables/tables.c
    ${BASE64_DIR}/lib/arch/generic/codec.c
    ${BASE64_DIR}/lib/arch/ssse3/codec.c
    ${BASE64_DIR}/lib/arch/sse41/codec.c
    ${BASE64_DIR}/lib/arch/sse42/codec.c
    ${BASE64_DIR}/lib/arch/avx/codec.c
    ${BASE64_DIR}/lib/arch/avx2/codec.c
    ${BASE64_DIR}/lib/arch/avx512/codec.c
    ${BASE64_DIR}/lib/arch/neon32/codec.c
    ${BASE64_DIR}/lib/arch/neon64/codec.c)

convert_to_abs_paths(JZCORE_SOURCES)

# 添加到目标
target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZCORE_SOURCES})
target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")
target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}/private")
target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${BASE64_DIR}/include")
target_include_directories(${JZ_MODULE_TARGET} PRIVATE "${BASE64_DIR}/lib")
target_compile_definitions(${JZ_MODULE_TARGET} PRIVATE BASE64_STATIC_DEFINE _SCL_SECURE_NO_WARNINGS)

# base64 SIMD 逐文件编译选项 (与原库 CMake 一致)
# 仅 x86 平台启用 SIMD 编译选项；ARM 平台这些 .c 仅作空 stub 编译，不能带 x86 指令选项。
# ESP32 平台由 generic 实现处理。
if(NOT ESP_PLATFORM AND NOT EMSCRIPTEN)
    # x86 / x86_64 才加 SSE/AVX 选项；ARM(aarch32/aarch64) 跳过，避免非法指令选项
    # WASM: config.h 走 #else 分支(HAVE_* 全 0) ⇒ arch/*/codec.c 都是空 stub, 但 emcc
    #      不接受 -msse*/-mavx* (要求同时给 -msimd128), 所以这里整段跳过。
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86|x86_64|i386|i686|AMD64)$")
        if(MSVC)
            set_source_files_properties(${BASE64_DIR}/lib/arch/avx/codec.c   PROPERTIES COMPILE_FLAGS "/arch:AVX")
            set_source_files_properties(${BASE64_DIR}/lib/arch/avx2/codec.c  PROPERTIES COMPILE_FLAGS "/arch:AVX2")
        elseif(CMAKE_C_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
            set_source_files_properties(${BASE64_DIR}/lib/arch/ssse3/codec.c  PROPERTIES COMPILE_FLAGS "-mssse3")
            set_source_files_properties(${BASE64_DIR}/lib/arch/sse41/codec.c  PROPERTIES COMPILE_FLAGS "-msse4.1")
            set_source_files_properties(${BASE64_DIR}/lib/arch/sse42/codec.c  PROPERTIES COMPILE_FLAGS "-msse4.2")
            set_source_files_properties(${BASE64_DIR}/lib/arch/avx/codec.c    PROPERTIES COMPILE_FLAGS "-mavx")
            set_source_files_properties(${BASE64_DIR}/lib/arch/avx2/codec.c   PROPERTIES COMPILE_FLAGS "-mavx2")
        endif()
    endif()
endif()

# ---- OpenSSL: JZCore/crypto 用 EVP 实现 SHA256 / HMAC / AES / ChaCha20 ----
include("${JZFRAMEWORK_ROOT_DIR}/cmake/openssl.cmake")