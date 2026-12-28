#ifndef JZ_HTTP_SERVER_H_
#define JZ_HTTP_SERVER_H_
#include <map>
#include <memory>
#include <vector>
#include <functional>
#include "JZNetObject.h"
#include "JZHttpRequest.h"
#include "JZHttpRespone.h"
#include "JZHttpRoute.h"
#include "JZHttpHandler.h"

class JZHttpServer;

// -------- 多步请求计时器 --------
// 所有权归 JZHttpServer(onHttpMessage 创建、sendFinished / client 析构时通知 server finish 并删除);
// client 与异步链路只持裸指针, 无锁(全程主线程事件循环, 不会并发)。
//   · 同步阶段: onHttpMessage 把当前 timer 挂到线程局部, SlowReqGuard 析构时 mark 一步;
//   · 异步阶段: 异步回包前经 client->reqTimer() mark("wait_..."), sendFinished 统一 finish。
struct JZHttpReqStep
{
    std::string name;
    long long ms = 0;        // 该步耗时
    long long totalMs = 0;   // 到该步结束的累计耗时
};

class JZFRAMEWORK_API JZHttpReqTimer
{
public:
    explicit JZHttpReqTimer(std::string uri);

    // 直接打一个分步点: 耗时 = 距上一次 mark(或请求开始)
    void mark(const std::string &name);
    // 作用域式分步(供 SlowReqGuard): 构造 begin、析构 end; 若中途 finish 会强制结算未结束的步
    void beginStep(const std::string &name);
    void endStep(const std::string &name);
    // 结束并回调一次(幂等); 先结算所有未结束的步, 再冻结 totalMs
    void finish();
    bool finished() const { return m_finished; }

    long long totalMs() const;
    const std::string &uri() const { return m_uri; }
    const std::vector<JZHttpReqStep> &steps() const { return m_steps; }
    std::string stepsSummary() const;   // "api/tasks=3ms,serialize=12ms"

    using Hook = std::function<void(const JZHttpReqTimer &)>;
    void setHook(Hook hook) { m_hook = std::move(hook); }

    // 当前线程正在处理的请求计时器(仅同步阶段有效, 供 SlowReqGuard 自动打点)
    static JZHttpReqTimer *currentTimer();
    static void setCurrentTimer(JZHttpReqTimer *timer);

private:
    struct OpenStep { std::string name; long long t0; };
    void addStep(const std::string &name, long long ms, long long now);

    std::string m_uri;
    long long m_t0;
    long long m_last;
    long long m_totalMs = -1;
    bool m_finished = false;
    std::vector<JZHttpReqStep> m_steps;
    std::vector<OpenStep> m_open;   // 进行中的 step 栈
    Hook m_hook;
};

class JZFRAMEWORK_API JZHttpServerClient : public JZNetObject
{
public:
    JZHttpServerClient(JZObject *parent = nullptr);
    ~JZHttpServerClient();

    void setHandle(JZHttpHandler *handle);
    // 本次请求的计时器(所有权在 JZHttpServer; 这里只持裸指针, 供异步回包链路继续打点)
    JZHttpReqTimer *reqTimer() const { return m_reqTimer; }
    void setReqTimer(JZHttpReqTimer *t) { m_reqTimer = t; }
    void response(const JZByteArray &buffer);
    // 发送完整响应并按请求的 Accept-Encoding 自动压缩正文(Content-Encoding: gzip/deflate)
    void response(const JZHttpRespone &resp, const JZHttpRequest &req);

    // 流式写入，is_finish=true 时结束响应（复用/关闭连接）
    void write(const JZByteArray &data, bool is_finish);  
    void write(const char *data, int size, bool is_finish);

protected:
    friend JZHttpServer;

    virtual void onNetEvent(JZNetResEvent *event) override;
    void sendFinished();

    JZHttpHandler *m_handle = nullptr;
    bool m_keepAlive = true;  // HTTP/1.1 默认 keep-alive, HTTP/1.0 由 Connection 头决定
    // 响应是否自定界: 含 Content-Length 或 Transfer-Encoding: chunked 时可复用 keep-alive 连接;
    // 否则(如 SSE 流式无 Content-Length)只能靠关闭连接来界定响应结束, sendFinished() 据此自动关连接。
    bool m_responseDelimited = true;
    bool m_responseStarted = false;   // 是否已从首段写入解析过响应头
    std::string m_headAccum;          // 累积响应头(头可能被拆分到多次写入)
    JZHttpReqTimer *m_reqTimer = nullptr;  // 本次请求的多步计时器(所有权在 server)
};

class JZFRAMEWORK_API JZHttpServer : public JZNetObject
{
public:
    JZHttpServer(JZObject *parent = nullptr);
    ~JZHttpServer();

    bool listen(int port);
    bool listen(std::string ip, int port);
    void close();
    bool isListening() const;

    // HTTPS 服务端 TLS 配置见基类 JZNetObject::setSsl(caPem, certPem, keyPem)。
    // 例: server.setSsl("", serverCert, serverKey);  // 单向认证
    //     server.setSsl(caCert, serverCert, serverKey);  // 双向认证

    //path 语法 和 flask 类似, 具体见 JZHttpRoute 文档
    void addRoute(const std::string& path, JZHttpHandler* handler);

    // 鉴权钩子: 在路由分发**之前**调用, 返回 false 表示"已自行回过包(如 401)", 本次请求结束。
    // 放在这里而不是塞进每个 handler: 路由有十几条, 漏一条就是漏洞。
    // 参数是原始 request(路径 / 查询串 / 头 / cookie 都可读)。
    void setAuthFilter(std::function<bool(JZHttpServerClient *, const JZHttpRequest &)> filter);

    // 请求耗时钩子: 每次请求结束(正常分发/鉴权拦截/404/异步回包)后回调一次,
    // 参数是完整的多步计时器(uri + totalMs + steps)。放框架层是为了不漏路由 —— 聚合由应用侧做。
    void setRequestTimingHook(std::function<void(const JZHttpReqTimer &)> hook)
    { m_requestTimingHook = hook; }

    // 提前结束某 client 的请求计时器并删除(如 SSE 长连在握手帧后即收尾);
    // 正常请求由 client->sendFinished / 析构自动调用, 幂等。
    void finishReqTimer(JZHttpServerClient *client);

protected:
    friend JZHttpServerClient;

    virtual JZNetObject *onAccept(uint64_t conn, const JZNetAddr &addr) override;
    virtual void onNetEvent(JZNetResEvent *event) override;
    void onHttpMessage(JZHttpServerClient *client, const JZByteArray &buffer);

    JZHttpRoute m_route;
    std::function<bool(JZHttpServerClient *, const JZHttpRequest &)> m_authFilter;
    std::function<void(const JZHttpReqTimer &)> m_requestTimingHook;
    // 请求计时器所有权表: client -> 计时器(client 断开/回包完成时删除)
    std::map<JZHttpServerClient *, std::unique_ptr<JZHttpReqTimer>> m_reqTimers;
};

#endif // ! MG_SERVER_H_
