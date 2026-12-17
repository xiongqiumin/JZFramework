#include <string.h>
#include <stdint.h>
#include "JZPortableCrypto.h"

// =============================================================================
// 纯 C++ 的 SHA-256 + ChaCha20-Poly1305(RFC 8439)。见头文件说明为什么需要它。
// 全部用定长整数运算, 不依赖任何库/平台特性(VS2015 / GCC / emcc 都能编)。
// =============================================================================
namespace JZCrypto
{
namespace Portable
{
namespace
{
    // ---------------- 小端读写 / 旋转 ----------------
    inline uint32_t load32le(const unsigned char *p)
    {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }

    inline void store32le(unsigned char *p, uint32_t v)
    {
        p[0] = (unsigned char)(v & 0xff);
        p[1] = (unsigned char)((v >> 8) & 0xff);
        p[2] = (unsigned char)((v >> 16) & 0xff);
        p[3] = (unsigned char)((v >> 24) & 0xff);
    }

    // SHA-256 的消息字与摘要都是**大端**(与 ChaCha20/Poly1305 相反), 别混用
    inline uint32_t load32be(const unsigned char *p)
    {
        return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    }

    inline void store32be(unsigned char *p, uint32_t v)
    {
        p[0] = (unsigned char)((v >> 24) & 0xff);
        p[1] = (unsigned char)((v >> 16) & 0xff);
        p[2] = (unsigned char)((v >> 8) & 0xff);
        p[3] = (unsigned char)(v & 0xff);
    }

    inline uint32_t rotl32(uint32_t v, int n)
    {
        return (v << n) | (v >> (32 - n));
    }

    inline uint32_t rotr32(uint32_t v, int n)
    {
        return (v >> n) | (v << (32 - n));
    }

    // ==================== SHA-256 ====================
    static const uint32_t kSha256K[64] = {
        0x428a2f98ul, 0x71374491ul, 0xb5c0fbcful, 0xe9b5dba5ul, 0x3956c25bul, 0x59f111f1ul,
        0x923f82a4ul, 0xab1c5ed5ul, 0xd807aa98ul, 0x12835b01ul, 0x243185beul, 0x550c7dc3ul,
        0x72be5d74ul, 0x80deb1feul, 0x9bdc06a7ul, 0xc19bf174ul, 0xe49b69c1ul, 0xefbe4786ul,
        0x0fc19dc6ul, 0x240ca1ccul, 0x2de92c6ful, 0x4a7484aaul, 0x5cb0a9dcul, 0x76f988daul,
        0x983e5152ul, 0xa831c66dul, 0xb00327c8ul, 0xbf597fc7ul, 0xc6e00bf3ul, 0xd5a79147ul,
        0x06ca6351ul, 0x14292967ul, 0x27b70a85ul, 0x2e1b2138ul, 0x4d2c6dfcul, 0x53380d13ul,
        0x650a7354ul, 0x766a0abbul, 0x81c2c92eul, 0x92722c85ul, 0xa2bfe8a1ul, 0xa81a664bul,
        0xc24b8b70ul, 0xc76c51a3ul, 0xd192e819ul, 0xd6990624ul, 0xf40e3585ul, 0x106aa070ul,
        0x19a4c116ul, 0x1e376c08ul, 0x2748774cul, 0x34b0bcb5ul, 0x391c0cb3ul, 0x4ed8aa4aul,
        0x5b9cca4ful, 0x682e6ff3ul, 0x748f82eeul, 0x78a5636ful, 0x84c87814ul, 0x8cc70208ul,
        0x90befffaul, 0xa4506cebul, 0xbef9a3f7ul, 0xc67178f2ul};

    void sha256Blocks(uint32_t state[8], const unsigned char *block, size_t blocks)
    {
        for (size_t b = 0; b < blocks; ++b, block += 64)
        {
            uint32_t w[64];
            for (int i = 0; i < 16; ++i)
                w[i] = load32be(block + i * 4);
            for (int i = 16; i < 64; ++i)
            {
                uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
                uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
                w[i] = w[i - 16] + s0 + w[i - 7] + s1;
            }

            uint32_t a = state[0], bb = state[1], c = state[2], d = state[3];
            uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

            for (int i = 0; i < 64; ++i)
            {
                uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
                uint32_t ch = (e & f) ^ ((~e) & g);
                uint32_t t1 = h + s1 + ch + kSha256K[i] + w[i];
                uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
                uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
                uint32_t t2 = s0 + maj;

                h = g;
                g = f;
                f = e;
                e = d + t1;
                d = c;
                c = bb;
                bb = a;
                a = t1 + t2;
            }

            state[0] += a;
            state[1] += bb;
            state[2] += c;
            state[3] += d;
            state[4] += e;
            state[5] += f;
            state[6] += g;
            state[7] += h;
        }
    }

    // 把"总长度"按 64 位大端写在最后 8 字节(标准 SHA-256 填充)
    void sha256Pad(unsigned char *tail, size_t tailLen, uint64_t bitLen)
    {
        tail[0] = 0x80;
        for (size_t i = 1; i < tailLen; ++i)
            tail[i] = 0;
        for (int i = 0; i < 8; ++i)
            tail[tailLen - 1 - (size_t)i] = (unsigned char)((bitLen >> (8 * i)) & 0xff);
    }

    // ==================== Poly1305 (donna 32bit, 5x26bit limbs) ====================
    struct Poly1305State
    {
        uint32_t r[5];
        uint32_t h[5];
        uint32_t pad[4];
        unsigned char buffer[16];
        size_t leftover;
        unsigned char final;
    };

    void poly1305Init(Poly1305State *ctx, const unsigned char key[32])
    {
        // r &= 0xffffffc0ffffffc0ffffffc0fffffff (只保留 r 的 106 位)
        ctx->r[0] = load32le(key + 0) & 0x3ffffff;
        ctx->r[1] = (load32le(key + 3) >> 2) & 0x3ffff03;
        ctx->r[2] = (load32le(key + 6) >> 4) & 0x3ffc0ff;
        ctx->r[3] = (load32le(key + 9) >> 6) & 0x3f03fff;
        ctx->r[4] = (load32le(key + 12) >> 8) & 0x00fffff;

        ctx->h[0] = ctx->h[1] = ctx->h[2] = ctx->h[3] = ctx->h[4] = 0;
        ctx->pad[0] = load32le(key + 16);
        ctx->pad[1] = load32le(key + 20);
        ctx->pad[2] = load32le(key + 24);
        ctx->pad[3] = load32le(key + 28);

        ctx->leftover = 0;
        ctx->final = 0;
    }

    void poly1305Blocks(Poly1305State *ctx, const unsigned char *m, size_t bytes)
    {
        // 最后一个不满块: 在 2^128 处加的那一位由调用方写进 buffer, 这里不再加 hibit
        const uint32_t hibit = ctx->final ? 0 : (1u << 24);

        uint32_t r0 = ctx->r[0], r1 = ctx->r[1], r2 = ctx->r[2], r3 = ctx->r[3], r4 = ctx->r[4];
        uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
        uint32_t h0 = ctx->h[0], h1 = ctx->h[1], h2 = ctx->h[2], h3 = ctx->h[3], h4 = ctx->h[4];
        uint64_t d0, d1, d2, d3, d4;
        uint32_t c;

        while (bytes >= 16)
        {
            h0 += load32le(m + 0) & 0x3ffffff;
            h1 += (load32le(m + 3) >> 2) & 0x3ffffff;
            h2 += (load32le(m + 6) >> 4) & 0x3ffffff;
            h3 += (load32le(m + 9) >> 6) & 0x3ffffff;
            h4 += (load32le(m + 12) >> 8) | hibit;

            d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
            d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
            d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
            d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
            d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 + (uint64_t)h4 * r0;

            c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffff;
            d1 += c; c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffff;
            d2 += c; c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffff;
            d3 += c; c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffff;
            d4 += c; c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffff;
            h0 += c * 5; c = (h0 >> 26); h0 = h0 & 0x3ffffff;
            h1 += c;

            m += 16;
            bytes -= 16;
        }

        ctx->h[0] = h0;
        ctx->h[1] = h1;
        ctx->h[2] = h2;
        ctx->h[3] = h3;
        ctx->h[4] = h4;
    }

    void poly1305Update(Poly1305State *ctx, const unsigned char *m, size_t bytes)
    {
        if (ctx->leftover)
        {
            size_t want = 16 - ctx->leftover;
            if (want > bytes)
                want = bytes;
            memcpy(ctx->buffer + ctx->leftover, m, want);
            bytes -= want;
            m += want;
            ctx->leftover += want;
            if (ctx->leftover < 16)
                return;
            poly1305Blocks(ctx, ctx->buffer, 16);
            ctx->leftover = 0;
        }

        if (bytes >= 16)
        {
            size_t want = bytes & ~(size_t)15;
            poly1305Blocks(ctx, m, want);
            m += want;
            bytes -= want;
        }

        if (bytes)
        {
            memcpy(ctx->buffer + ctx->leftover, m, bytes);
            ctx->leftover += bytes;
        }
    }

    void poly1305Finish(Poly1305State *ctx, unsigned char mac[16])
    {
        uint32_t h0, h1, h2, h3, h4, c;
        uint32_t g0, g1, g2, g3, g4;
        uint64_t f;
        const uint32_t mask26 = 0x3fffffful;

        if (ctx->leftover)
        {
            size_t i = ctx->leftover;
            ctx->buffer[i++] = 1;
            for (; i < 16; ++i)
                ctx->buffer[i] = 0;
            ctx->final = 1;
            poly1305Blocks(ctx, ctx->buffer, 16);
        }

        // 全进位
        h0 = ctx->h[0];
        h1 = ctx->h[1];
        h2 = ctx->h[2];
        h3 = ctx->h[3];
        h4 = ctx->h[4];

        c = (h1 >> 26); h1 &= mask26; h2 += c;
        c = (h2 >> 26); h2 &= mask26; h3 += c;
        c = (h3 >> 26); h3 &= mask26; h4 += c;
        c = (h4 >> 26); h4 &= mask26; h0 += c * 5;
        c = (h0 >> 26); h0 &= mask26; h1 += c;

        // g = h + 5(即 h - p 的等价形式), 看是否溢出 2^130
        g0 = h0 + 5; c = (g0 >> 26); g0 &= mask26;
        g1 = h1 + c; c = (g1 >> 26); g1 &= mask26;
        g2 = h2 + c; c = (g2 >> 26); g2 &= mask26;
        g3 = h3 + c; c = (g3 >> 26); g3 &= mask26;
        g4 = h4 + c - (1u << 26);

        // h >= p 时取 g, 否则保留 h
        uint32_t sel = (g4 >> 31) - 1;    // g4 为负(最高位 1) ⇒ 0, 否则 0xffffffff
        g0 &= sel; g1 &= sel; g2 &= sel; g3 &= sel; g4 &= sel;
        sel = ~sel;
        h0 = (h0 & sel) | g0;
        h1 = (h1 & sel) | g1;
        h2 = (h2 & sel) | g2;
        h3 = (h3 & sel) | g3;

        // 把 5x26bit 压回 4x32bit
        h0 = (h0 | (h1 << 26)) & 0xffffffffu;
        h1 = ((h1 >> 6) | (h2 << 20)) & 0xffffffffu;
        h2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffffu;
        h3 = ((h3 >> 18) | (h4 << 8)) & 0xffffffffu;

        // h += pad
        f = (uint64_t)h0 + ctx->pad[0]; h0 = (uint32_t)f;
        f = (uint64_t)h1 + ctx->pad[1] + (f >> 32); h1 = (uint32_t)f;
        f = (uint64_t)h2 + ctx->pad[2] + (f >> 32); h2 = (uint32_t)f;
        f = (uint64_t)h3 + ctx->pad[3] + (f >> 32); h3 = (uint32_t)f;

        store32le(mac + 0, h0);
        store32le(mac + 4, h1);
        store32le(mac + 8, h2);
        store32le(mac + 12, h3);

        memset(ctx, 0, sizeof(*ctx));
    }

    // ==================== ChaCha20 ====================
    inline void chachaQuarterRound(uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d)
    {
        a += b; d ^= a; d = rotl32(d, 16);
        c += d; b ^= c; b = rotl32(b, 12);
        a += b; d ^= a; d = rotl32(d, 8);
        c += d; b ^= c; b = rotl32(b, 7);
    }

    // 一个 64 字节的 keystream 块(counter 用 32 位, 与 RFC 8439 的 96 位 nonce 布局一致)
    void chacha20Block(const uint32_t key[8], uint32_t counter, const uint32_t nonce[3],
                       unsigned char out[64])
    {
        uint32_t s[16];
        s[0] = 0x61707865;
        s[1] = 0x3320646e;
        s[2] = 0x79622d32;
        s[3] = 0x6b206574;
        for (int i = 0; i < 8; ++i)
            s[4 + i] = key[i];
        s[12] = counter;
        s[13] = nonce[0];
        s[14] = nonce[1];
        s[15] = nonce[2];

        uint32_t x[16];
        memcpy(x, s, sizeof(x));

        for (int i = 0; i < 10; ++i)      // 10 次 = 20 轮
        {
            chachaQuarterRound(x[0], x[4], x[8], x[12]);
            chachaQuarterRound(x[1], x[5], x[9], x[13]);
            chachaQuarterRound(x[2], x[6], x[10], x[14]);
            chachaQuarterRound(x[3], x[7], x[11], x[15]);
            chachaQuarterRound(x[0], x[5], x[10], x[15]);
            chachaQuarterRound(x[1], x[6], x[11], x[12]);
            chachaQuarterRound(x[2], x[7], x[8], x[13]);
            chachaQuarterRound(x[3], x[4], x[9], x[14]);
        }

        for (int i = 0; i < 16; ++i)
            store32le(out + i * 4, x[i] + s[i]);
    }

    // 异或一段数据(counter 起步由调用方给, 返回值是"下一个 counter")
    uint32_t chacha20Xor(const uint32_t key[8], uint32_t counter, const uint32_t nonce[3],
                         const unsigned char *in, unsigned char *out, size_t len)
    {
        unsigned char block[64];
        while (len > 0)
        {
            chacha20Block(key, counter, nonce, block);
            size_t n = (len < 64) ? len : 64;
            for (size_t i = 0; i < n; ++i)
                out[i] = (unsigned char)(in[i] ^ block[i]);
            counter++;
            in += n;
            out += n;
            len -= n;
        }
        return counter;
    }

    // 恒定时间比较(避免按"第几个字节不同"泄漏信息)
    inline bool equalConst(const unsigned char *a, const unsigned char *b, size_t n)
    {
        unsigned char d = 0;
        for (size_t i = 0; i < n; ++i)
            d |= (unsigned char)(a[i] ^ b[i]);
        return d == 0;
    }

    // RFC 8439 §2.8 的 MAC 输入: aad || pad16 || ct || pad16 || len(aad) || len(ct)
    void poly1305Aead(Poly1305State *st, const unsigned char *aad, size_t aadLen,
                      const unsigned char *ct, size_t ctLen)
    {
        static const unsigned char zeros[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        if (aadLen > 0)
        {
            poly1305Update(st, aad, aadLen);
            if (aadLen % 16)
                poly1305Update(st, zeros, 16 - (aadLen % 16));
        }
        if (ctLen > 0)
        {
            poly1305Update(st, ct, ctLen);
            if (ctLen % 16)
                poly1305Update(st, zeros, 16 - (ctLen % 16));
        }

        unsigned char lens[16];
        uint64_t a = (uint64_t)aadLen, c = (uint64_t)ctLen;
        for (int i = 0; i < 8; ++i)
        {
            lens[i] = (unsigned char)((a >> (8 * i)) & 0xff);
            lens[8 + i] = (unsigned char)((c >> (8 * i)) & 0xff);
        }
        poly1305Update(st, lens, 16);
    }

    // 由 key/nonce 取 AEAD 用的两样东西: 首块前 32 字节当 poly key, 数据从 counter=1 开始
    void prepareAead(const unsigned char *key, const unsigned char *nonce,
                     uint32_t keyWords[8], uint32_t nonceWords[3], unsigned char polyKey[32])
    {
        for (int i = 0; i < 8; ++i)
            keyWords[i] = load32le(key + i * 4);
        nonceWords[0] = load32le(nonce);
        nonceWords[1] = load32le(nonce + 4);
        nonceWords[2] = load32le(nonce + 8);

        // ⚠ 首块是 64 字节, poly key 只取前 32: 不能直接把 32 字节的数组传给 chacha20Block
        unsigned char block[64];
        chacha20Block(keyWords, 0, nonceWords, block);
        memcpy(polyKey, block, 32);
    }
} // namespace

Sha256::Sha256()
{
    reset();
}

void Sha256::reset()
{
    static const uint32_t kIV[8] = {0x6a09e667ul, 0xbb67ae85ul, 0x3c6ef372ul, 0xa54ff53aul,
                                    0x510e527ful, 0x9b05688cul, 0x1f83d9abul, 0x5be0cd19ul};
    memcpy(m_state, kIV, sizeof(m_state));
    m_bufLen = 0;
    m_total = 0;
}

void Sha256::update(const void *data, size_t len)
{
    if (!data || len == 0)
        return;

    const unsigned char *p = (const unsigned char *)data;
    m_total += (uint64_t)len;

    // 先把上次剩下的凑满一块
    if (m_bufLen > 0)
    {
        size_t want = 64 - m_bufLen;
        if (want > len)
            want = len;
        memcpy(m_buf + m_bufLen, p, want);
        m_bufLen += want;
        p += want;
        len -= want;
        if (m_bufLen < 64)
            return;
        sha256Blocks(m_state, m_buf, 1);
        m_bufLen = 0;
    }

    size_t blocks = len / 64;
    if (blocks)
        sha256Blocks(m_state, p, blocks);
    p += blocks * 64;
    len -= blocks * 64;

    if (len)
    {
        memcpy(m_buf, p, len);
        m_bufLen = len;
    }
}

void Sha256::final(unsigned char out[32])
{
    // 填充: 数据 + 0x80 + 0 填充 + 8 字节 bit 长度(大端)
    unsigned char tail[128];
    size_t rem = m_bufLen;
    memcpy(tail, m_buf, rem);

    size_t tailLen = (rem + 8 < 64) ? 64 : 128;
    unsigned char *pad = tail + rem;
    size_t padLen = tailLen - rem;
    pad[0] = 0x80;
    for (size_t i = 1; i < padLen; ++i)
        pad[i] = 0;
    uint64_t bitLen = m_total * 8;
    for (int i = 0; i < 8; ++i)
        pad[padLen - 1 - (size_t)i] = (unsigned char)((bitLen >> (8 * i)) & 0xff);

    sha256Blocks(m_state, tail, tailLen / 64);

    for (int i = 0; i < 8; ++i)
        store32be(out + i * 4, m_state[i]);
}

void Sha256::block(const unsigned char *data)
{
    sha256Blocks(m_state, data, 1);
}

void sha256(const void *data, size_t len, unsigned char out[32])
{
    uint32_t state[8] = {0x6a09e667ul, 0xbb67ae85ul, 0x3c6ef372ul, 0xa54ff53aul,
                         0x510e527ful, 0x9b05688cul, 0x1f83d9abul, 0x5be0cd19ul};

    const unsigned char *p = (const unsigned char *)data;
    size_t blocks = len / 64;
    if (blocks)
        sha256Blocks(state, p, blocks);

    // 尾部: 剩余字节 + 0x80 + 0 填充 + 8 字节长度(bit)
    unsigned char tail[128];
    size_t rem = len % 64;
    if (rem > 0)   // len=0 时 p 可能为空, memcpy(dst, nullptr, 0) 严格说是未定义行为
        memcpy(tail, p + blocks * 64, rem);

    size_t tailLen = (rem + 8 < 64) ? 64 : 128;
    sha256Pad(tail + rem, tailLen - rem, (uint64_t)len * 8);
    sha256Blocks(state, tail, tailLen / 64);

    for (int i = 0; i < 8; ++i)
        store32be(out + i * 4, state[i]);
}

bool chacha20Poly1305Encrypt(const unsigned char *key, const unsigned char *nonce,
                             const unsigned char *aad, size_t aadLen,
                             const unsigned char *in, size_t inLen,
                             unsigned char *out)
{
    if (!key || !nonce || (inLen > 0 && (!in || !out)))
        return false;

    uint32_t keyWords[8], nonceWords[3];
    unsigned char polyKey[32];
    prepareAead(key, nonce, keyWords, nonceWords, polyKey);

    // 密文从 counter=1 开始(首块已被 poly key 用掉)
    chacha20Xor(keyWords, 1, nonceWords, in, out, inLen);

    Poly1305State st;
    poly1305Init(&st, polyKey);
    poly1305Aead(&st, aad, aadLen, out, inLen);

    unsigned char mac[16];
    poly1305Finish(&st, mac);
    memcpy(out + inLen, mac, 16);
    return true;
}

bool chacha20Poly1305Decrypt(const unsigned char *key, const unsigned char *nonce,
                             const unsigned char *aad, size_t aadLen,
                             const unsigned char *in, size_t inLen,
                             unsigned char *out)
{
    if (!key || !nonce || inLen < 16)
        return false;

    size_t ctLen = inLen - 16;
    if (ctLen > 0 && (!in || !out))
        return false;

    uint32_t keyWords[8], nonceWords[3];
    unsigned char polyKey[32];
    prepareAead(key, nonce, keyWords, nonceWords, polyKey);

    // 先算 tag 再解密: 校验失败时不产出明文
    Poly1305State st;
    poly1305Init(&st, polyKey);
    poly1305Aead(&st, aad, aadLen, in, ctLen);

    unsigned char mac[16];
    poly1305Finish(&st, mac);
    if (!equalConst(mac, in + ctLen, 16))
        return false;

    chacha20Xor(keyWords, 1, nonceWords, in, out, ctLen);
    return true;
}

} // namespace Portable
} // namespace JZCrypto
