#ifndef JZ_NET_WORK_ACCESS_MANAGER_H_
#define JZ_NET_WORK_ACCESS_MANAGER_H_
#include <mutex>
#include <vector>
#include "JZNetObject.h"
#include "JZByteArray.h"
#include "JZNetClient.h"
#include "JZNetworkRequest.h"
#include "JZNetworkReply.h"
#include "JZNetworkCookie.h"
#include "JZOptional.h"
#ifdef HAS_JZCompress
#include "JZCompress.h"
#endif

// 单条连接的代理隧道状态：http CONNECT 隧道 / SOCKS5 隧道。
// 只负责协议报文与握手状态机，不直接做网络 I/O，由 JZNetworkConnect 按 Action 执行。
struct JZFRAMEWORK_API JZProxyTunnel
{
    enum Type { None = 0, HttpConnect, Socks5 };
    enum Phase {
        PhaseNone = 0,
        PhaseConnectSent,          // http 代理：CONNECT 已发，等 200
        PhaseTunnelUp,             // 隧道已就绪，后续按普通 HTTP 响应解析
        PhaseSocks5GreetingSent,   // SOCKS5：版本/认证方法协商已发，等服务端选方法
        PhaseSocks5AuthSent,       // SOCKS5：用户名/密码认证已发，等认证结果
        PhaseSocks5RequestSent,    // SOCKS5：CONNECT 请求已发，等绑定响应
    };
    enum Action {
        ActionWait,        // 数据不足，继续等
        ActionFail,        // 协议错误 / 代理拒绝
        ActionWrite,       // 把 outData 写出去
        ActionTlsInit,     // 隧道就绪且目标 https，发起 TLS 握手
        ActionSendRequest, // 隧道就绪且目标 http，直接发真实请求
    };

    Type type = None;
    Phase phase = PhaseNone;
    std::string targetHost;        // 真实目标主机（SNI / CONNECT / SOCKS5 用）
    int targetPort = 443;          // 真实目标端口
    bool targetIsHttps = false;    // 隧道内真实目标是否为 https
    std::string httpAuth;          // http 代理认证头值 "Basic ..."（用于 CONNECT）
    std::string user;              // RFC1929 用户名（空 = 不认证）
    std::string password;          // RFC1929 密码
    bool remoteDns = false;        // socks5h=true(ATYP=3 远端解析)；socks5=false(ATYP=1 本地解析)

    std::string buildConnectRequest() const;   // http CONNECT 请求
    std::string buildSocks5Greeting() const;   // SOCKS5 版本/方法协商
    std::string buildSocks5Auth() const;       // RFC1929 用户名/密码认证
    std::string buildSocks5Connect() const;    // SOCKS5 CONNECT 请求
    // 解析 m_buffer 中已追加的 SOCKS5 握手响应（消费掉的字节从 buffer 移除）。
    // ActionWrite 时 outData 为要发出的报文。
    Action stepSocks5(JZByteArray &buffer, std::string &outData);
};

class JZFRAMEWORK_API JZNetworkConnect : public JZNetObject
{
public:
    JZNetworkConnect(JZNetworkAccessManager *manager);
    ~JZNetworkConnect();

jz_signals:
    JZSigVoid sigDisconnected;

protected:
    friend JZNetworkAccessManager;
    friend JZNetworkReply;

    enum JZKeepAlive
    {
        KeepAliveAuto,
        KeepAliveOff,
    };

    virtual void onNetEvent(JZNetResEvent* event) override;
    virtual void timerEvent(JZTimerEvent *event) override;
    void emitFinish(JZNetworkReply::NetworkError error);

    std::string url();
    void open(const std::string& url);
    void reopen();
    void close();
    
    JZByteArray getHttpBody(const JZByteArray& data);
    void appendChunk(const JZByteArray& data);

    // 内部辅助：按 Content-Encoding 解压（作为成员以便访问 JZNetworkReply 的 protected 头字段）
#ifdef HAS_JZCompress
    static bool jzApplyContentEncoding(JZNetworkReply *reply, JZByteArray& body);
#endif

    void resetConnection();   // keep-alive：重置状态以便复用连接
    void closeConnection();   // 真正关闭底层连接

    void updateRequestKeepAlive(const JZNetworkRequest &request);

    std::string m_url;
    std::string m_hostKey;    // 连接池 key：区分直连 / http代理转发 / https代理隧道（按物理连接模式复用）

    JZByteArray m_chunkBuffer;
    JZNetworkReply *m_reply;
    JZNetworkAccessManager* m_manager;
    JZByteArray m_buffer;             // 统一缓冲：代理 CONNECT 响应 / 普通响应头+body / chunked 解压后的压缩体（按阶段复用）
    bool m_responseActive = false;     // 无 Content-Length 且非 chunk 的分段响应：等连接关闭收尾

    int m_timeId;
    int64_t m_recvTime;
    bool m_chunkMode;
        
    // Content-Encoding 为 gzip/x-gzip/deflate：解析响应头时确定算法；appendChunk 据此惰性创建
    // JZDecompressStream，每收到一块就增量 write() 解压，避免整段缓冲 + 收尾一次性解压。
    bool m_compressed = false;                              // 本响应是否为受支持的压缩编码
#ifdef HAS_JZCompress
    JZCompressAlgorithm m_compressAlgo = JZCompressAlgorithm::GZip;  // 配合 m_compressed
    JZDecompressStream *m_decompress = nullptr;             // 流式解压器（惰性创建，响应结束/复用/出错时释放）
#endif
    bool m_closing;           // 正在关闭/已标记回收，禁止再被复用
    // 本连接是否保持复用: 由请求意图(m_keepAlive, 来自请求 Connection 头)与响应
    // Connection 头(m_respClose)共同决定(见 shouldCloseConnection)。
    JZKeepAlive m_keepAlive = KeepAliveAuto;   // 请求声明的复用意图(KeepAliveAuto=由响应决定)
    bool m_respClose = false;                  // 解析服务器响应 Connection 头得到: 响应要求关闭

    // 综合请求意图与响应头, 判定响应结束后是否应关闭连接(不入库复用)
    bool shouldCloseConnection() const;

    JZProxyTunnel m_proxy;             // 代理隧道状态（None = 直连）
};

// 代理配置：对 http 与 https 目标均生效。
//  - Http 类型：
//      http  目标：连接到代理地址，并在请求行使用绝对 URL（由 JZNetworkRequest 生成），
//                 代理据此把请求转发到真实主机；响应原样返回。
//      https 目标：连接到代理地址后，先发送 CONNECT host:port 建立隧道，再在隧道上做 TLS 握手，
//                 之后发送正常的 https 请求；代理仅盲转发加密流量。
//  - Socks5 类型（含 socks5h）：http / https 目标都先经 SOCKS5 CONNECT 建立到真实目标的 TCP 隧道，
//      socks5h 用 ATYP=3 把域名交给代理端解析（远端 DNS），socks5 用 ATYP=1 本地解析后发 IP。
//      隧道建好后：https 目标在隧道上做 TLS 握手，http 目标直接发送普通（非绝对 URI）HTTP 请求。
struct JZFRAMEWORK_API JZProxyConfig
{
    enum Type { Http = 0, Socks5 };

    std::string host;         // 代理主机（如 "127.0.0.1"）
    int port = 0;             // 代理端口
    std::string user;         // 代理认证用户名（可选；SOCKS5 走 RFC1929）
    std::string password;     // 代理认证密码（可选）
    Type type = Http;         // 代理协议类型，默认 Http 保持兼容
    bool remoteDns = false;   // socks5h=true：远端解析 DNS；socks5=false：本地解析

    // 从代理 URL 解析:
    //   http://[user:pass@]host:port    -> Http
    //   socks5://[user:pass@]host:port  -> Socks5（本地解析）
    //   socks5h://[user:pass@]host:port -> Socks5（远端解析）
    // scheme 与 userinfo 均可省略（省略 scheme 视为 Http）；解析失败返回 host 为空的对象。
    static JZProxyConfig fromUrl(std::string url);
};

class JZFRAMEWORK_API JZNetworkAccessManager : public JZObject
{
public:
    JZNetworkAccessManager(JZObject *parent = nullptr);
    ~JZNetworkAccessManager();

    JZNetworkReply *get(const JZNetworkRequest &request);
    JZNetworkReply *post(const JZNetworkRequest &request, const JZByteArray &buffer);

    // 设置代理（http / https 目标均生效；传空 host 的配置即视为关闭）
    void setProxy(const JZProxyConfig &proxy);
    const JZOptional<JZProxyConfig> &proxy() const;

    // 连接池管理
    void setMaxConnectionsPerHost(int n);
    int maxConnectionsPerHost() const;
    void setConnectionIdleTimeout(int64_t ms);
    int64_t connectionIdleTimeout() const;

    // 统一设置 HTTPS 客户端 TLS 配置(需在发起请求前设置)
    void setSsl(const JZSSLConfig &ssl);

    // ---- Cookie(客户端自动存取, 默认开启) ----
    // 收到响应里的 Set-Cookie 自动存下来(按域/路径/Secure, 处理 Max-Age/Expires),
    // 之后同域同路径的请求自动补 Cookie 头。业务自己设了 Cookie 头时以业务的为准, 不覆盖。
    // 只做「存取」: sid 对应的用户是谁、是否登录, 仍由业务自己校验。
    void setCookieJarEnabled(bool on);
    bool cookieJarEnabled() const;
    void clearCookies();
    int cookieCount() const;
    std::vector<JZNetworkCookie> cookies() const;   // 快照(线程安全)

protected:    
    friend JZNetworkConnect;

    // 发请求前补 Cookie 头(业务显式设置的 Cookie 头优先)。返回 true 表示本次是自动注入的
    bool applyCookies(JZNetworkRequest &request);
    // 响应头解析后保存 Set-Cookie(由 JZNetworkConnect 调用)
    void saveCookies(const JZUrl &url, const std::vector<std::string> &setCookieHeaders);

    JZNetworkConnect* findIdleConnection(const std::string &hostKey);
    void evictIdleConnection(const std::string &hostKey);
    int connectionCount(const std::string &hostKey);

    std::string hostKey(const JZNetworkRequest& request) const;
    void open(JZNetworkReply *reply, const JZNetworkRequest &request);
    void onDisconnected();

    // 重定向：返回 true 表示已发起重定向请求（未结束 reply）
    bool followRedirect(JZNetworkReply *reply, const std::string &location);

    std::vector<JZNetworkConnect*> m_netConnects;

    int m_maxConnectionsPerHost;     // 每个主机最大连接数
    int64_t m_connectionIdleTimeoutMs; // 空闲连接回收超时

    // HTTPS 客户端 TLS 配置
    JZSSLConfig m_ssl;              // 客户端 TLS 配置
    JZOptional<JZProxyConfig> m_proxyConfig;   // 代理（Http / Socks5，http / https 目标均生效；空 = 不启用）

    JZNetworkCookieJar m_cookieJar;
    bool m_cookieJarEnabled = true;
    mutable std::mutex m_cookieMutex;   // get/post 可能跨线程调用, jar 是共享状态
};

#endif // !JZ_NET_WORK_ACCESS_MANAGER_H_
