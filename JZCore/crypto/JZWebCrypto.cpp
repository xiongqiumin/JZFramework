// =============================================================================
// JZCrypto 的 wasm 后端 —— 只有 EMSCRIPTEN 构建才编这一份。
//
// 为什么需要: 浏览器(Emscripten sysroot)没有可编译的 OpenSSL, JZCore.cmake 在 wasm 下
// 排除了 crypto/ 里那批 EVP 实现; 而 JZNet 的控制面包(JZNetPacketProcessor)要算
// SHA256 + ChaCha20-Poly1305。这里把 JZCrypto 的公开接口接到纯 C++ 的 Portable 实现上,
// 于是 wasm 侧和原生侧算出来的密钥/密文逐字节一致(原生侧由 test_net 交叉验证同一份代码)。
//
// 只覆盖 JZNet 用得到的两样: sha256() 与 JZChaCha20Poly1305。AES/HMAC/PBKDF2/ChaCha20 流密码
// 在 wasm 下仍然没有实现(没人调用; 要接就按同样的办法接到 Portable 上)。
// =============================================================================
#if defined(__EMSCRIPTEN__)

#include <string.h>

#include "JZPortableCrypto.h"
#include "JZSha256.h"
#include "JZChaCha20Poly1305.h"

namespace JZCrypto
{
JZByteArray sha256(const void *data, size_t len)
{
    unsigned char out[32];
    Portable::sha256(data, len, out);
    return JZByteArray((const char *)out, 32);
}

JZByteArray sha256(const JZByteArray &data)
{
    return sha256(data.constData(), (size_t)data.size());
}

// ---- 增量式(等价 OpenSSL 版): 大文件/流式哈希要它, 见 JZCrypto::JZSha256 ----
JZSha256::JZSha256()
{
    Portable::Sha256 *ctx = new Portable::Sha256();
    m_ctx = ctx;
}

JZSha256::~JZSha256()
{
    delete (Portable::Sha256 *)m_ctx;
    m_ctx = nullptr;
}

void JZSha256::reset()
{
    ((Portable::Sha256 *)m_ctx)->reset();
}

void JZSha256::update(const void *data, size_t len)
{
    ((Portable::Sha256 *)m_ctx)->update(data, len);
}

void JZSha256::update(const JZByteArray &data)
{
    update(data.constData(), (size_t)data.size());
}

JZByteArray JZSha256::final()
{
    unsigned char out[32];
    ((Portable::Sha256 *)m_ctx)->final(out);
    return JZByteArray((const char *)out, 32);
}

JZByteArray JZChaCha20Poly1305::encrypt(const JZByteArray &key, const JZByteArray &nonce,
                                        const JZByteArray &aad, const JZByteArray &plaintext)
{
    if (key.size() != 32 || nonce.size() != 12)
        return JZByteArray();

    JZByteArray out;
    out.resize(plaintext.size() + 16, '\0');
    if (!Portable::chacha20Poly1305Encrypt((const unsigned char *)key.constData(),
                                           (const unsigned char *)nonce.constData(),
                                           (const unsigned char *)aad.constData(), (size_t)aad.size(),
                                           (const unsigned char *)plaintext.constData(),
                                           (size_t)plaintext.size(),
                                           (unsigned char *)out.data()))
        return JZByteArray();
    return out;
}

JZByteArray JZChaCha20Poly1305::decrypt(const JZByteArray &key, const JZByteArray &nonce,
                                        const JZByteArray &aad, const JZByteArray &ciphertextWithTag)
{
    if (key.size() != 32 || nonce.size() != 12 || ciphertextWithTag.size() < 16)
        return JZByteArray();

    JZByteArray out;
    out.resize(ciphertextWithTag.size() - 16, '\0');
    if (!Portable::chacha20Poly1305Decrypt((const unsigned char *)key.constData(),
                                           (const unsigned char *)nonce.constData(),
                                           (const unsigned char *)aad.constData(), (size_t)aad.size(),
                                           (const unsigned char *)ciphertextWithTag.constData(),
                                           (size_t)ciphertextWithTag.size(),
                                           (unsigned char *)out.data()))
        return JZByteArray();
    return out;
}
} // namespace JZCrypto

#endif // __EMSCRIPTEN__
