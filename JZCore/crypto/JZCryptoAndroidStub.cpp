// =============================================================================
// Android: SHA-256 的占位实现(仅 Android 编)
//
// 为什么需要它:
//   crypto/JZSha256.cpp 等直接 #include <openssl/evp.h> 调 EVP_*, 而 NDK 只提供系统
//   libcrypto.so(无公开头文件), 所以 JZCore.cmake 在 ANDROID 下把这批源文件排除了。
//   代价是 JZCrypto::sha256() / JZCrypto::JZSha256 变成**未定义符号** —— Android 的
//   dynamic linker 在加载 .so 时会立即解析, 缺符号就等于 APK 一启动就 "cannot locate
//   symbol" 崩掉。这里补一份实现, 让 so 能加载、控件树能跑。
//
// ⚠ 这不是"兜底": 真的去算摘要时**明确失败**(打日志 + abort), 绝不返回一个看起来
//   正常的空摘要 —— 安全相关的接口静默返回错值比直接崩更难查。
//   以后要做真实现, 二选一: ①把 BoringSSL/OpenSSL 编成 android 静态库; ②换内置实现。
// =============================================================================
#if defined(__ANDROID__)

#include "JZSha256.h"

#include <stdio.h>
#include <stdlib.h>

namespace JZCrypto {

namespace {

void androidCryptoUnavailable(const char* what)
{
    fprintf(stderr, "[JZCrypto] Android 尚未接入加密实现(NDK 无 OpenSSL 头): %s\n", what);
    abort();
}

} // namespace

JZByteArray sha256(const void*, size_t)
{
    androidCryptoUnavailable("sha256");
    return JZByteArray();
}

JZByteArray sha256(const JZByteArray&)
{
    androidCryptoUnavailable("sha256");
    return JZByteArray();
}

JZSha256::JZSha256() : m_ctx(nullptr) {}
JZSha256::~JZSha256() {}

void JZSha256::reset() {}

void JZSha256::update(const void*, size_t)
{
    androidCryptoUnavailable("JZSha256::update");
}

void JZSha256::update(const JZByteArray&)
{
    androidCryptoUnavailable("JZSha256::update");
}

JZByteArray JZSha256::final()
{
    androidCryptoUnavailable("JZSha256::final");
    return JZByteArray();
}

} // namespace JZCrypto

#endif  // __ANDROID__
