#ifndef JZ_AGENT_AUTH_H_
#define JZ_AGENT_AUTH_H_

#include <string>

#include "JZHttpCookie.h"

// ---------------------------------------------------------------------------
// 账号体系的最小工具集(没有 OAuth / 没有密码: token 本身就是凭据)
//
//   · 管理员在后台给用户生成 token, 只在生成的这一刻显示一次;
//   · 库里只存 sha256(token) —— 库被拷走也不能直接拿去登录;
//   · 登录 = 提交 token, 服务端把**同一个 token**写进 cookie(用户说的"token 存 cookie"),
//     下次访问就是身份; 也就是 token 同时是"密码"和"免登陆凭据"。
//
// 为什么不加 salt: token 是 32 字节随机串, 不是人选的口令, 字典/彩虹表无从下手。
// ---------------------------------------------------------------------------

// cookie 名。普通用户与管理员共用一个(角色在库里), 页面上靠跳转区分入口。
const char *jzAuthCookieName();

// 32 字节随机 → 64 位小写 hex
std::string jzAuthRandomToken(int bytes = 32);

// sha256(token) → 64 位小写 hex(入库前用)
std::string jzAuthHashToken(const std::string &token);

// 登录成功下发的 cookie: HttpOnly + SameSite=Strict; secure 由实际协议决定。
JZHttpCookie jzAuthLoginCookie(const std::string &token, bool secure, int days = 30);

// 退出登录: Max-Age=0
JZHttpCookie jzAuthClearCookie(bool secure);

// 常量时间比较(避免从响应时间上判断 token 前缀对不对)
bool jzAuthTokenEquals(const std::string &a, const std::string &b);

#endif // !JZ_AGENT_AUTH_H_
