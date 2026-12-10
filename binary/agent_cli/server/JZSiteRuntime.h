#ifndef JZ_SITE_RUNTIME_H_
#define JZ_SITE_RUNTIME_H_
// ===========================================================================
// 页面级 server-side JS 运行时(体验页的动态后端)
//
// 目标: bot 产出的页面目录里放一份 server.js(编译产物 dist/server.js), 页面打开时由
// server 进程执行它, 于是页面能做"数据驱动"的内容 —— 不需要重启 server、不需要改 C++。
//
// 形态(和虚拟进程同构, 但没有窗口/桌面/截屏):
//   每个"页面应用"(bot 目录 + 页面目录)一条 JZThread, 线程里一份 JZJSEngine;
//   HTTP 线程只负责把请求投进去 + 等结果(带超时), 不执行 JS。
//
// 数据通路(**不做 JS 侧的适配层注入**):
//   页面 JS 用标准的 fetch 调"本地数据 API":
//       GET  <api>?key=k        -> {ok:true, value:<json|null>}
//       POST <api> {key, value} -> {ok:true}      // value = null 表示删除
//   <api> = http://127.0.0.1:<port>/api/site/data/<token>, token 由宿主按 app 发放;
//   server 侧那条 HTTP 路由**只接受 loopback 来源**, 局域网里的浏览器/成员调不到。
//   引擎里的 fetch 只认这个前缀(别的地址直接抛错), 所以页面 JS 也上不了外网。
//   好处: 数据访问是"server 中转", 页面 JS 拿不到任何 C++ 能力(kv/fs/net 都不注入)。
//
// 生命周期(按需加载 + 空闲释放):
//   首个请求 → 建线程 + init 引擎 + eval 用户脚本 → 执行 → refcount--;
//   refcount==0 且空闲超过 idleMs → 投递 shutdown, 线程退出后销毁(数据在 SQLite 里, 不受影响)。
//   判定"动态页"只看文件是否存在(dist/server.js 或 server.js), 老页面零影响。
//
// 用户脚本契约(脚本模式, 不是 ESM):
//   function render(ctx) { ... }   // GET: 返回 HTML 字符串, 或 {status, html|json, contentType}
//   function handle(ctx) { ... }   // POST: 动作
//   ctx = { method, path, page, query, body, user, api }   // api = 上面那个数据 API 基址
//   fetch(ctx.api + '?key=visits').then(...)   —— 引擎里是同步实现, await 也能直接用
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

// 数据 API 的一次读写(在 HTTP 线程上执行, 不经过引擎线程 —— 页面 JS 正卡在 fetch 里等它)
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

    // 数据 API 的对外基址(不含 token), 如 "http://127.0.0.1:8089/api/site/data"。
    // 未设时 ctx.api 为空(页面 JS 调 fetch 会直接报错)。
    void setApiBase(const std::string &base);
    std::string apiBase() const;

    // 取(必要时生成)这个 app 的 API 地址; 同时登记 appDir(数据 API 靠它找库)。
    // publicBase = 本次请求的对外基址("http://host:port"), 浏览器拿到它才能回调数据 API;
    // 传空则退回 setApiBase() 的默认值。
    std::string apiUrlFor(const std::string &appKey, const std::string &appDir,
                          const std::string &publicBase);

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
