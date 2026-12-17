# OpenSSL 配置：用 CMake 内置 FindOpenSSL 找系统开发包。
#
# 覆盖方式：
#   cmake -S . -B build -DOPENSSL_ROOT_DIR=<openssl安装目录>
# 或通过 CMAKE_PREFIX_PATH 指定搜索前缀。

# wasm/浏览器: 没有可直接链接的 libcrypto, 且 find_package 在 Emscripten sysroot 里也找不到
# (会直接 FATAL_ERROR); android: NDK 只提供系统 libcrypto.so, 没有公开头文件。
# 这两个平台由 JZCore.cmake 定义 JZ_NO_OPENSSL: SHA256 / ChaCha20-Poly1305 走 JZCore
# 内置实现(JZPortableCrypto), 其余 EVP-only 算法源文件一并排除(暂无调用方)。
if(EMSCRIPTEN OR ANDROID OR JZ_NO_OPENSSL)
    # 等接入 wasm 版 libcrypto / BoringSSL 后, 再把这里的 return() 与 JZCore.cmake
    # 里的 JZ_NO_OPENSSL 一起去掉。JZ_NO_OPENSSL=ON 供无 OpenSSL dev 的交叉目标
    # (如 aarch64 交叉编译)显式关闭, SHA256/ChaCha20-Poly1305 走内置实现。
    if(EMSCRIPTEN)
        message(STATUS "[openssl] EMSCRIPTEN: 跳过 OpenSSL (wasm 版 libcrypto 尚未接入)")
    elseif(ANDROID)
        message(STATUS "[openssl] ANDROID: 跳过 OpenSSL (NDK 无公开头, 后续接 BoringSSL/内置实现)")
    else()
        message(STATUS "[openssl] JZ_NO_OPENSSL=ON: 跳过 OpenSSL (使用 JZCore 内置实现)")
    endif()
    return()
endif()

find_package(OpenSSL REQUIRED)

message(STATUS "OpenSSL found: ${OPENSSL_VERSION} (include=${OPENSSL_INCLUDE_DIR})")

# 注: 不在这里切换 MG_TLS(默认 MG_TLS_BUILTIN), 仅让 JZCore/crypto 能链接 libcrypto。
# 如需让 mongoose 走 OpenSSL TLS, 在顶层 CMakeLists 自行定义 MG_TLS=MG_TLS_OPENSSL。

# 头文件与链接（优先用 imported target，回退到变量）
# 注意: JZFramework 是 STATIC 库, 用 PUBLIC 才能让链接 JZFramework 的最终可执行文件
# 自动带上 OpenSSL(否则会出现 OpenSSL 符号未定义)。
if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
    target_link_libraries(JZFramework PUBLIC OpenSSL::SSL OpenSSL::Crypto)
else()
    target_include_directories(JZFramework PUBLIC ${OPENSSL_INCLUDE_DIR})
    target_link_libraries(JZFramework PUBLIC ${OPENSSL_SSL_LIBRARY} ${OPENSSL_CRYPTO_LIBRARY})
endif()
