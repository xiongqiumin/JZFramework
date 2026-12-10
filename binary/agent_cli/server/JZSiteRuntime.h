#ifndef JZ_SITE_RUNTIME_H_
#define JZ_SITE_RUNTIME_H_
// ===========================================================================
// 页面级 server-side JS 运行时(体验页的动态后端)
//
// 目标: bot 产出的页面目录里放一份 server.ts(或手写 server.js), 页面打开时由 server 进程
// 执行它, 于是页面能做"数据驱动"的内容 —— 不需要重启 server、不需要改 C++。
//
// 形态(和虚拟进程同构, 但没有窗口/桌面/截屏):
//   每个"页面应用"(bot 目录 + 页面目录)一条 JZThread, 线程里一份 JZJSEngine;
//   HTTP 线程只负责把请求投进去 + 等结果(带超时), 不执行 JS。
//
// 编译(访客驱动, 没有"发布"这一步):
//   访问 /site-app/<bot>/<页面>/ 时比较 server.ts 与 dist/server.js 的 mtime:
//     · 缺产物 / ts 更新 → 主线程起一个 JZProcess(tsc -p <目录>), **不 waitForFinished**,
//       本次访问立刻回"正在编译, 2s 后自动刷新"页;
//     · 编译完由 sigFinished 收尾: 成功 → 下次访问重建实例加载新 JS;
//       失败 → 把编译器输出做成失败页(带 error TS####), 源没改就一直复用这份失败页;
//     · 没有 server.ts 时直接加载手写的 dist/server.js 或 server.js(不编译)。
//
// 数据通路(**不在引擎里注入任何宿主能力**):
//   server.js 只做"数据面": 拿 ctx、返回内容。需要数据时把 ctx.api 写进页面, 由**浏览器里的
//   JS** 直接 fetch 数据 API(cli server 自己的路由, 不另起服务):
//       GET  <api>?key=k        -> {ok:true, value:<json|null>}
//       POST <api> {key, value} -> {ok:true}      // value = null 表示删除
//   <api> = <本站基址>/api/site/data/<token>, token 按 app 发放(渲染 HTML 时下发);
//   页面在 CSP sandbox 的不透明源里, 所以那条路由给 CORS(*), 鉴权靠 token。
//
// 生命周期(按需加载 + 空闲释放):
//   编译就绪后首个请求 → 建线程 + init 引擎 + eval 脚本 → 执行 → refcount--;
//   refcount==0 且空闲超过 idleMs → 投递 shutdown, 线程退出后销毁(数据在 SQLite 里, 不受影响)。
//
// 用户脚本契约(脚本模式, 不是 ESM):
//   function render(ctx) { ... }   // GET: 返回 HTML 字符串, 或 {status, html|json, contentType}
//   function handle(ctx) { ... }   // POST: 动作
//   ctx = { method, path, page, query, body, user, api }
// ===========================================================================

#include <memory>
#include <string>

#include "json/json.h"

struct JZSiteLimits
{
    int maxApps = 8;             // 同时存活的引擎(线程)上限
    int requestTimeoutMs = 2000; // 单请求 JS 执行上限(到点抢占式中断)
    int idleMs = 120000;         // 无人访问多久后释放(5 分钟)
};

struct JZSiteResponse
{
    int status = 500;
    std::string contentType = "text/plain; charset=utf-8";
    std::string body;
    bool ok = false;            // true = 真的由页面 JS 产出了响应
    std::string error;          // 非空 = 运行时错误原因(给日志/给页面)
};

// 数据 API 的一次读写(在 HTTP 线程上执行, 不经过引擎线程)
struct JZSiteDataResult
{
    bool ok = false;
    std::string json;           // 读: 值(JSON 文本, 不存在 = "null"); 写: 空
    std::string error;
};

class JZSiteApp;

class JZSiteRuntime
{
public:
    JZSiteRuntime();
    ~JZSiteRuntime();

    void setLimits(const JZSiteLimits &limits);
    JZSiteLimits limits() const;

    // 数据 API 的默认基址(不含 token); 实际上 apiUrlFor 会优先用请求里的对外基址。
    void setApiBase(const std::string &base);
    std::string apiBase() const;

    // 取(必要时生成)这个 app 的 API 地址; 同时登记 appDir(数据 API 靠它找库)。
    // publicBase = 本次请求的对外基址("http://host:port"), 浏览器拿到它才能回调数据 API;
    // 传空则退回 setApiBase() 的默认值。
    std::string apiUrlFor(const std::string &appKey, const std::string &appDir,
                          const std::string &publicBase);

    // 随包 tsc 的路径(空 = 页面里有 server.ts 时会报"找不到编译器")。
    void setTscPath(const std::string &path);
    std::string tscPath() const;

    // appKey: 同一个 key 共用一个引擎(建议 botUserId + "|" + 页面目录)
    // request: 给 JS 的 ctx(method/path/page/query/body/user/api)
    JZSiteResponse run(const std::string &appKey, const std::string &appDir,
                       const Json::Value &request);

    // ---- 数据 API(HTTP 线程调用; token 来自 URL 路径) ----
    JZSiteDataResult dataRead(const std::string &token, const std::string &key);
    JZSiteDataResult dataWrite(const std::string &token, const std::string &key,
                               const std::string &jsonValue);

    void shutdown();
    int appCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

#endif // JZ_SITE_RUNTIME_H_
