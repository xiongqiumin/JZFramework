#include "JZNodeLink.h"

#include <algorithm>
#include <set>
#include <utility>   // std::move

#include "JZAgentNodePacket.h"
#include "JZCodeTools.h"   // jzTerminalRunNotes: 终端口径与本地 terminal_run 共用一份
#include "JZDateTime.h"
#include "JZDebug.h"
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

    // 在途文件任务全部判失败(FileTrans 逐个发 sigTaskFinished), 否则对端会一直挂着等回包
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
    // ⚠ 节点清单**不写进描述**: 它是本机配置(换机器就变), 统一由 env 工具给一份
    //   (envNote 的"可用节点"段) —— 两处各写一遍必然漂移。这里只在描述里说"清单见 env"。
    def.description =
        "在远端节点上执行命令(与本地 terminal_run 同一套 shell 语义，只是走网络)。\n"
        + jzTerminalRunNotes() +
        "host 填节点名(见 env 的\"可用节点\"), 不是 IP:端口。\n";

    def.parameters.push_back(makeSshParam("host", ParamType::String, "节点名(必填, 见 env 的可用节点; 不是 IP:端口)"));
    def.parameters.push_back(makeSshParam("command", ParamType::String, "要执行的完整 shell 命令"));
    def.parameters.push_back(makeSshParam("timeout_ms", ParamType::Number, "超时毫秒数, 默认 120000, 上限 900000"));
    setToolDefine(def);
}

static string formatRun(const string &node, const JZNodeLink::ExecResult &r)
{
    string text = "[node " + node + "] ";
    if (r.timedOut)
        text += "超时";
    else if (!r.ok)
        text += "失败" + (r.exitCode >= 0 ? ("(exit=" + to_string(r.exitCode) + ")") : string());
    else if (r.exitCode == 0)
        text += "exit=0";
    else if (r.exitCode > 0)
    {
        // 与本地 terminal_run 同一口径(2026-12-29 起): 命令跑完了、只是退出码非 0
        // (无匹配 / 测试失败 / 语法错) **不算工具失败** —— 首行照旧 exit=0, 后面附一行
        // 中性的 `[退出码 N]`。模型看得到退出码, 但不会把一条正常执行的命令读成
        // "工具调用失败了"(grep 0 匹配退出 1 就是典型)。
        text += "exit=0\n[退出码 " + to_string(r.exitCode) + "]";
    }
    else
        text += "exit=?";     // 没有退出码(节点没回 / 结果未知), 看 error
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

