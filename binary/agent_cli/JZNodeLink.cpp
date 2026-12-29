#include "JZNodeLink.h"

#include <algorithm>
#include <utility>   // std::move

#include "JZAgentNodePacket.h"
#include "JZCodeTools.h"   // jzTerminalRunNotes: 终端口径与本地 terminal_run 共用一份; codeResolvePath
#include "JZDateTime.h"
#include "JZDebug.h"
#include "JZDir.h"         // node_file: 本地目录是否存在
#include "JZFileInfo.h"    // node_file: 本地文件是否存在
#include "JZNet/JZNetClient.h"
#include "JZTimer.h"

using namespace std;

// ===========================================================================
// JZNodeLink
// ===========================================================================

JZNodeLink::JZNodeLink(const Config &config, const std::string &clientId, JZObject *parent)
    : JZObject(parent)
    , sigStateChanged(this)
    , m_config(config)
    , m_clientId(clientId)
    , m_fileTrans(this)
{
}

JZNodeLink::~JZNodeLink()
{
    if (m_client)
    {
        m_client->disconnectFromHost();
        m_client->deleteLater();
        m_client = nullptr;
    }
}

void JZNodeLink::connectToNode()
{
    if (m_client)
        return;

    m_client = new JZNetClient(this);
    if (!m_config.token.empty())
        m_client->setToken(m_config.token);

    // 文件传输与执行面共用同一条 TCP: 重连会重建 client, 每次重绑;
    // 本端 id 由 hub helloAck 统一设定, 这里绑定传输对象 + 登记"本节点id -> 这条连接"。
    m_fileTrans.setId(m_fileTrans.id(), m_client);
    if (m_config.id > 0)
        m_fileTrans.addRoute(m_config.id, m_client, 0);

    connect(&m_client->sigConnected, this, &JZNodeLink::onConnected);
    connect(&m_client->sigDisconnected, this, &JZNodeLink::onDisconnected);
    connect(&m_client->sigPacketReceive, this, [this](JZNetPackPtr pack) { onPacket(pack); });

    // 常驻连接看门狗: 每 1s 看一次连接状态, 不在线且不在"连接中/已连接"就发起连接。
    // 不能只靠 onDisconnected 里的单次重连定时器: JZNetClient 在连接/握手阶段失败时
    // 不保证发 sigDisconnected(连接被拒/握手前对端关闭/解析失败), 一次重连失败后
    // 就再也没人发起下一次(m_client 还挂着, connectToNode 也会直接 return)。
    if (!m_reconnectTimer)
    {
        m_reconnectTimer = new JZTimer(this);
        connect(&m_reconnectTimer->sigTimeout, this, [this]() { ensureConnected(); });
        m_reconnectTimer->start(1000);
    }

    jzInfo().noquote().nospace() << "连接节点 " << m_config.name << " -> " << m_config.host
                                 << ":" << m_config.port;
    m_connectAtMs = JZDateTime::currentMSecsSinceEpoch();
    m_client->connectToHost(m_config.host, m_config.port);
}

void JZNodeLink::onConnected()
{
    // 连接建立 ≠ 握手完成: 先发 hello, 收到 helloAck 才算"可用"。
    // 为什么必须等 ack: JZNet 的 token 只是派生加密密钥(不比对内容), token 写错的表现
    // 是"包解不开", 不报认证失败 —— 靠这里的超时给出明确原因。
    JZNodePackHello hello;
    hello.clientId = m_clientId;
    hello.cliVersion = "1.0.0";
    hello.nodeId = m_config.id;   // 告诉节点 server 分配给它的全局路由 id
    if (m_client)
        m_client->sendPacket(&hello);

    const string name = m_config.name;
    const int gen = ++m_connGen;
    JZTimer::singleShot(3000, this, [this, name, gen]()
    {
        // 旧连接的超时不能作用在新连接上: 只认"最后一次 onConnected"的那一代
        if (gen != m_connGen || m_helloAcked)
            return;
        m_lastError = "节点 " + name + " 没有回应 hello(3s): 多半是 token 不匹配或端口不对";
        jzWarning().noquote().nospace() << m_lastError;
        if (m_client)
        {
            m_client->disconnectFromHost();
        }
    });
}

void JZNodeLink::onDisconnected()
{
    const bool wasOnline = m_online;
    m_online = false;
    m_helloAcked = false;
    if (m_pingTimer)
        m_pingTimer->stop();

    // 在途文件任务全部判失败(FileTrans 逐个发 sigTaskFinished), 否则 node_file 会一直挂着等回包
    m_fileTrans.closeConn(0);

    // 逐条收口: 断线时所有在飞的命令都拿不到结果, 别让它们的工具调用永久挂着
    for (auto it = m_pending.begin(); it != m_pending.end();)
    {
        ExecResult r;
        r.error = "与节点 " + m_config.name + " 的连接已断开, 命令结果未知";
        finishPending((it++)->first, r, true);
    }

    if (m_query)
    {
        QueryResult q;
        q.error = "与节点 " + m_config.name + " 的连接已断开, 查不到运行状态";
        finishQuery(q, true);
    }

    if (!m_bgRuns.empty())
    {
        // 后台命令可能还在远端跑, 但已经没法查/停了: 结果未知, 不假装它结束
        jzWarning().noquote().nospace() << "节点 " << m_config.name << " 断开时还有 "
                                        << m_bgRuns.size() << " 条后台命令, 结果未知";
        m_bgRuns.clear();
    }

    if (wasOnline)
    {
        // 断线原因三要素: JZNetClient 的底层原因 + 距上次 ping/pong 的时间。
        // 底层原因有值(如 socket error) => 网络层真的报错;
        // 距上次 ping 很久 => 主线程/事件循环阻塞, ping 没发出去;
        // ping 按时发但 pong 没有 => 链路上行/下行不通(中间网络卡)。
        const std::string reason = m_client ? m_client->lastError() : std::string();
        const int64_t now = JZDateTime::currentMSecsSinceEpoch();
        const int64_t pingAge = m_lastPingSendMs ? now - m_lastPingSendMs : -1;
        const int64_t pongAge = m_lastPongRecvMs ? now - m_lastPongRecvMs : -1;
        jzWarning().noquote().nospace() << "节点断开: " << m_config.name
                                        << "  原因=" << (reason.empty() ? "(无)" : reason)
                                        << "  距上次ping=" << pingAge << "ms"
                                        << "  距上次pong=" << pongAge << "ms";
    }
    sigStateChanged.emit();
    scheduleReconnect();
}

void JZNodeLink::onPacket(JZNetPackPtr pack)
{
    if (!pack)
        return;

    const int type = pack->packetType();

    // 文件同步包(FileTrans 那一族)与执行面同一条 TCP: 先分流给 FileTrans。
    // client 侧是单连接, net_id 只在 server 侧有意义, 这里传 0。
    if (JZNetFileTrans::isFilePack(type))
    {
        m_fileTrans.recvPack(0, pack);
        return;
    }

    if (type == NodePack_pong)
    {
        m_lastPongRecvMs = JZDateTime::currentMSecsSinceEpoch();
        return;   // 保活回应: 说明 node 还活着(断开仍由 socket 报, 这里不做额外判定)
    }

    if (type == NodePack_helloAck)
    {
        JZNodePackHelloAck *ack = (JZNodePackHelloAck *)pack.get();
        m_helloAcked = true;
        m_nodeName = ack->nodeName;
        m_rootDir = ack->rootDir;
        m_shell = ack->shell;
        m_online = ack->ok;
        m_lastError = ack->ok ? string() : ack->error;
        m_retryMs = 1000;
        if (m_online)
        {
            jzInfo().noquote().nospace() << "节点就绪: " << m_config.name << " (name=" << m_nodeName
                                         << " root=" << m_rootDir << ")";
            // 重连后重置保活计时: 否则首条 ping 会拿断线前的旧时间算出"间隔异常"误报。
            m_lastPingSendMs = 0;
            m_lastPongRecvMs = 0;
            // 保活只在握手成功之后跑: socket 半开时只有定期的 ping 能让 node 发现本端已死,
            // 从而按 shell 的语义 kill 掉在跑的命令(不做断线续跑)。
            if (!m_pingTimer)
            {
                m_pingTimer = new JZTimer(this);
                connect(&m_pingTimer->sigTimeout, this, [this]() { sendPing(); });
            }
            m_pingTimer->start(5000);
            sendPing();   // 立刻发一发: node 从"握手完成"这一刻起就把这条连接纳入保活判定
        }
        else
            jzWarning().noquote().nospace() << "节点拒绝服务: " << m_config.name << "  " << ack->error;
        sigStateChanged.emit();

        // ack=false 但连接还在: 不主动断开的话, onDisconnected 永远不会来, 退避重连也就
        // 不会发生 —— 节点会一直挂着"离线"直到进程重启或网络真断。断开让它走正常重连。
        if (!ack->ok && m_client)
            m_client->disconnectFromHost();
        return;
    }

    if (type == NodePack_execResult)
    {
        JZNodePackExecResult *in = (JZNodePackExecResult *)pack.get();
        auto pit = m_pending.find(in->runId);
        if (pit == m_pending.end())
        {
            // 后台命令的"结束"通知(启动时已回过 started, 现在只是收尾): 摘掉"在跑"标记,
            // 结果本身以 termQuery 为准, 这里不重复报。
            auto bit = m_bgRuns.find(in->runId);
            if (bit != m_bgRuns.end())
            {
                jzInfo().noquote().nospace() << "后台命令结束: " << in->runId
                                             << (in->ok ? " (ok)" : (" (失败: " + in->error + ")"));
                m_bgRuns.erase(bit);   // session 归还给 acquireSession 轮转
            }
            return;   // 其它情况是迟到的结果(已被超时收口)直接丢
        }

        ExecResult r;
        r.ok = in->ok;
        r.started = in->started;
        r.exitCode = in->exitCode;
        r.timedOut = in->timedOut;
        r.durationMs = in->durationMs;
        r.cwd = in->cwd;
        r.output = in->output;
        r.error = in->error;

        if (in->started)
        {
            // VS2015 不支持带默认成员初始化的聚合初始化(BgRun{...}): 显式赋值
            BgRun br;
            br.owner = pit->second->owner;
            br.session = pit->second->session;
            m_bgRuns[in->runId] = br;   // 之后靠 query/cancel 收口
        }

        finishPending(in->runId, r, true);
        return;
    }

    if (type == NodePack_termQueryResult)
    {
        JZNodePackTermQueryResult *in = (JZNodePackTermQueryResult *)pack.get();
        if (!m_query)
            return;
        // 省略 run_id 时请求里是空串, 节点会回它实际用的那个 id ⇒ 空就按"本次查询"匹配
        if (!m_query->runId.empty() && m_query->runId != in->runId)
            return;

        QueryResult q;
        q.runId = in->runId;
        q.found = in->found;
        q.running = in->running;
        q.ok = in->ok;
        q.background = in->background;
        q.timedOut = in->timedOut;
        q.exitCode = in->exitCode;
        q.durationMs = in->durationMs;
        q.totalLines = in->totalLines;
        q.firstLine = in->firstLine;
        q.readPos = in->readPos;
        q.text = in->text;
        q.error = in->error;

        // 已经结束(或节点上找不到记录)就不再算"在跑", 否则 busy() 永远为真
        if (!in->found || !in->running)
            m_bgRuns.erase(in->runId);

        finishQuery(q, true);
        return;
    }
}

void JZNodeLink::sendPing()
{
    if (!m_client || !m_online)
        return;
    const int64_t now = JZDateTime::currentMSecsSinceEpoch();
    // 正常 5s 一次。间隔明显偏大说明定时器所在的主线程被阻塞过 —— 这正是
    // "节点 20s 收不到包主动断链"而服务端又看不出原因的场景, 单独打一条警告。
    if (m_lastPingSendMs && now - m_lastPingSendMs > 7500)
        jzWarning().noquote().nospace() << "节点 " << m_config.name << " ping 间隔异常: "
                                        << (now - m_lastPingSendMs) << "ms (主线程可能阻塞)";
    m_lastPingSendMs = now;
    JZNodePackPing ping;
    ping.clientId = m_clientId;
    m_client->sendPacket(&ping);
}

void JZNodeLink::scheduleReconnect()
{
    if (!m_config.name.empty() && m_config.host.empty())
        return;   // 没配地址, 不重连

    // 不在这里起一次性定时器: 只登记退避到点时间, 真正的重连统一由看门狗 ensureConnected() 兑现
    const int delayMs = m_retryMs;
    m_retryMs = min(m_retryMs * 2, 30000);
    m_nextRetryMs = JZDateTime::currentMSecsSinceEpoch() + delayMs;

    jzInfo().noquote().nospace() << "节点 " << m_config.name << " " << delayMs << "ms 后重连";
}

void JZNodeLink::ensureConnected()
{
    if (m_online)
        return;   // 在线(握手已完成), 不用管
    if (!m_config.name.empty() && m_config.host.empty())
        return;   // 没配地址, 不重连

    const int64_t now = JZDateTime::currentMSecsSinceEpoch();

    if (m_client)
    {
        SocketState state = m_client->state();
        if (state == ConnectedState)
            return;   // 已建连, 等 helloAck(hello 3s 超时会断开并走 onDisconnected)
        if (state == ConnectingState && now - m_connectAtMs < 5000)
            return;   // 这次连接/握手还没结束, 不重复发起; 卡超过 5s 按失败处理

        // 上一次尝试已失败(连接/握手阶段失败 JZNetClient 不保证发 sigDisconnected)
        // 或停在连接中超时: 换一条新连接
        m_client->disconnectFromHost();
        m_client->deleteLater();
        m_client = nullptr;
    }

    if (now < m_nextRetryMs)
        return;   // 退避中

    // 看门狗发起尝试: 先排下一档退避(成功后 helloAck 会把 m_retryMs 复位成 1s)
    const int delayMs = m_retryMs;
    m_retryMs = min(m_retryMs * 2, 30000);
    m_nextRetryMs = now + delayMs;
    connectToNode();
}

std::string JZNodeLink::acquireSession()
{
    // 每条在飞命令(前台/后台)独占一台终端; 全占满就报满, 不排队(排队会变成任务黑洞)
    std::set<std::string> busy;
    for (const auto &kv : m_pending)
        busy.insert(kv.second->session);
    for (const auto &kv : m_bgRuns)
        busy.insert(kv.second.session);
    for (int i = 0; i < kMaxConcurrentRuns; ++i)
    {
        const std::string sid = "q" + std::to_string(i);
        if (!busy.count(sid))
            return sid;
    }
    return std::string();
}


bool JZNodeLink::exec(const std::string &command, const std::string &cwd, int timeoutMs, bool background,
                      const void *owner, const ExecCallback &cb, std::string &error,
                      const std::string &session)
{
    if (command.empty())
    {
        error = "command 为空";
        return false;
    }
    if (!m_online || !m_client)
    {
        error = "节点 " + m_config.name + " 离线" + (m_lastError.empty() ? string("(还没连上)") : "(" + m_lastError + ")");
        return false;
    }
    // 多条命令可以并发: 每条占节点一台终端。8 台全占满才拒绝(与节点 maxSessions 对齐)。
    std::string execSession = session;
    if (execSession.empty())
    {
        execSession = acquireSession();
        if (execSession.empty())
        {
            error = "节点 " + m_config.name + " 的 " + std::to_string(kMaxConcurrentRuns) +
                    " 台终端都被占用(并发已满), 等某条命令结束再来";
            return false;
        }
    }
    if (timeoutMs <= 0)
        timeoutMs = 120000;
    // 与本地 terminal 的前台上限保持一致(15 分钟), 别让远端跑成"永远不返回"
    if (timeoutMs > 15 * 60 * 1000)
        timeoutMs = 15 * 60 * 1000;

    auto pending = std::unique_ptr<Pending>(new Pending());
    // runId 带节点前缀: 模型可能同时持有本地 run_id 与远端 run_id, 前缀让它能路由回来
    pending->runId = m_config.name + ":r" + std::to_string(++m_runIdGen);
    pending->cb = cb;
    pending->timeoutMs = timeoutMs;
    pending->owner = owner;
    pending->session = execSession;   // 独占这一台终端, 跑完(或后台结束)才归还

    const string runId = pending->runId;
    // 后台命令本身没有超时(与 terminal_run background 一致), 但"节点确认已启动"要有超时
    const int waitMs = background ? 15000 : timeoutMs;

    JZTimer *timer = new JZTimer(this);
    timer->setSingleShot(true);
    connect(&timer->sigTimeout, this, [this, runId, execSession, background]()
    {
        auto it = m_pending.find(runId);
        if (it == m_pending.end())
            return;
        if (background)
        {
            // 还没收到 "已启动": 命令可能跑了, 也可能没跑 —— 不重放, 让调用方按"结果未知"处理
            ExecResult r;
            r.error = "节点没有确认后台命令已启动(15s), 结果未知";
            finishPending(runId, r, true);
            return;
        }
        // 超时: 先请节点停掉, 再本地收口(不等它的回包 —— 它可能已经卡死)
        if (m_client)
        {
            JZNodePackExecCancel cancel;
            cancel.runId = runId;
            cancel.session = execSession;
            m_client->sendPacket(&cancel);
        }
        ExecResult r;
        r.timedOut = true;
        r.error = "执行超时(" + std::to_string(it->second->timeoutMs) + "ms), 已请求节点停止";
        finishPending(runId, r, true);
    });
    pending->timer = timer;
    timer->start(waitMs);

    m_pending[runId] = std::move(pending);

    JZNodePackExec exec;
    exec.runId = runId;
    exec.command = command;
    exec.cwd = cwd;
    exec.timeoutMs = timeoutMs;
    exec.background = background;
    exec.session = execSession;
    m_client->sendPacket(&exec);
    return true;
}

bool JZNodeLink::query(const std::string &runId, int tail, const std::string &grep, bool incremental,
                       const QueryCallback &cb, std::string &error)
{
    if (!m_online || !m_client)
    {
        error = "节点 " + m_config.name + " 离线" + (m_lastError.empty() ? string("(还没连上)") : "(" + m_lastError + ")");
        return false;
    }
    if (m_query)
    {
        error = "上一次查询还没回";
        return false;
    }
    // runId 可以为空 = 该节点最近一次运行(由节点侧解析)

    m_query.reset(new QueryPending());
    m_query->runId = runId;
    m_query->cb = cb;

    const string key = runId;
    JZTimer *timer = new JZTimer(this);
    timer->setSingleShot(true);
    connect(&timer->sigTimeout, this, [this, key]()
    {
        if (!m_query || m_query->runId != key)
            return;
        QueryResult q;
        q.error = "查询超时(节点 10s 没回)";
        finishQuery(q, true);
    });
    timer->start(10000);
    m_query->timer = timer;

    JZNodePackTermQuery q;
    q.runId = runId;
    q.tail = tail;
    q.grep = grep;
    q.incremental = incremental;
    m_client->sendPacket(&q);
    return true;
}

bool JZNodeLink::cancelRun(const std::string &runId, std::string &error)
{
    if (!m_online || !m_client)
    {
        error = "节点 " + m_config.name + " 离线";
        return false;
    }
    if (runId.empty())
    {
        error = "run_id 为空";
        return false;
    }

    JZNodePackExecCancel cancel;
    cancel.runId = runId;
    auto pit = m_pending.find(runId);
    if (pit != m_pending.end())
        cancel.session = pit->second->session;
    else
    {
        auto bi = m_bgRuns.find(runId);
        if (bi != m_bgRuns.end())
            cancel.session = bi->second.session;
    }
    m_client->sendPacket(&cancel);

    if (pit != m_pending.end())
    {
        ExecResult r;
        r.error = "已请求节点停止";
        finishPending(runId, r, true);
    }
    m_bgRuns.erase(runId);
    return true;
}

void JZNodeLink::cancelRunning(const void *owner)
{
    // 该队列(或全部)在飞的前台命令逐条停掉
    for (auto it = m_pending.begin(); it != m_pending.end();)
    {
        const std::string runId = it->first;
        if (owner && it->second->owner != owner)
        {
            ++it;
            continue;
        }
        if (m_client)
        {
            JZNodePackExecCancel cancel;
            cancel.runId = runId;
            cancel.session = it->second->session;
            m_client->sendPacket(&cancel);
        }
        ExecResult r;
        r.error = "任务被重置, 已请求节点停止";
        finishPending(runId, r, true);
        it = m_pending.begin();   // finishPending 会 erase, 从头再来避免迭代器失效
    }

    // 后台命令也要停: 否则任务结束了, 远端还在跑
    for (auto it = m_bgRuns.begin(); it != m_bgRuns.end();)
    {
        if (owner && it->second.owner != owner)
        {
            ++it;
            continue;
        }
        if (m_client)
        {
            JZNodePackExecCancel cancel;
            cancel.runId = it->first;
            cancel.session = it->second.session;
            m_client->sendPacket(&cancel);
        }
        it = m_bgRuns.erase(it);
    }
}

void JZNodeLink::finishPending(const std::string &runId, const ExecResult &result, bool notify)
{
    auto it = m_pending.find(runId);
    if (it == m_pending.end())
        return;
    Pending *pending = it->second.get();

    if (pending->timer)
    {
        pending->timer->stop();
        pending->timer->deleteLater();
        pending->timer = nullptr;
    }

    // runId 统一在收口时补齐: 模型要拿它去 query/cancel, 不能只靠调用方自己记
    ExecResult r = result;
    if (r.runId.empty())
        r.runId = runId;

    ExecCallback cb = pending->cb;
    m_pending.erase(it);   // session 归还给 acquireSession 轮转

    if (notify && cb)
        cb(r);
}

void JZNodeLink::finishQuery(const QueryResult &result, bool notify)
{
    if (!m_query)
        return;

    if (m_query->timer)
    {
        m_query->timer->stop();
        m_query->timer->deleteLater();
        m_query->timer = nullptr;
    }

    QueryCallback cb = m_query->cb;
    m_query.reset();

    if (notify && cb)
        cb(result);
}

// ===========================================================================
// JZRemoteSshTool
// ===========================================================================

static ParamSchema makeSshParam(const string &name, ParamType type, const string &desc)
{
    ParamSchema p;
    p.name = name;
    p.description = desc;
    p.type = type;
    return p;
}

JZRemoteSshTool::JZRemoteSshTool(std::function<JZNodeLink *(const std::string &)> resolver,
                                 const std::string &nodeList, const void *owner)
    : m_resolver(resolver)
    , m_nodeList(nodeList)
    , m_owner(owner)
{
    ToolDefine def;
    def.name = "remote_ssh";
    // ⚠ 语法/无状态/并发/后台/超时说明统一引用 jzTerminalRunNotes()，别在这里另写一套。
    def.description =
        "在远端节点上执行命令(与本地 terminal_run 同一套 shell 语义，只是走网络)。\n"
        + jzTerminalRunNotes() +
        "可用节点: host 填下面 host= 后的节点名，不是括号里的连接地址。\n" + m_nodeList;

    def.parameters.push_back(makeSshParam("host", ParamType::String, "节点名(必填, 如 nas; 不是 IP:端口)"));
    def.parameters.push_back(makeSshParam("command", ParamType::String, "要执行的完整 shell 命令"));
    def.parameters.push_back(makeSshParam("timeout_ms", ParamType::Number, "超时毫秒数, 默认 120000, 上限 900000"));
    setToolDefine(def);
}

static string formatRun(const string &node, const JZNodeLink::ExecResult &r)
{
    string text = "[node " + node + "] ";
    if (r.ok)
        text += "exit=0";
    else if (r.timedOut)
        text += "超时";
    else
        text += "失败" + (r.exitCode >= 0 ? ("(exit=" + to_string(r.exitCode) + ")") : string());
    if (r.durationMs > 0)
        text += " " + to_string(r.durationMs) + "ms";
    if (!r.cwd.empty())
        text += "  cwd=" + r.cwd;
    if (!r.error.empty())
        text += "  " + r.error;
    text += "\n";
    text += r.output.empty() ? string("(无输出)") : r.output;
    return text;
}

void JZRemoteSshTool::call(const ToolCall &call)
{
    const string host = call.params.get("host", "").asString();
    const string command = call.params.get("command", "").asString();
    int timeoutMs = call.params.get("timeout_ms", 120000).asInt();

    // ⚠ 回调是异步的(要等远端回包), 所以 call.id 必须按值拷走,
    //   不能捕获 &call —— 那时 ToolCall 早就析构了。
    const string callId = call.id;
    auto fail = [this, callId](const string &why)
    {
        ToolCallResult res;
        res.id = callId;
        res.isOk = false;
        res.result = why;
        sigResult.emit(res);
    };
    auto done = [this, callId](const string &text, bool ok)
    {
        ToolCallResult res;
        res.id = callId;
        res.isOk = ok;
        res.result = text;
        sigResult.emit(res);
    };

    if (host.empty())
    {
        fail("host 必填(就是节点名)。\n" + m_nodeList);
        return;
    }
    JZNodeLink *link = m_resolver(host);
    if (!link)
    {
        fail("没有这个节点: \"" + host + "\"。\n" + m_nodeList);
        return;
    }

    // 只有"跑一条命令": 没有 action / session / cwd —— 终端由 cli 按任务自动分配
    if (command.empty())
    {
        fail("需要 command(要执行的完整 shell 命令)");
        return;
    }

    // 不再有 background 参数: 后台靠命令里的 `&`(与本地终端同一套语义)
    const bool background = false;
    const string nodeName = link->config().name;
    string error;
    // cwd 不给模型: 空 = 节点工作区根(节点侧每条命令都回到根, 见 runLinkExec)
    bool started = link->exec(command, "", timeoutMs, background, m_owner,
        [this, done, nodeName](const JZNodeLink::ExecResult &r)
        {
            done(formatRun(nodeName, r), r.ok);
        },
        error);
    if (!started)
        fail(error);
}

// ===========================================================================
// JZNodeFileTool
// ===========================================================================

// 单个传输任务的兜底超时。FileTrans 自己只有"连接断开"这一种失败信号 ——
// 节点卡住/网络黑洞时任务会一直停在 Running, 这一轮工具就永远不回包了。
static const int kNodeFileTimeoutMs = 10 * 60 * 1000;

JZNodeFileTool::JZNodeFileTool(std::function<JZNodeLink *(const std::string &)> resolver,
                               const std::string &nodeList, const JZVirtualTerminalConfig *policy)
    : m_resolver(std::move(resolver))
    , m_nodeList(nodeList)
    , m_policy(policy)
{
    ToolDefine def;
    def.name = "node_file";
    def.description =
        "本机与远端节点之间的文件传输(host = 节点名)。\n"
        "method: push_file/pull_file 单文件, push_dir/pull_dir 整目录, "
        "push_dir_sync/pull_dir_sync 目录同步(自动删除对端多余的文件), "
        "check_md5 校验两端是否一致, mkdir/rmdir/rmfile 建/删远端目录或文件, "
        "list_dir 列出远端目录内容。\n"
        "local/remote 各按自己那一端的区域权限审(与 terminal_run / remote_ssh 同口径): "
        "工作区可读写, 区外只读(系统临时目录可写), 越界写会被拒。\n"
        "二进制/大文件/整目录只能用它搬, 不要靠命令里拼文本输出。\n"
        "可用节点: host 填下面 host= 后的节点名, 不是括号里的连接地址。\n" + m_nodeList;
    auto param = [](const std::string &name, const std::string &desc) {
        ParamSchema p;
        p.name = name;
        p.description = desc;
        p.type = ParamType::String;
        return p;
    };
    def.parameters.push_back(param("host", "节点名(必填, 如 nas; 不是 IP:端口)"));
    def.parameters.push_back(param("method",
        "push_file/pull_file/push_dir/pull_dir/push_dir_sync/pull_dir_sync/check_md5/mkdir/rmdir/rmfile/list_dir"));
    def.parameters.push_back(param("local", "本机路径(相对路径以任务工作区为基准; 区外只读)"));
    def.parameters.push_back(param("remote", "节点路径(相对路径以节点工作区为基准; 区外只读)"));
    def.required_parameters.push_back("host");
    def.required_parameters.push_back("method");
    setToolDefine(def);
}

// 本机侧的 local 路径与 terminal_run 共用一份区域配置: 相对路径按工作区解析,
// 区外只读(系统临时目录可写), 工作区可读写。与原来的 codeResolvePath 严格工作区沙箱不同。
static int nodeFileLocalAccess(const string &method)
{
    if (method == "pull_file" || method == "pull_dir" || method == "pull_dir_sync")
        return FileAccess::Write;
    return FileAccess::Read;   // push_* 读本机, check_md5 也只读
}

static bool resolveNodeFileLocal(const JZVirtualTerminalConfig *cfg, const string &input,
                                 int access, string &abs, string &error)
{
    if (!cfg)
    {
        error = "本机终端策略未就绪";
        return false;
    }
    Zone zone = Zone::Outside;
    if (!zoneResolvePath(cfg->zone, cfg->zone.workspace, input, abs, zone, error, true))
        return false;
    if (!zoneCheckAccess(*cfg, abs, access, error))
        return false;
    return true;
}

void JZNodeFileTool::call(const ToolCall &params)
{
    // 回调是异步的(要等对端回包), call.id 必须按值拷走
    const string callId = params.id;
    auto finish = [this, callId](bool ok, const string &text)
    {
        ToolCallResult res;
        res.id = callId;
        res.isOk = ok;
        res.result = text;
        sigResult.emit(res);
    };

    const string host = params.params.get("host", "").asString();
    if (host.empty())
    {
        finish(false, "host 必填(就是节点名)。\n" + m_nodeList);
        return;
    }
    JZNodeLink *link = m_resolver ? m_resolver(host) : nullptr;
    if (!link)
    {
        finish(false, "没有这个节点: \"" + host + "\"。\n" + m_nodeList);
        return;
    }
    if (!link->online())
    {
        const string why = link->lastError().empty() ? string("还没连上") : link->lastError();
        finish(false, "节点 " + host + " 离线(" + why + "), 无法传文件");
        return;
    }

    const string method = params.params.get("method", "").asString();
    const string local = params.params.get("local", "").asString();
    const string remote = params.params.get("remote", "").asString();

    // local 在 push/pull/check_md5 都要(pull 是落盘目标): 按本机区域权限解析。
    // 远端那一侧由节点按自己的区域权限审, 这里原样透传。
    string localAbs;
    const bool needLocal = (method == "push_file" || method == "push_dir" ||
                            method == "push_dir_sync" || method == "pull_file" ||
                            method == "pull_dir" || method == "pull_dir_sync" ||
                            method == "check_md5");
    if (needLocal)
    {
        if (local.empty())
        {
            finish(false, "缺少 local 参数: " + method + " 必须提供本机路径");
            return;
        }
        string error;
        if (!resolveNodeFileLocal(m_policy, local, nodeFileLocalAccess(method), localAbs, error))
        {
            finish(false, "local 解析失败: " + error);
            return;
        }
        if (method == "push_file" && !JZFileInfo(localAbs).exists())
        {
            finish(false, "本地文件不存在: " + local);
            return;
        }
        if ((method == "push_dir" || method == "push_dir_sync" ||
             method == "pull_dir" || method == "pull_dir_sync") && !JZDir(localAbs).exists())
        {
            finish(false, "本地目录不存在: " + local);
            return;
        }
    }

    JZNetFileTrans *ft = link->fileTrans();
    // 目标端点 = 这台 node 在 endpoints 表的全局 id; 走路由表转发
    const int64_t dstId = link->config().id;
    JZNetFileTaskPtr task;
    if (method == "push_file")           task = ft->pushFile(dstId, localAbs, remote);
    else if (method == "pull_file")      task = ft->pullFile(dstId, remote, localAbs);
    else if (method == "push_dir")       task = ft->pushDir(dstId, localAbs, remote);
    else if (method == "pull_dir")       task = ft->pullDir(dstId, remote, localAbs);
    else if (method == "push_dir_sync")  task = ft->pushDirSync(dstId, localAbs, remote);
    else if (method == "pull_dir_sync")  task = ft->pullDirSync(dstId, remote, localAbs);
    else if (method == "check_md5")      task = ft->checkMd5(dstId, localAbs, remote);
    else if (method == "mkdir")          task = ft->mkdir(dstId, remote);
    else if (method == "rmdir")          task = ft->rmdir(dstId, remote);
    else if (method == "rmfile")         task = ft->rmfile(dstId, remote);
    else if (method == "list_dir")       task = ft->listDir(dstId, remote);
    else
    {
        finish(false, "未知 method: " + method);
        return;
    }
    if (!task)
    {
        finish(false, "文件传输启动失败(method=" + method + ", remote=" + remote + ")");
        return;
    }

    // 完成信号: 每条节点连接只连一次(this 销毁时连接自动断开)。
    // 同一节点上可能有多个任务在传, 靠 taskId 找回各自的回调。
    if (m_connected.insert(link).second)
    {
        connect(&ft->sigTaskFinished, this,
                [this, link](const JZNetFileTaskResult &r)
                {
                    // 每条连接的 taskId 都从 0 起, 必须带节点身份才能区分并发的跨节点传输
                    auto it = m_waits.find(std::make_pair(link, r.taskId));
                    if (it == m_waits.end())
                        return;
                    std::function<void(bool, const std::vector<std::string> &, const std::string &)> done = it->second;
                    m_waits.erase(it);
                    if (done)
                        done(r.ok, r.fileList, r.error);
                });
    }

    const int taskId = task->taskId;
    m_waits[std::make_pair(link, taskId)] = [finish, host, method, local, remote, needLocal](
                          bool ok, const std::vector<std::string> &list, const std::string &error)
    {
        // check_md5 的 ok=false 是"两端不一致"(不是传输失败), 得分开说, 否则模型会去查网络
        if (method == "check_md5")
        {
            if (ok)
                finish(true, "[node " + host + "] MD5 一致(remote=" + remote + ")");
            else
                finish(false, "[node " + host + "] MD5 不一致(remote=" + remote +
                                  "): 两端文件不同, 需要重新 push_file / push_dir");
            return;
        }
        if (!ok)
        {
            const string prefix = "文件传输失败(node " + host + ", method=" + method +
                                  ", remote=" + remote + ")：";
            if (error == "连接中断")
                finish(false, prefix + "连接中断, 任务未完成(重连后可重试)");
            else if (!error.empty())
                finish(false, prefix + "节点侧拒绝: " + error);
            else
                finish(false, prefix + "节点侧拒绝(越界/不存在)");
            return;
        }
        if (method == "list_dir")
        {
            string text = "[node " + host + "] 目录内容(" + remote + "):\n";
            if (list.empty()) text += "（空）";
            else for (const string &p : list) text += "  " + p + "\n";
            finish(true, text);
            return;
        }
        if (method == "mkdir")
            finish(true, "[node " + host + "] 已创建远端目录: " + remote);
        else if (method == "rmdir" || method == "rmfile")
            finish(true, "[node " + host + "] 已删除远端目标: " + remote);
        else
            finish(true, "[node " + host + "] 已同步: " + method + " remote=" + remote +
                             (needLocal ? (" local=" + local) : string()));
    };

    // 兜底超时: 把这一格工具收口, 免得整轮静默挂在文件传输上
    JZTimer::singleShot(kNodeFileTimeoutMs, this, [this, finish, link, taskId, host]()
    {
        auto it = m_waits.find(std::make_pair(link, taskId));
        if (it == m_waits.end())
            return;   // 已经正常结束
        m_waits.erase(it);
        finish(false, "[node " + host + "] 文件传输超时(10 分钟无结果), 远端/本机可能只传了一部分, "
                      "请用 list_dir / check_md5 确认实际状态");
    });
}
