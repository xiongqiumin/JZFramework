// JZHttpUtil —— HTTP 出入口的机械逻辑(回包 / 取来源 / CSRF / SSE 帧 / JSON 小工具)
//
// 为什么单独一个文件:
//   拆文件之前, JZAgentHttpServer.cpp 与 JZAgentChatService.cpp 各自带了一份 respondJson /
//   respondText / requirePost / isClientHttps / clientIpOf / makeSseFrame / sseChunk /
//   parseJson —— 两个翻译单元看不见彼此的 static, 于是"怎么回包"这种纯机械逻辑抄了两份,
//   抄的过程中就开始走偏(错误响应一处包 {"error":...} 一处回裸串; POST 校验一处带方法名)。
//   这里收成唯一一份, 两个 cpp 都用它。
//
// ⚠ 这里只放**无状态**的机械逻辑。要碰 server 状态(会话/号池/连接表)的一律在子模块里。
#ifndef JZ_HTTP_UTIL_H_
#define JZ_HTTP_UTIL_H_

#include <string>
#include <vector>

#include "JZJson.h"
#include "JZHttpServer.h"     // JZHttpServerClient / JZHttpRequest / JZHttpRespone
#include "JZPlatform.h"

class JZThreadPool;

// 慢请求探针: 本地部署没有"网络抖动", 页面上的"请求超时"只可能是这里阻塞了事件循环。
// 超过 500ms 就往 stderr 打一行(启动脚本重定向到 logs/server.err.txt), 直接看是哪条接口。
// 同时把自己的耗时作为一步 mark 进当前请求的 JZHttpReqTimer(无论是否超 500ms), 便于在
// /api/admin/stats 里按接口看分步耗时; 异步链路通过 client->reqTimer() 把计时器传过去继续打点。
struct SlowReqGuard
{
    const char *name;
    long long t0;
    JZHttpReqTimer *timer;
    explicit SlowReqGuard(const char *n)
        : name(n), t0(JZPlatform::getTickCountMs()), timer(JZHttpReqTimer::currentTimer())
    {
        if (timer)
            timer->beginStep(name);
    }
    ~SlowReqGuard()
    {
        const long long dt = JZPlatform::getTickCountMs() - t0;
        if (timer)
            timer->endStep(name);
        if (dt >= 500)
        {
            fprintf(stderr, "[slow] %s %lldms", name, dt);
            if (timer)
                fprintf(stderr, " steps=[%s]", timer->stepsSummary().c_str());
            fprintf(stderr, "\n");
            fflush(stderr);
        }
    }
};

// ---- 回包 ----

// JSON 回包。code>=400 且 v 是裸字符串时统一包成 {"error": "..."}:
// 以前 4xx/5xx 有的回对象、有的回裸字符串, 而裸字符串在 JSON 里就是个 string ——
// 前端取 j.error 永远是 undefined, 网页上只剩一句"HTTP 404"。在这里收口, 所有接口统一。
void respondJson(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                 const Json::Value &v, const JZHttpCookie *cookie = nullptr);

// 线程池版 JSON 回包: 主线程传入已构造好的 Json::Value(读共享状态的活已完成),
// worker 上做 FastWriter + gzip, 再回主线程写 socket(client 只能在宿主线程写)。
// pool 为空时退化为同步 respondJson。acceptEncoding 由主线程拷出(req 是局部变量)。
void respondJsonPooled(JZThreadPool *pool, JZHttpServerClient *client,
                       const std::string &acceptEncoding, int code,
                       const Json::Value &v, const JZHttpCookie *cookie = nullptr);

// 异步回包(等 cli 跑完才回, 那时请求对象早没了): 没有 req 可传, 只能用 buffer 版本。
// acceptEncoding 由 TaskWaiter/PendingFs 在挂起时记下, 回包时照提交方的能力压缩。
// 计时器由 server 拥有, client->response 走到 sendFinished 时统一收尾。
void respondJsonAsync(JZHttpServerClient *client, int code, const Json::Value &v,
                      const std::string &acceptEncoding = std::string());

void respondText(JZHttpServerClient *client, const JZHttpRequest &req, int code,
                 const std::string &text,
                 const std::string &ctype = "text/plain; charset=utf-8",
                 const std::string &cacheControl = std::string(),
                 const std::string &vary = std::string());

// 页面类资源未登录时跳 /login, 并带上 next=原路径; 登录页成功后回跳。
// 只用于页面, /api/* 仍然回 401 JSON 让前端统一跳登录。
void redirectToLogin(JZHttpServerClient *client, const JZHttpRequest &req);

// 有副作用的接口只接受 POST。
// 为什么: 浏览器能被第三方页面用 <a href> / <meta refresh> / location.href 指使, 带着
// 受害者的 cookie 发一次**顶层 GET** —— 那是 CSRF, 不是"缺 token", 所以 token 校验拦不住。
// 而跨站 POST 在 SameSite=Lax|Strict 下都带不上 cookie, 于是"方法必须是 POST"从协议层
// 把这条路堵死, 和 isCrossSiteRequest(来源校验)互为兜底(一个管旧浏览器, 一个管新浏览器)。
// 参数仍可以用 query 传(POST /api/tasks/cancel?id=x 完全合法) —— 限制的是**方法**。
bool requirePost(JZHttpServerClient *client, const JZHttpRequest &req);

// ---- 来源判定 ----

// 浏览器到服务端那一跳是不是 https —— 决定 cookie 要不要带 Secure。
//   直连: 后端开了 TLS 就是 https;
//   前面挂 nginx 时: 后端是明文, 看 X-Forwarded-Proto(多级代理可能是 "https, http", 取第一段)。
bool isClientHttps(const JZHttpRequest &req, bool backendTls);

// 客户端 IP —— 这是**部署策略**, 归应用层; 框架的 req.remoteAddr() 永远只报 TCP 对端。
//   trustProxy=false(默认): 直接用对端地址。
//   trustProxy=true: 前面确实挂了 nginx 之类、且监听端口只对反代可达, 才取 X-Forwarded-For
//     首段(多级代理是逗号列表, 最左 = 最初的客户端)。首段必须"看着像 IP"才采用:
//     这个头完全由客户端控制, 不校验形态就能塞几 KB 垃圾进来, 而它会成为按 IP 失败计数
//     的 key —— 等于把内存放大倍数交给对方。
std::string clientIpOf(const JZHttpRequest &req, const std::string &peerIp, bool trustProxy);

// CSRF 判定: 这个 /api/* 请求是不是"别的站点"发起的。
// 判定顺序: 1) Sec-Fetch-Site(现代浏览器必发, 只有 cross-site 算攻击);
//           2) 没有它(旧浏览器)用 Origin / Referer 的 host 与 Host 比;
//           3) 两者都没有(curl / 脚本): 放行 —— 非浏览器没有"自动携带 cookie"这回事。
bool isCrossSiteRequest(const JZHttpRequest &req);

// ---- SSE ----

// 一帧 SSE。payload 里的换行要压成空格: SSE 的 data 必须单行。
std::string makeSseFrame(const std::string &event, const std::string &payload);

// chunked 编码的一帧(网页常连是裸 HTTP + 手动分块, 不走框架的 chunked)。
std::string sseChunk(const std::string &frame);

// ---- JSON 小工具 ----

// 文本 -> JSON 对象; 解析失败或 null 返回 false
bool parseJsonText(const std::string &text, Json::Value &out);

// Json::Value -> 一行文本(去掉 FastWriter 结尾的换行)
std::string toJsonLine(const Json::Value &v);

// 一行文本 -> JSON(解不开就原样当字符串); 用于把落库的 JSONL 事件行还原成结构
Json::Value looseJson(const std::string &text);

// JSON 字符串数组 -> Json 数组(逐项 looseJson)
Json::Value jsonStringArray(const std::vector<std::string> &items);
Json::Value jsonStringArrayFrom(const std::vector<std::string> &items, size_t begin, size_t end);

// A2A SendMessage 的 Message -> cli /task 需要的纯文本指令(只在这里转换一次)
std::string messageText(const Json::Value &body);

// 整文件读成文本(证书/私钥/日志都是文本); 读不到返回 false
bool readTextFile(const std::string &path, std::string &out);

#endif // JZ_HTTP_UTIL_H_