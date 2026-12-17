#ifndef JZ_PORTABLE_CRYPTO_H_
#define JZ_PORTABLE_CRYPTO_H_

#include <stddef.h>
#include <stdint.h>
#include "JZGlobal.h"   // JZFRAMEWORK_API: 动态库模式下这几个函数要从 DLL 导出

// 纯 C++ 的 SHA-256 / ChaCha20-Poly1305(RFC 8439)，不依赖 OpenSSL。
//
// 为什么要有它: wasm(Emscripten sysroot)/android(NDK) 没有可编译的 OpenSSL,
// 而 JZNet 的包加密(key=SHA256, 报文=ChaCha20-Poly1305) 必须两端算得一模一样。
// JZCore/crypto/JZSha256.cpp 与 JZChaCha20Poly1305.cpp 在无 OpenSSL 时走这份实现。
// 有 OpenSSL 的构建里这份实现也一起编进来, 由 test_net 的 portableCrypto 用它自证
// "与 OpenSSL 逐字节一致"(见 test/net/test_portable_crypto.cpp) —— 于是 wasm 侧
// 用的就是被原生验证过的同一份代码, 不再有"浏览器上算出来的密钥对不对"这种盲区。
//
// 布局对齐 RFC 8439: 密文与明文等长, tag 16 字节跟在密文后面。
namespace JZCrypto
{
namespace Portable
{
    // 32 字节摘要(等价 JZCrypto::sha256)
    JZFRAMEWORK_API void sha256(const void *data, size_t len, unsigned char out[32]);

    // 增量式 SHA-256(等价 JZCrypto::JZSha256): 大文件/流式数据用, 不必整块进内存
    class JZFRAMEWORK_API Sha256
    {
    public:
        Sha256();
        void reset();
        void update(const void *data, size_t len);
        void final(unsigned char out[32]);

    private:
        void block(const unsigned char *data);

        uint32_t m_state[8];
        unsigned char m_buf[64];
        size_t m_bufLen = 0;
        uint64_t m_total = 0;   // 已喂入的字节数(算填充用的 bit 长度)
    };

    // key 32 字节 / nonce 12 字节(RFC 8439)。out 长度 = inLen + 16(密文 + tag)。
    JZFRAMEWORK_API bool chacha20Poly1305Encrypt(const unsigned char *key, const unsigned char *nonce,
                                                 const unsigned char *aad, size_t aadLen,
                                                 const unsigned char *in, size_t inLen,
                                                 unsigned char *out);

    // inLen = 密文长度 + 16(tag 在末尾)。tag 校验失败返回 false, out 内容不可用。
    JZFRAMEWORK_API bool chacha20Poly1305Decrypt(const unsigned char *key, const unsigned char *nonce,
                                                 const unsigned char *aad, size_t aadLen,
                                                 const unsigned char *in, size_t inLen,
                                                 unsigned char *out);
}
}

#endif // !JZ_PORTABLE_CRYPTO_H_
