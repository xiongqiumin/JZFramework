// JZAuthModule —— 鉴权域: 会话解析、/api/* 的总闸、登录失败封禁
//
// 鉴权模型: 用户名 + 密码登录(PBKDF2 + salt 入库); 登录成功随机生成 session token,
// 只把 sha256(token) 存 sessions 表并设过期时间, 原文给 cookie / Bearer 当缓存。
//   · 只护 /api/*: 静态页/JS/CSS 不护, 否则连登录页都打不开;
//   · TLS 只保证"路上没人看", 不保证"对面是谁", 所以两层必须同时开。
//
// ⚠ 会话 token 的取值优先级(cookie > X-JZ-Token > Authorization: Bearer)见 sessionTokenOf。
//   **不支持** ?token=: URL 会进浏览器历史 / Referer / 反代 access log, TLS 保护不了这些记录。
#ifndef JZ_AUTH_MODULE_H_
#define JZ_AUTH_MODULE_H_

#include <map>
#include <string>

#include "JZServerModule.h"

class JZHttpRequest;
class JZHttpServerClient;

class JZAuthModule : public JZServerModule
{
public:
    explicit JZAuthModule(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent = nullptr);
    ~JZAuthModule() override;

    // 从 cookie / X-JZ-Token / Authorization: Bearer 取会话 token(缓存, 不是密码)
    std::string sessionTokenOf(const JZHttpRequest &req) const;
    // 登录守卫: 取会话 / 校验; 无效时 valid=false(userId 为空)。
    // ⚠ 不回包: 调用方(handler)按自己的语义决定 401 还是跳登录页。
    JZChatSession sessionOf(const JZHttpRequest &req) const;
    // /api/* 的鉴权总闸(挂在 JZHttpServer::setAuthFilter 上): 白名单放行, 其余按角色判定。
    // 返回 false 表示已经回过包。
    bool httpAuthGuard(JZHttpServerClient *client, const JZHttpRequest &req);
    // handler 内部再要一道管理员门禁(返回 false 已回包)
    bool adminGuard(JZHttpServerClient *client, const JZHttpRequest &req);

    // 登录失败封禁: 命中返回 true 并已回包(retryAfterSec 填剩余秒数)
    bool loginBanned(JZHttpServerClient *client, const JZHttpRequest &req, int &retryAfterSec);
    void noteLoginFail(const std::string &ip);
    void noteLoginOk(const std::string &ip);
    // 定期丢过期记录: 否则被扫过的 IP 会一直留在 map 里(内网端口被公网扫是常态)。
    // 由 5s 巡检调用。
    void pruneAuthFails();

private:
    // ---- 登录失败计数与临时封禁(按客户端 IP) ----
    // 计数窗口 5 分钟; 命中阈值后封 authBanSeconds 秒。只影响 /api/*, 静态页照常能打开
    // (否则被封的人连"我在被哪台服务拒绝"都看不到)。
    struct AuthFailRecord
    {
        int fails = 0;
        int64_t windowStart = 0;   // JZPlatform::getTickCountMs()
        int64_t banUntil = 0;      // > now 表示封禁中
    };
    std::map<std::string, AuthFailRecord> m_authFails;
    JZMutex m_authMutex;
};

#endif // JZ_AUTH_MODULE_H_