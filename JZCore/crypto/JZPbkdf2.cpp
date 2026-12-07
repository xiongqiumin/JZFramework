#include <openssl/evp.h>
#include "JZPbkdf2.h"

namespace JZCrypto
{

JZByteArray pbkdf2HmacSha256(const char *password, int passwordLen,
                             const char *salt, int saltLen,
                             int iterations, int dkLen)
{
    if (passwordLen < 0 || saltLen < 0 || iterations <= 0 || dkLen <= 0)
        return JZByteArray();

    JZByteArray out;
    out.resize(dkLen);
    const int ok = PKCS5_PBKDF2_HMAC(password, passwordLen,
                                     (const unsigned char *)salt, saltLen,
                                     iterations, EVP_sha256(),
                                     dkLen, (unsigned char *)out.data());
    if (ok != 1)
        return JZByteArray();
    return out;
}

} // namespace JZCrypto
