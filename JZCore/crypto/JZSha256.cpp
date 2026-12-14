#include <string.h>
#include "JZSha256.h"

// 有 OpenSSL 时用 EVP；无 OpenSSL(wasm / android)时用 JZCore 内置的纯 C++ 实现。
// 两条路径都在本文件，wasm 不再需要单独的桥接源文件。
#if defined(JZ_NO_OPENSSL)
#    include "crypto/JZPortableCrypto.h"
#else
#    include <openssl/evp.h>
#endif

namespace JZCrypto
{

#if defined(JZ_NO_OPENSSL)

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

JZSha256::JZSha256()
{
    m_ctx = new Portable::Sha256();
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

#else // JZ_NO_OPENSSL

JZByteArray sha256(const void *data, size_t len)
{
    JZSha256 ctx;
    ctx.update(data, len);
    return ctx.final();
}

JZByteArray sha256(const JZByteArray &data)
{
    return sha256(data.data(), (size_t)data.size());
}

JZSha256::JZSha256()
{
    m_ctx = EVP_MD_CTX_new();
    if (m_ctx)
        EVP_DigestInit_ex((EVP_MD_CTX *)m_ctx, EVP_sha256(), NULL);
}

JZSha256::~JZSha256()
{
    if (m_ctx)
        EVP_MD_CTX_free((EVP_MD_CTX *)m_ctx);
}

void JZSha256::reset()
{
    EVP_DigestInit_ex((EVP_MD_CTX *)m_ctx, EVP_sha256(), NULL);
}

void JZSha256::update(const void *data, size_t len)
{
    if (data == NULL || len == 0)
        return;
    EVP_DigestUpdate((EVP_MD_CTX *)m_ctx, data, len);
}

void JZSha256::update(const JZByteArray &data)
{
    update(data.data(), (size_t)data.size());
}

JZByteArray JZSha256::final()
{
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int mdlen = 0;
    EVP_DigestFinal_ex((EVP_MD_CTX *)m_ctx, md, &mdlen);
    return JZByteArray((const char *)md, (int)mdlen);
}

#endif // JZ_NO_OPENSSL

} // namespace JZCrypto
