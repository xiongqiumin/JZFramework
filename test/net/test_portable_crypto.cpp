// =============================================================================
// 纯 C++ 加密(JZCrypto::Portable)与 OpenSSL 版本逐字节比对。
//
// 为什么单独测: wasm / android 构建里 JZCrypto::sha256 / JZChaCha20Poly1305
// 由 JZCore/crypto/JZSha256.cpp / JZChaCha20Poly1305.cpp 在无 OpenSSL 时接到这份
// Portable 实现上。只有原生侧把"同一份代码"和 OpenSSL 比过一个字节不差, 才能说
// wasm 算出来的 JZNet 密钥/密文跟服务端一致 —— 否则现象是"连上了但包解不开"。
// =============================================================================
#include <string.h>
#include <stdint.h>
#include <string>
#include <vector>

#include "JZDebug.h"
#include "JZCrypto.h"
#include "crypto/JZPortableCrypto.h"

#include "net_test_common.h"

using namespace std;

namespace
{
    JZByteArray fromHexStr(const std::string &h)
    {
        auto nib = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return 0;
        };
        JZByteArray b;
        for (size_t i = 0; i + 1 < h.size(); i += 2)
            b.push_back((char)(nib(h[i]) * 16 + nib(h[i + 1])));
        return b;
    }

    bool sameBytes(const JZByteArray &a, const JZByteArray &b)
    {
        if (a.size() != b.size())
            return false;
        if (a.size() == 0)
            return true;
        return memcmp(a.data(), b.data(), (size_t)a.size()) == 0;
    }

    JZByteArray portableEncrypt(const JZByteArray &key, const JZByteArray &nonce,
                                const JZByteArray &aad, const JZByteArray &pt)
    {
        JZByteArray out;
        out.resize(pt.size() + 16, '\0');
        if (!JZCrypto::Portable::chacha20Poly1305Encrypt(
                (const unsigned char *)key.constData(), (const unsigned char *)nonce.constData(),
                (const unsigned char *)aad.constData(), (size_t)aad.size(),
                (const unsigned char *)pt.constData(), (size_t)pt.size(),
                (unsigned char *)out.data()))
            return JZByteArray();
        return out;
    }

    bool portableDecrypt(const JZByteArray &key, const JZByteArray &nonce,
                         const JZByteArray &aad, const JZByteArray &ct, JZByteArray &pt)
    {
        pt.resize(ct.size() - 16, '\0');
        return JZCrypto::Portable::chacha20Poly1305Decrypt(
            (const unsigned char *)key.constData(), (const unsigned char *)nonce.constData(),
            (const unsigned char *)aad.constData(), (size_t)aad.size(),
            (const unsigned char *)ct.constData(), (size_t)ct.size(),
            (unsigned char *)pt.data());
    }

    // 确定性伪随机(不引 rand, 保证每次跑的都是同一批向量)
    struct Lcg
    {
        uint32_t s = 0x12345678u;
        uint32_t next()
        {
            s = s * 1664525u + 1013904223u;
            return s;
        }
        JZByteArray bytes(int n)
        {
            JZByteArray b;
            for (int i = 0; i < n; ++i)
                b.push_back((char)(next() >> 24));
            return b;
        }
    };
}

// ---- 1. RFC 8439 §2.8.2 的已知答案向量(密文 + tag 都逐字节对) ----
static void portCryptoKat()
{
    JZByteArray key = fromHexStr("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
    JZByteArray nonce = fromHexStr("070000004041424344454647");
    JZByteArray aad = fromHexStr("50515253c0c1c2c3c4c5c6c7");
    JZByteArray pt = fromHexStr(
        "4c616469657320616e642047656e746c656d656e206f662074686520636c617373206f66202739393a204966204920636f756c64206f6666657220796f75206f6e6c79206f6e652074697020666f722074686520"
        "6675747572652c2073756e73637265656e20776f756c642062652069742e");
    JZByteArray exp = fromHexStr(
        "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b3"
        "692ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc3ff4def08e4b7a9de576d26586cec64b6116"
        "1ae10b594f09e26a7e902ecbd0600691");

    JZByteArray got = portableEncrypt(key, nonce, aad, pt);
    if (!sameBytes(got, exp))
        netReportError("portableCrypto", "ChaCha20-Poly1305 与 RFC 8439 向量不一致");

    JZByteArray back;
    if (!portableDecrypt(key, nonce, aad, got, back) || !sameBytes(back, pt))
        netReportError("portableCrypto", "ChaCha20-Poly1305 解密没还原明文");

    // 篡改一个字节必须校验失败(不能静默返回错明文)
    if (got.size() > 0)
    {
        got[0] = (char)(got[0] ^ 0x01);
        JZByteArray bad;
        if (portableDecrypt(key, nonce, aad, got, bad))
            netReportError("portableCrypto", "被篡改的密文竟然校验通过");
    }
}

// ---- 2. 与 OpenSSL 版本逐字节比对: SHA-256 各长度 ----
static std::string hexOf(const JZByteArray &b)
{
    static const char *kHex = "0123456789abcdef";
    std::string s;
    for (int i = 0; i < b.size(); ++i)
    {
        unsigned char c = (unsigned char)b[i];
        s.push_back(kHex[c >> 4]);
        s.push_back(kHex[c & 15]);
    }
    return s;
}

static void portCryptoSha256()
{
    const int lens[] = {0, 1, 2, 55, 56, 63, 64, 65, 127, 128, 129, 1000};
    Lcg rng;
    for (int i = 0; i < (int)(sizeof(lens) / sizeof(lens[0])); ++i)
    {
        JZByteArray data = rng.bytes(lens[i]);
        unsigned char out[32];
        JZCrypto::Portable::sha256(data.constData(), (size_t)data.size(), out);
        JZByteArray mine((const char *)out, 32);
        JZByteArray ossl = JZCrypto::sha256(data.constData(), (size_t)data.size());
        if (!sameBytes(mine, ossl))
            netReportError("portableCrypto",
                           "SHA-256 与 OpenSSL 不一致(len=" + to_string(lens[i]) +
                               ") mine=" + hexOf(mine) + " ossl=" + hexOf(ossl));

        // 增量式: 同一份数据按随机段长切开喂, 结果必须与一次性、与 OpenSSL 的增量类一致
        {
            JZByteArray data2 = rng.bytes(lens[i]);
            JZCrypto::Portable::Sha256 inc;
            JZCrypto::JZSha256 osslInc;
            int off = 0;
            while (off < data2.size())
            {
                int n = (int)(rng.next() % 37) + 1;
                if (n > data2.size() - off)
                    n = data2.size() - off;
                inc.update(data2.constData() + off, (size_t)n);
                osslInc.update(data2.constData() + off, (size_t)n);
                off += n;
            }
            unsigned char out2[32];
            inc.final(out2);
            JZByteArray mineInc((const char *)out2, 32);
            JZByteArray osslIncOut = osslInc.final();
            if (!sameBytes(mineInc, osslIncOut))
                netReportError("portableCrypto",
                               "增量 SHA-256 与 OpenSSL 不一致(len=" + to_string(lens[i]) + ")");
        }
    }
}

// ---- 3. 与 OpenSSL 版本逐字节比对: AEAD 各种长度的 key/nonce/aad/明文 ----
static void portCryptoAeadVsOpenSsl()
{
    // 覆盖: 空明文/空 aad、跨 64 字节块边界、AAD 与明文长度不是 16 的倍数
    const int ptLens[] = {0, 1, 15, 16, 17, 31, 32, 63, 64, 65, 127, 128, 255, 1024};
    const int aadLens[] = {0, 1, 16, 21, 64, 100};
    Lcg rng;

    for (int i = 0; i < (int)(sizeof(ptLens) / sizeof(ptLens[0])); ++i)
    {
        for (int j = 0; j < (int)(sizeof(aadLens) / sizeof(aadLens[0])); ++j)
        {
            JZByteArray key = rng.bytes(32);
            JZByteArray nonce = rng.bytes(12);
            JZByteArray aad = rng.bytes(aadLens[j]);
            JZByteArray pt = rng.bytes(ptLens[i]);

            JZByteArray mine = portableEncrypt(key, nonce, aad, pt);
            JZByteArray ossl = JZCrypto::JZChaCha20Poly1305::encrypt(key, nonce, aad, pt);
            if (!sameBytes(mine, ossl))
                netReportError("portableCrypto",
                               "AEAD 密文/tag 与 OpenSSL 不一致(pt=" + to_string(ptLens[i]) +
                                   ", aad=" + to_string(aadLens[j]) + ")");

            // OpenSSL 加密的结果用 Portable 解密, 反之亦然(两端互换都成立)
            JZByteArray back;
            if (!portableDecrypt(key, nonce, aad, ossl, back) || !sameBytes(back, pt))
                netReportError("portableCrypto",
                               "OpenSSL 密文用 Portable 解不开(pt=" + to_string(ptLens[i]) + ")");

            JZByteArray back2 = JZCrypto::JZChaCha20Poly1305::decrypt(key, nonce, aad, mine);
            if (!sameBytes(back2, pt))
                netReportError("portableCrypto",
                               "Portable 密文用 OpenSSL 解不开(pt=" + to_string(ptLens[i]) + ")");
        }
    }
}

int test_portableCrypto()
{
    jzDebug() << "########## Portable 加密(SHA-256 + ChaCha20-Poly1305) 与 OpenSSL 对齐 ##########";
    portCryptoKat();
    jzDebug() << "【OK】RFC 8439 向量 + 篡改检出";
    portCryptoSha256();
    jzDebug() << "【OK】SHA-256 与 OpenSSL 逐字节一致";
    portCryptoAeadVsOpenSsl();
    jzDebug() << "【OK】ChaCha20-Poly1305 与 OpenSSL 逐字节一致(双向可解)";
    return 0;
}
