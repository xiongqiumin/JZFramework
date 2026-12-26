#ifndef JZ_PBKDF2_H_
#define JZ_PBKDF2_H_

#include "JZByteArray.h"

// OpenSSL 实现的 PBKDF2-HMAC-SHA256, 位于 JZCrypto 命名空间下。
// 与 Python hashlib.pbkdf2_hmac("sha256", ...) 完全同口径(块序号大端)。
namespace JZCrypto
{
    // 返回 dkLen 字节; 参数非法 / OpenSSL 失败返回空 JZByteArray。
    JZFRAMEWORK_API JZByteArray pbkdf2HmacSha256(const char *password, int passwordLen,
                                                 const char *salt, int saltLen,
                                                 int iterations, int dkLen);
    inline JZByteArray pbkdf2HmacSha256(const JZByteArray &password,
                                        const JZByteArray &salt,
                                        int iterations, int dkLen)
    {
        return pbkdf2HmacSha256(password.constData(), (int)password.size(),
                                salt.constData(), (int)salt.size(), iterations, dkLen);
    }
}

#endif // !JZ_PBKDF2_H_
