// JZSiteModule —— 体验页域: agent 产出的页面怎么被访问到
//
// 三个入口:
//   /site/<botUserId>/<rel>          静态页: agent 产出的 html/图片, 同源 + CSP sandbox
//   /site-app/<botUserId>/<页面目录>/ 动态页: 执行目录里的 server.js / server.ts(见 JZSiteRuntime)
//   /api/site/data/<token>           页面里浏览器 JS 的数据 API(GET 读 / POST 写)
//
// ⚠ 三条都要求登录(体验页可能包含内部产品设计稿), 但**页面**不是 API:
//   未登录一律 302 跳 /login, 不扔一个 401 纯文本给用户。
// ⚠ 硬门是 CSP sandbox: 没有它, agent 产出的任意 HTML 就能以同源身份调 /api/*,
//   等于把管理接口交给一个模型生成的文件。
#ifndef JZ_SITE_MODULE_H_
#define JZ_SITE_MODULE_H_

#include <string>

#include "JZServerModule.h"

class JZHttpRequest;
class JZHttpServerClient;

class JZSiteModule : public JZServerModule
{
public:
    explicit JZSiteModule(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent = nullptr);
    ~JZSiteModule() override;

    // site.enabled 时建运行时(限额/tsc 路径/apiBase); 关了就只走 /site/ 静态
    bool startRuntime(std::string &note);

    // 页面: server_web/<name>, 找不到回 404
    void servePage(JZHttpServerClient *client, const JZHttpRequest &req, const std::string &name);
    // 未知路径: /api/* 回 JSON 404, 其它回 404 页面(404.html)。
    // 单页只接管**已知路由** —— 把一切未知 URL 都当 200 的壳, 会让"地址写错/静态资源丢了"
    // 变成静默 200。
    void onNotFound(JZHttpServerClient *client, const JZHttpRequest &req);

    // 体验页静态文件(同源, 强制 CSP sandbox)
    void onSiteFile(JZHttpServerClient *client, const JZHttpRequest &req);
    // 体验页动态后端: 执行页面目录里的 server.js / server.ts
    void onSiteApp(JZHttpServerClient *client, const JZHttpRequest &req);
    // 页面数据 API: /api/site/data/<token>(页面里的浏览器 JS 调)
    void onApiSiteData(JZHttpServerClient *client, const JZHttpRequest &req);

private:
    // /site-app/<botUserId>/<页面目录>/ 的目录解析: 结果必须在 bot 目录内, 且已存在。
    // 失败时 error 是给用户看的一句话(404/403 由调用方定状态码)。
    bool siteDirOf(const std::string &botUserId, const std::string &pageRel,
                   std::string &dir, std::string &error);
};

#endif // JZ_SITE_MODULE_H_