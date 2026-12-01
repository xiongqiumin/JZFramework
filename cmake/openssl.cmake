# OpenSSL 配置：用 CMake 内置 FindOpenSSL 找系统开发包。
#
# 覆盖方式：
#   cmake -S . -B build -DOPENSSL_ROOT_DIR=<openssl安装目录>
# 或通过 CMAKE_PREFIX_PATH 指定搜索前缀。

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
