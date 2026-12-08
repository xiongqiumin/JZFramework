#include "JZAgentAuth.h"

#include "JZCrypto.h"          // pbkdf2HmacSha256 / sha256(会话 token 哈希)
#include "crypto/JZSha256.h"

#include <random>

using namespace std;

namespace {

const int kPbkdf2Iterations = 60000;   // ⚠ 与 init_db.py 的 PBKDF2_ITERATIONS 一致
const int kPbkdf2SaltBytes = 16;
const int kPbkdf2KeyBytes = 32;
// cookie 持久天数(和原设计一致, 30 天)。会话 token 本身不设过期(sessions.expires_at=0),
// 这里只决定"浏览器替我们留多久"。GET /api/auth/me 每次成功都会重发本 cookie 把
// Max-Age 重新拉满(滑动续期): 一直用的设备永远不会掉登录, 只有连续闲置超过 30 天
// 才需要重新输密码。⚠ 这不是浏览器上限(400 天), 是业务选择, 别再往大改。
const int kCookieDays = 30;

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

string bytesToHex(const string &bytes)
{
    static const char *kHex = "0123456789abcdef";
    string out;
    out.reserve(bytes.size() * 2);
    for (size_t i = 0; i < bytes.size(); ++i)
    {
        const unsigned char c = (unsigned char)bytes[i];
        out += kHex[c >> 4];
        out += kHex[c & 0x0F];
    }
    return out;
}

bool hexToBytes(const string &hex, string &out)
{
    if (hex.size() % 2)
        return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out.clear();
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2)
    {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out.push_back((char)((hi << 4) | lo));
    }
    return true;
}

// PBKDF2 走 JZCore/OpenSSL 的库函数(与 Python hashlib.pbkdf2_hmac 同口径), 这里只做转换。
string pbkdf2Sha256(const string &password, const string &salt,
                    int iterations, int keyLen)
{
    const JZByteArray out = JZCrypto::pbkdf2HmacSha256(
        password.data(), (int)password.size(),
        salt.data(), (int)salt.size(), iterations, keyLen);
    if (out.size() != keyLen)
        return string();
    return string(out.constData(), out.size());
}

bool constTimeEquals(const string &a, const string &b)
{
    if (a.size() != b.size())
        return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}

} // namespace

const char *jzAuthCookieName()
{
    return "jz_user";
}

int jzAuthCookieDays()
{
    return kCookieDays;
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

string jzAuthRandomPassword(int bytes)
{
    return jzAuthRandomToken(bytes > 0 ? bytes : 12);
}

string jzAuthHashToken(const string &token)
{
    if (token.empty())
        return string();
    return toHex(JZCrypto::sha256(token.data(), token.size()));
}

bool jzAuthHashPassword(const string &password,
                        string &saltHex, string &hashHex)
{
    if (password.empty())
        return false;
    const string saltHexTmp = jzAuthRandomToken(kPbkdf2SaltBytes);
    string salt;
    if (!hexToBytes(saltHexTmp, salt))
        return false;
    const string derived = pbkdf2Sha256(password, salt,
                                        kPbkdf2Iterations, kPbkdf2KeyBytes);
    if (derived.empty())
        return false;
    saltHex = saltHexTmp;
    hashHex = bytesToHex(derived);
    return true;
}

bool jzAuthVerifyPassword(const string &password,
                          const string &saltHex, const string &hashHex)
{
    if (password.empty() || saltHex.empty() || hashHex.empty())
        return false;
    string salt;
    if (!hexToBytes(saltHex, salt))
        return false;
    const string derived = pbkdf2Sha256(password, salt,
                                        kPbkdf2Iterations, kPbkdf2KeyBytes);
    if (derived.empty())
        return false;
    return constTimeEquals(bytesToHex(derived), hashHex);
}

JZHttpCookie jzAuthLoginCookie(const string &token, bool secure, int days)
{
    if (days <= 0)
        days = kCookieDays;
    JZHttpCookie c;
    c.name = jzAuthCookieName();
    c.value = token;
    c.path = "/";
    c.maxAge = days > 0 ? days * 24 * 3600 : -1;
    c.httpOnly = true;
    c.secure = secure;
    // Strict: 跨站请求连 cookie 都带不上, 是"会话 token 存 cookie"模型下最重要的一道防线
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
    return constTimeEquals(a, b);
}
