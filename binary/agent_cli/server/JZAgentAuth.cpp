#include "JZAgentAuth.h"

#include "crypto/JZSha256.h"

#include <random>

using namespace std;

namespace {

string toHex(const JZByteArray &bytes)
{
    static const char *kHex = "0123456789abcdef";
    string out;
    out.reserve((size_t)bytes.size() * 2);
    for (int i = 0; i < bytes.size(); ++i)
    {
        const unsigned char c = (unsigned char)bytes.constData()[i];
        out += kHex[c >> 4];
        out += kHex[c & 0x0F];
    }
    return out;
}

} // namespace

const char *jzAuthCookieName()
{
    return "jz_user";
}

string jzAuthRandomToken(int bytes)
{
    if (bytes <= 0)
        bytes = 32;
    if (bytes > 64)
        bytes = 64;

    // random_device 在 Windows 上走系统 CSPRNG; 再用 mt19937_64 摊开
    random_device rd;
    mt19937_64 gen(((uint64_t)rd() << 32) ^ (uint64_t)rd());

    JZByteArray buf;
    buf.resize(bytes);
    unsigned char *p = (unsigned char *)buf.constData();
    for (int i = 0; i < bytes; ++i)
        p[i] = (unsigned char)(gen() & 0xFF);
    return toHex(buf);
}

string jzAuthHashToken(const string &token)
{
    if (token.empty())
        return string();
    return toHex(JZCrypto::sha256(token.data(), token.size()));
}

JZHttpCookie jzAuthLoginCookie(const string &token, bool secure, int days)
{
    JZHttpCookie c;
    c.name = jzAuthCookieName();
    c.value = token;
    c.path = "/";
    c.maxAge = days > 0 ? days * 24 * 3600 : -1;
    c.httpOnly = true;
    c.secure = secure;
    // Strict: 跨站请求连 cookie 都带不上, 是"cookie 即凭据"模型下最重要的一道防线
    c.sameSite = "Strict";
    return c;
}

JZHttpCookie jzAuthClearCookie(bool secure)
{
    JZHttpCookie c;
    c.name = jzAuthCookieName();
    c.value.clear();
    c.path = "/";
    c.maxAge = 0;
    c.httpOnly = true;
    c.secure = secure;
    c.sameSite = "Strict";
    return c;
}

bool jzAuthTokenEquals(const string &a, const string &b)
{
    if (a.size() != b.size())
        return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}
