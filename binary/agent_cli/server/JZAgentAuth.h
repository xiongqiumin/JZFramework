#ifndef JZ_AGENT_AUTH_H_
#define JZ_AGENT_AUTH_H_

#include <string>

#include "JZHttpCookie.h"

// ---------------------------------------------------------------------------
// 账号体系工具集: 用户名 + 密码登录, token 只是会话缓存。
//
//   · 密码用 PBKDF2-HMAC-SHA256 + 每账号独立随机 salt 入库, 不存明文;
//   · 登录成功后**随机生成** session token, 服务端只存 sha256(token);
//     原始 token 下发到 cookie(浏览器)或响应体(脚本 Bearer), 并不由密码推导 ——
//     由密码算出来的 token 等价于长期口令, 改密前无法单独吊销, 不能当缓存用;
//   · **单会话**: 同一账号只保留一条有效会话, 重新登录会把旧设备顶下线;
//   · token 不设过期时间(expires_at=0), 退出登录 / 改密 / 删号 / 重新登录才会失效。
//
// C++ 与 server/tools/init_db.py 的 KDF 参数必须一致(改这里要一起改脚本)。
// ---------------------------------------------------------------------------

// cookie 名。普通用户与管理员共用一个(角色在库里), 页面上靠跳转区分入口。
const char *jzAuthCookieName();

// 随机字节 → 小写 hex: token 32 字节, 管理员重置用的临时密码 12 字节。
std::string jzAuthRandomToken(int bytes = 32);
std::string jzAuthRandomPassword(int bytes = 12);

// 原始 session token → sha256 hex(入库前用)。注意这不是密码哈希。
std::string jzAuthHashToken(const std::string &token);

// PBKDF2-HMAC-SHA256。saltHex/hashHex 都是小写 hex; 失败(参数非法)返回 false。
bool jzAuthHashPassword(const std::string &password,
                        std::string &saltHex, std::string &hashHex);
bool jzAuthVerifyPassword(const std::string &password,
                          const std::string &saltHex, const std::string &hashHex);

// 登录成功下发的 cookie: HttpOnly + SameSite=Strict; secure 由实际协议决定。
JZHttpCookie jzAuthLoginCookie(const std::string &token, bool secure, int days = 0);

// cookie 的持久天数(30 天)。会话 token 本身不设过期(sessions.expires_at=0),
// 这里只决定"浏览器替我们留多久"; /api/auth/me 每次成功都会滑动续期。
int jzAuthCookieDays();

// 退出登录: Max-Age=0
JZHttpCookie jzAuthClearCookie(bool secure);

// 常量时间比较(避免从响应时间上判断 hash 前缀对不对)
bool jzAuthTokenEquals(const std::string &a, const std::string &b);

#endif // !JZ_AGENT_AUTH_H_
