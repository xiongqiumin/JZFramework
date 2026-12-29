#ifndef JZ_NODE_LINK_H_
#define JZ_NODE_LINK_H_

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "JZAgentTool.h"
#include "JZNet/JZNetFileTrans.h"   // 文件传输(与本连接的执行面共用同一条 TCP)
#include "JZNet/JZNetPacket.h"      // JZNetPackPtr(onPacket 的入参)
#include "JZObject.h"

class JZNetClient;
class JZNetPack;
class JZTimer;
struct JZVirtualTerminalConfig;

// ---------------------------------------------------------------------------
// JZNodeLink —— cli 侧到一台 link 模式 agent_node 的连接
//
// 角色: node 是 server(JZNetServer), cli 是 client(JZNetClient) —— 方向固定,
//   node 必须能被 cli 连上, 但 node 自己不需要外网(见 docs/agent-hub-design.md §6.1.2)。
//
// 职责:
//   - 按配置连一台 node(带 token 握手), 断线按 1/2/4/…/30s 退避重连;
//   - 允许多条 exec 并发在飞, 每条占节点一台独立终端(session 轮转); 全部占满才拒绝;
//   - 超时双保险: 本地定时器到点发 execCancel 并本地收口, node 侧也有 timeoutMs 兜底。
//
// 多台 node 由 JZAgentCli 管理, 对模型只暴露一个 remote_ssh 工具(按 host 路由)。
// ---------------------------------------------------------------------------
class JZNodeLink : public JZObject
{
public:
    struct Config
    {
        int64_t id = 0;        // endpoints 表分配的全局路由 id
        std::string name;      // 节点名(= remote_ssh 的 host 参数)
        std::string host;      // node 地址
        int port = 7500;
        std::string token;     // 与 node 的 token 一致
    };

    struct ExecResult
    {
        std::string runId;         // 本次运行的 id(带节点前缀, 供 query/cancel 引用)
        bool ok = false;
        bool started = false;      // true = 后台已启动(结果还没定, 用 query 取)
        int exitCode = -1;
        bool timedOut = false;
        int64_t durationMs = 0;
        std::string cwd;
        std::string output;
        std::string error;
    };

    // 查询运行状态与日志(协议保留；节点已不保留运行记录，实际回 found=false)
    struct QueryResult
    {
        std::string runId;         // 节点实际查的那条(省略 run_id 时由节点回填)
        bool found = false;
        bool running = false;
        bool ok = false;
        bool background = false;
        bool timedOut = false;
        int exitCode = -1;
        int64_t durationMs = 0;
        int64_t totalLines = 0;
        int64_t firstLine = 0;
        int64_t readPos = 0;
        std::string text;
        std::string error;
    };

    typedef std::function<void(const ExecResult &)> ExecCallback;
    typedef std::function<void(const QueryResult &)> QueryCallback;

    JZNodeLink(const Config &config, const std::string &clientId, JZObject *parent = nullptr);
    ~JZNodeLink() override;

    const Config &config() const { return m_config; }
    bool online() const { return m_online; }
    // 还有命令在飞(前台或后台)就算忙; 仅作状态展示, exec 不再据此拒绝
    bool busy() const { return !m_pending.empty() || !m_bgRuns.empty(); }
    // 与节点 maxSessions 对齐的并发上限: 每条命令占一台终端, 轮转复用
    static const int kMaxConcurrentRuns = 8;
    const std::string &lastError() const { return m_lastError; }
    const std::string &nodeName() const { return m_nodeName; }
    const std::string &rootDir() const { return m_rootDir; }
    const std::string &shell() const { return m_shell; }

    // 文件传输通道: 与执行面共用这条 TCP(文件包在 onPacket 里按 isFilePack 分流)。
    // 工具的 pushFile/pullFile 等直接用它, 完成走 sigTaskFinished 信号。
    JZNetFileTrans *fileTrans() { return &m_fileTrans; }
    void shareRouteStore(const std::shared_ptr<JZNetFileTrans::RouteStore> &store)
    {
        m_fileTrans.setRouteStore(store);
    }

    // 建立连接(异步; 失败只记状态, 由退避定时器继续重连)
    void connectToNode();

    // 跑一条命令。owner 标识发起它的任务队列, 取消时只停该队列的命令。
    // background=true: 协议层后台(节点立刻回 started, 之后用 query()/cancelRun())；
    // 工具面已不暴露，模型侧靠命令自身 `&`。
    // cwd 空 = 节点工作区根(每条命令都从它开始, 节点侧无状态执行); 工具面不再传 cwd。
    // session 省略 = 从空闲终端里轮转分配一台(工具面不暴露 session); 显式指定则独占那台。
    // 返回 false = 没发起(离线 / 并发已满), error 有原因。
    bool exec(const std::string &command, const std::string &cwd, int timeoutMs, bool background,
              const void *owner, const ExecCallback &cb, std::string &error,
              const std::string &session = std::string());

    // 按 runId 查一次状态与日志(协议保留；节点已不保留运行记录，实际回 found=false)。
    // 同一时刻只允许一条查询在飞(查询是毫秒级的 RPC, 没必要排一队)。
    bool query(const std::string &runId, int tail, const std::string &grep, bool incremental,
               const QueryCallback &cb, std::string &error);

    // 停一条指定的运行(前台或后台)。返回 false = 没发出去(离线 / 已经结束)。
    bool cancelRun(const std::string &runId, std::string &error);

    // 取消指定队列当前在跑的命令(含后台); owner=nullptr 表示不限队列。
    void cancelRunning(const void *owner = nullptr);

jz_signals:
    // 上线/掉线/重连都发一次(管理台与日志用)
    JZSigVoid sigStateChanged;

protected:
    void onConnected();
    void onDisconnected();
    void onPacket(JZNetPackPtr pack);
    void finishPending(const std::string &runId, const ExecResult &result, bool notify);
    void finishQuery(const QueryResult &result, bool notify);
    // 选一台当前空闲的终端(session); 全占满返回空串
    std::string acquireSession();
    void scheduleReconnect();
    // 常驻看门狗(1s): 不在线、且当前不是"连接中/已连接"状态时就发起连接
    void ensureConnected();
    // 保活: 5s 一次 ping。node 侧 20s 收不到就当作本端掉线 —— kill 在跑的命令 + 关连接,
    // 这正是 shell 的语义(终端没了, 前台任务跟着死), 不做断线续跑。
    void sendPing();

    Config m_config;
    std::string m_clientId;

    // 文件传输: setClient 在 connectToNode 里(重连会重建 m_client); 断开时 closeConn(0)
    // 把在途任务逐个判失败(FileTrans 会发 sigTaskFinished)。
    JZNetFileTrans m_fileTrans;
    JZNetClient *m_client = nullptr;
    JZTimer *m_reconnectTimer = nullptr;   // 常驻连接看门狗(1s)
    JZTimer *m_pingTimer = nullptr;   // 保活(仅 online 时跑)
    int m_retryMs = 1000;         // 退避(1/2/4/…/30s)
    int64_t m_nextRetryMs = 0;    // 下一次允许重连的时间(ms since epoch)
    int64_t m_connectAtMs = 0;    // 最近一次 connectToNode 发起时间(判断连接中是否卡死)
    // 保活诊断: 断线时区分"主线程阻塞"(ping 没按时发)和"网络卡"(ping 准时发但 node 没收到)
    int64_t m_lastPingSendMs = 0; // 最近一次 sendPing 的本地时间
    int64_t m_lastPongRecvMs = 0; // 最近一次收到 pong 的本地时间
    // 连接代际: 每次 onConnected 自增。hello 的 3s 超时/日志都要先比对它 ——
    // 否则旧连接的定时器可能在新连接刚建好时触发, 把新连接掐掉。
    int m_connGen = 0;

    bool m_online = false;
    bool m_helloAcked = false;
    std::string m_lastError;

    // node 自述(helloAck 带回来)
    std::string m_nodeName;
    std::string m_rootDir;
    std::string m_shell;

    struct Pending
    {
        std::string runId;
        std::string session;           // 落到节点上的哪台终端(每条命令独占一台)
        ExecCallback cb;
        JZTimer *timer = nullptr;
        int timeoutMs = 0;
        const void *owner = nullptr;   // 发起队列; 仅做身份比较, 不解引用
    };
    // runId -> 在飞的前台命令。多条并发各占一条, 结果按 runId 路由
    std::map<std::string, std::unique_ptr<Pending>> m_pending;

    struct BgRun
    {
        const void *owner = nullptr;   // 发起队列, 用于按 owner 取消
        std::string session;           // 占着的终端, 归还给 acquireSession 用
    };
    // 后台运行: runId -> {发起队列, 终端}。后台也占一台终端直到节点回"结束"
    std::map<std::string, BgRun> m_bgRuns;

    struct QueryPending
    {
        std::string runId;
        QueryCallback cb;
        JZTimer *timer = nullptr;
    };
    std::unique_ptr<QueryPending> m_query;

    int m_runIdGen = 0;
};

// ---------------------------------------------------------------------------
// JZRemoteSshTool —— 模型侧唯一的远端执行入口
//
//   remote_ssh(host, command, timeout_ms?) -> "exit=..时..\n<输出>"
//   （没有 action/session/cwd: 工作目录固定是节点工作区根, 执行无状态, cd/export 不跨命令保留）
//
// 多台 node 靠 host(= 节点名, 必填)路由, 所以模型工具表里永远只有一条。
// ---------------------------------------------------------------------------
class JZRemoteSshTool : public JZAgentTool
{
public:
    // resolver: host(节点名) -> 连接(找不到返回 nullptr);
    // nodeList: 写在工具描述里的节点清单(构造时生成, 运行期不变)
    JZRemoteSshTool(std::function<JZNodeLink *(const std::string &)> resolver,
                    const std::string &nodeList, const void *owner);

    void call(const ToolCall &params) override;

private:
    std::function<JZNodeLink *(const std::string &)> m_resolver;
    std::string m_nodeList;
    const void *m_owner = nullptr;   // 所属任务队列(固定身份, 不是每轮状态)
};

// ---------------------------------------------------------------------------
// JZNodeFileTool —— 本机 <-> 远端节点的文件传输(按 host 路由到对应节点连接)
//
//   node_file(host, method, local?, remote?) -> 一句结果
//
// 走的是和执行面同一条 TCP 上的 JZNetFileTrans 通道(NetPack_file* 那一族),
// 不新增协议包。local/remote 各按自己那一端的区域权限审(与 remote_ssh 同口径):
// 工作区读写执行, 区外只读, 授信目录按配置。方法集与 file_sync 一致, 便于模型复用经验。
// ---------------------------------------------------------------------------
class JZNodeFileTool : public JZAgentTool
{
public:
    JZNodeFileTool(std::function<JZNodeLink *(const std::string &)> resolver,
                   const std::string &nodeList, const JZVirtualTerminalConfig *policy);

    void call(const ToolCall &params) override;

private:
    std::function<JZNodeLink *(const std::string &)> m_resolver;
    std::string m_nodeList;
    const JZVirtualTerminalConfig *m_policy = nullptr;  // 本机区域权限(与 terminal_run 同一份)
    std::set<JZNodeLink *> m_connected;   // 已接过 sigTaskFinished 的节点(每条连接只连一次)
    // (节点, FileTrans taskId) -> done(ok, ListDir 结果, 失败原因); 收尾/超时后移除。
    // ⚠ 每条连接的 FileTrans 各自从 0 计 taskId, 跨节点并发会撞号 —— 必须带上节点作 key。
    std::map<std::pair<JZNodeLink *, int>,
             std::function<void(bool, const std::vector<std::string> &, const std::string &)>> m_waits;
};

#endif // !JZ_NODE_LINK_H_
