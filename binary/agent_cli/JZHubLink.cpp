#include "JZHubLink.h"

#include <algorithm>

#include "JZAgentHubPacket.h"
#include "JZDebug.h"
#include "JZDateTime.h"
#include "JZNet/JZNetClient.h"
#include "JZNet/JZNetPacket.h"
#include "JZTimer.h"

using namespace std;

// 事件单包上限: 网页 <=128KiB 滚到可见自动回拉, 更大保留点击确认 —— 这里必须
// 高于 128KiB, 否则超过阈值的内容在上行时就只剩预览, 点确认也取不到完整内容。
// 1MiB 仍远低于 JZNetPackManager 默认单包上限(10MB); 超了不硬切正文,
// 换成一个说明性的结构(带原始 bytes + 4KiB preview)。
static const size_t kMaxEventBytes = 1024 * 1024;
static const size_t kPreviewBytes = 4 * 1024;

// context_history 是**存档数据**(server 要按它重建会话历史), 不能像网页事件那样截成
// 一段预览 —— 截了就等于把这条消息从历史里抹掉。它按单包上限(JZNetPackManager 10MB)
// 留足余量; 单条消息的图超过这个量级才退到"丢图保消息"。
static const size_t kMaxCtxEventBytes = 8 * 1024 * 1024;

// 结构序列化后的字节数(与发包同一套规则, 只量长度)
static size_t hubEventBytes(const jz_hub::TaskEventData &d)
{
    JZByteArray buf;
    JZDataStream s(&buf, JZ::WriteOnly);
    s << d;
    return s.isError() ? (size_t)-1 : (size_t)buf.size();
}

// 按 UTF-8 边界往回退, 避免切出半个多字节字符
static string headBytes(const string &s, size_t n)
{
    if (s.size() <= n)
        return s;
    while (n > 0 && (s[n] & 0xC0) == 0x80)
        n--;
    return s.substr(0, n);
}

// 事件正文里最可能是"大段文本"的那几份, 供超限时做预览(不解析、不拼 JSON)。
static string eventPreviewSource(const jz_hub::TaskEventData &d)
{
    string out = d.text;
    if (d.result.size() > out.size()) out = d.result;
    if (d.args.size() > out.size()) out = d.args;
    if (d.raw.size() > out.size()) out = d.raw;
    if (d.error.isSome() && d.error.value().text.size() > out.size())
        out = d.error.value().text;
    if (d.verify.isSome() && d.verify.value().output.size() > out.size())
        out = d.verify.value().output;
    return out;
}

JZHubLink::JZHubLink(const Config &config, JZObject *parent)
    : JZObject(parent)
    , m_config(config)
    , m_agentId(config.agentId.empty() ? config.name : config.agentId)
    , m_fileTrans(this)
{
}

JZHubLink::~JZHubLink()
{
    if (m_client)
    {
        m_client->disconnectFromHost();
        m_client->deleteLater();
        m_client = nullptr;
    }
}

void JZHubLink::connectToServer()
{
    if (m_client)
        return;

    m_client = new JZNetClient(this);
    // 传输层只有一份口令(与 server 的 hub.token 一致), 空 = 明文; 它不认身份。
    m_client->setToken(m_config.hubToken);
    if (m_config.token.empty())
    {
        // 没带自己的 token: 仍然照常连(server 的 hello 校验会拒), 让重连循环留着
        m_lastError = "没有配置接入 token: 先在服务端管理台「CLI」页注册这台 cli("
                      + m_agentId + "), 把发下来的 token 填进配置的 server.token";
        jzWarning().noquote().nospace() << m_lastError;
    }

    // 文件同步与任务控制面共用同一条 TCP: 绑定 client, id 等 helloAck 下发后再设。
    m_fileTrans.setId(0, m_client);

    connect(&m_client->sigConnected, this, &JZHubLink::onConnected);
    connect(&m_client->sigDisconnected, this, &JZHubLink::onDisconnected);
    connect(&m_client->sigPacketReceive, this, [this](JZNetPackPtr pack) { onPacket(pack); });

    jzInfo().noquote().nospace() << "连接 server(控制面) " << m_config.host << ":" << m_config.port
                                 << "  agentId=" << m_agentId;
    m_connectAtMs = JZDateTime::currentMSecsSinceEpoch();
    m_client->connectToHost(m_config.host, m_config.port);

    // 连接看护: 常驻 timer 每 2s 看一眼 —— 没连上就重连。
    // JZNetClient 只在"已连上之后断开"才 emit sigDisconnected, 连不上(ConnectingState 阶段失败,
    // 比如 server 正在重启、端口还没听)是**静默**的; 只靠断线回调的话 cli 会永久停在
    // "没连接也不重连"(实测: server 发布重启后 cli 再也不回来, 只能手工 restart)。
    if (!m_watchdog)
    {
        m_watchdog = new JZTimer(this);
        connect(&m_watchdog->sigTimeout, this, [this]() { ensureConnected(); });
        m_watchdog->start(2000);
    }
}

void JZHubLink::ensureConnected()
{
    if (m_config.host.empty() || m_online)
        return;                       // 独立模式 / 连着呢
    const int64_t now = JZDateTime::currentMSecsSinceEpoch();
    if (now < m_nextRetryMs)
        return;                       // 退避中
    if (m_client && now - m_connectAtMs < 5000)
        return;                       // 这一轮刚发起, 给它 5s(公网连接 + hello)

    // 上一轮还挂着(连不上 / 连上了但没上线): 换一条新连接, 别在原地死等
    if (m_client)
    {
        // 收到 ack 但 ok=false 的, m_lastError 里已经是 server 给的具体原因(未注册/token 不对),
        // 别用泛泛的"没回应 hello"把它盖掉。
        m_lastError = (m_helloAcked && !m_lastError.empty())
            ? m_lastError
            : (m_client->isConnected()
                ? "server 没有回应 hello(端口不对, 或两端 hubToken 不一致导致包解不开)"
                : "连不上 server: 检查 server.host/port 与网络");
        jzWarning().noquote().nospace() << m_lastError;
        m_client->disconnectFromHost();
        m_client->deleteLater();
        m_client = nullptr;
        // 每失败一次退避一档(1s→2s→…→30s), 免得 server 长期不在时刷日志; ack 成功时复位
        m_nextRetryMs = now + m_retryMs;
        m_retryMs = min(m_retryMs * 2, 30000);
    }
    connectToServer();
}

void JZHubLink::onConnected()
{
    // 只发 hello。能不能上线由 server 的 hello 校验决定: 不通过会回 ack(ok=false + 原因),
    // 由常驻看护发现并重连; 连"ack 都没回来"(hubToken 不一致/端口不对)也是同一条路径。
    sendHello();
}

void JZHubLink::onDisconnected()
{
    const bool wasOnline = m_online;
    m_online = false;
    m_helloAcked = false;
    m_acceptTasks = true;
    if (m_heartbeat)
        m_heartbeat->stop();

    if (wasOnline)
        jzWarning().noquote().nospace() << "与 server 的连接断开(任务仍在本地继续跑, 结束后再补发)";

    // 在途的群信息查询不会再有回包: 立刻失败, 否则工具(以及等它的模型)会一直挂着。
    {
        std::map<std::string, GroupInfoHandler> waits;
        waits.swap(m_groupInfoWaits);
        for (auto &kv : waits)
        {
            if (kv.second)
                kv.second(false, jz_hub::GroupInfo(), "与 server 的连接已断开, 群信息查询失败");
        }
    }

    // 派活回包同理: 断线时不能确定是否已受理, 直接报失败让 bot 自己决定重试。
    {
        std::map<std::string, BotCallHandler> waits;
        waits.swap(m_botCallWaits);
        for (auto &kv : waits)
        {
            if (kv.second)
                kv.second(false, string(), string(), "与 server 的连接已断开, 派活请求失败");
        }
    }

    // 知识库查询同理: 在途的 search/fetch 不会再有回包, 立刻失败让工具回包给模型。
    {
        std::map<std::string, KnowledgeHandler> waits;
        waits.swap(m_knowledgeWaits);
        for (auto &kv : waits)
        {
            if (kv.second)
                kv.second(false, jz_hub::KnowledgeResult(), "与 server 的连接已断开, 知识库查询失败");
        }
    }

    // 验证子任务申请同理: 断线时不会收到 ack, 立刻失败让验证循环按错误处理。
    {
        std::map<std::string, VerifyTaskHandler> waits;
        waits.swap(m_verifyTaskWaits);
        for (auto &kv : waits)
        {
            if (kv.second)
                kv.second(false, string(), string(), "与 server 的连接已断开, 验证子任务申请失败");
        }
    }

    // 任务进度/中止同理: 断线时不会收到 ack, 立刻失败让工具回包给模型。
    {
        std::map<std::string, TaskStatusHandler> waits;
        waits.swap(m_taskStatusWaits);
        for (auto &kv : waits)
        {
            if (kv.second)
                kv.second(false, JZHubPackTaskStatusAck(), "与 server 的连接已断开, 任务状态查询失败");
        }
    }
    {
        std::map<std::string, TaskCancelHandler> waits;
        waits.swap(m_taskCancelWaits);
        for (auto &kv : waits)
        {
            if (kv.second)
                kv.second(false, string(), "与 server 的连接已断开, 中止请求失败");
        }
    }

    // 聊天记录查询同理: 断线时不会有回包, 立刻失败让工具回包给模型。
    {
        std::map<std::string, ChatHistoryHandler> waits;
        waits.swap(m_chatHistoryWaits);
        for (auto &kv : waits)
        {
            if (kv.second)
                kv.second(false, jz_hub::ChatHistoryResult(),
                          "与 server 的连接已断开, 聊天记录查询失败");
        }
    }

    notifyState();
    scheduleReconnect();
}

bool JZHubLink::sendPack(const JZNetPack *pack)
{
    if (!m_client)
        return false;
    if (!hubPackSendable(pack))
    {
        jzWarning() << "控制面包超过单包上限, 断开连接(type=" << pack->packetType() << ")";
        m_client->disconnectFromHost();
        return false;
    }
    m_client->sendPacket(pack);
    return true;
}

void JZHubLink::onPacket(JZNetPackPtr pack)
{
    if (!pack)
        return;

    const int type = pack->packetType();
    // 文件同步包(FileTrans 那一族)与任务控制面同一条 TCP: 先分流给 FileTrans。
    // client 侧是单连接, net_id 只在 server 侧有意义, 这里传 0。
    if (JZNetFileTrans::isFilePack(type))
    {
        m_fileTrans.recvPack(0, pack);
        return;
    }

    if (type == HubPack_helloAck)
    {
        JZHubPackHelloAck *ack = (JZHubPackHelloAck *)pack.get();
        m_helloAcked = true;
        m_online = ack->ok;
        m_acceptTasks = ack->acceptTasks;
        m_serverTimeMs = ack->serverTimeMs;
        m_lastError = ack->ok ? string() : ack->error;
        m_retryMs = 1000;

        if (ack->ok)
        {
            // 本进程全部 FileTrans 实例设同一个全局 id, 并重播 Hello 让 server/全网学到路由
            if (ack->endpointId > 0)
            {
                m_fileTrans.setLocalId(ack->endpointId);
                m_fileTrans.addRoute(JZNetFileTrans::kSpaceEndpointId, m_client, 0);
            }
            jzInfo().noquote().nospace() << "server 已接受: agentId=" << m_agentId
                                         << (ack->acceptTasks ? "" : "  (维护模式: 不接任务)");
            if (!m_heartbeat)
            {
                m_heartbeat = new JZTimer(this);
                connect(&m_heartbeat->sigTimeout, this, [this]() { sendHeartbeat(); });
            }
            m_heartbeat->start(5000);
        }
        else
        {
            jzWarning().noquote().nospace() << "server 拒绝上线: " << ack->error;
        }
        notifyState();
        return;
    }

    // 远端节点清单: server 是定义真源, 这里只负责转给宿主(建连/断连由 JZAgentCli 做)。
    if (type == HubPack_nodeConfig)
    {
        JZHubPackNodeConfig *in = (JZHubPackNodeConfig *)pack.get();
        if (m_onNodes)
            m_onNodes(in->nodes);
        return;
    }

    // 模型清单: server 是定义真源, 这里转给宿主替换当前模型候选(改完下一条任务生效)。
    if (type == HubPack_llmConfig)
    {
        JZHubPackLlmConfig *in = (JZHubPackLlmConfig *)pack.get();
        if (m_onLlm)
            m_onLlm(in->llm);
        return;
    }

    // 搜索源配置: server 是真源, 这里转给宿主替换当前 web_search 端点/鉴权。
    if (type == HubPack_searchConfig)
    {
        JZHubPackSearchConfig *in = (JZHubPackSearchConfig *)pack.get();
        if (m_onSearch)
            m_onSearch(in->search);
        return;
    }

    // bot 包: 同上, server 是真源 —— 宿主按包里的文件往 bots/<userId>/ 落盘。
    if (type == HubPack_botConfig)
    {
        JZHubPackBotConfig *in = (JZHubPackBotConfig *)pack.get();
        if (m_onBots)
            m_onBots(in->bots);
        return;
    }

    // 控制台切换工作区(按用户): 宿主只动这一位用户的监视项
    if (type == HubPack_workspace)
    {
        JZHubPackWorkspace *in = (JZHubPackWorkspace *)pack.get();
        if (m_onWorkspace)
            m_onWorkspace(in->userId, in->rootDir);
        return;
    }

    if (type == HubPack_taskSubmit)
    {
        JZHubPackTaskSubmit *in = (JZHubPackTaskSubmit *)pack.get();
        if (!m_acceptTasks)
        {
            jz_hub::TaskEndResult r;
            r.status = "failed";
            r.error = "server 处于维护模式, 不接受任务";
            sendTaskEnd(in->taskId, r);
            return;
        }
        jzInfo().noquote().nospace() << "收到任务: " << in->taskId;
        if (m_onSubmit)
            m_onSubmit(in->taskId, in->body);
        return;
    }

    if (type == HubPack_taskCancel)
    {
        JZHubPackTaskCancel *in = (JZHubPackTaskCancel *)pack.get();
        if (m_onCancel)
            m_onCancel(in->taskId);
        return;
    }

    if (type == HubPack_taskInput)
    {
        JZHubPackTaskInput *in = (JZHubPackTaskInput *)pack.get();
        if (m_onInput)
            m_onInput(in->taskId, in->text);
        return;
    }

    if (type == HubPack_taskInterrupt)
    {
        JZHubPackTaskInterrupt *in = (JZHubPackTaskInterrupt *)pack.get();
        if (m_onInterrupt)
            m_onInterrupt(in->taskId, in->text);
        return;
    }

    if (type == HubPack_reset)
    {
        JZHubPackReset *in = (JZHubPackReset *)pack.get();
        if (m_onReset)
            m_onReset(in->scope);
        return;
    }

    // 管理台的文件树: server 让这台 cli 在它自己的机器上做一次文件操作, 然后回包。
    if (type == HubPack_fsReq)
    {
        JZHubPackFsReq *in = (JZHubPackFsReq *)pack.get();
        if (!m_client)
            return;

        FsResult r;
        if (!m_onFs)
        {
            r.ok = false;
            r.error = "这台 cli 没有启用文件操作";
        }
        else
        {
            r = m_onFs(in->op, in->body, in->data);
        }

        JZHubPackFsRes res;
        res.reqId = in->reqId;
        res.ok = r.ok;
        res.error = r.error;
        res.size = r.size;
        res.mtime = r.mtime;
        res.truncated = r.truncated;
        {
            // read = 原始字节; list/change = 结构体的 JZDataStream 二进制(不再拼 JSON 文本)
            JZByteArray buf;
            if (in->op == "read")
                buf = JZByteArray(r.data.data(), (int)r.data.size());
            else if (in->op == "list" && r.ok)
            {
                JZDataStream s(&buf, JZ::WriteOnly);
                s << r.list;
            }
            else if (r.ok)
            {
                JZDataStream s(&buf, JZ::WriteOnly);
                s << r.change;
            }
            res.body = buf;
        }
        sendPack(&res);
        return;
    }

    // 群信息查询回包(cli -> server 的请求, server 查聊天库后回这里)。
    if (type == HubPack_groupInfoAck)
    {
        JZHubPackGroupInfoAck *ack = (JZHubPackGroupInfoAck *)pack.get();
        auto it = m_groupInfoWaits.find(ack->reqId);
        if (it == m_groupInfoWaits.end())
            return;
        GroupInfoHandler cb = it->second;
        m_groupInfoWaits.erase(it);
        if (!cb)
            return;
        if (!ack->ok)
            cb(false, jz_hub::GroupInfo(), ack->error.empty() ? string("群信息查询失败") : ack->error);
        else
            cb(true, ack->info, string());
        return;
    }

    // 派活回包(server 受理后回子任务 taskId)。
    if (type == HubPack_botCallAck)
    {
        JZHubPackBotCallAck *ack = (JZHubPackBotCallAck *)pack.get();
        auto it = m_botCallWaits.find(ack->reqId);
        if (it == m_botCallWaits.end())
            return;
        BotCallHandler cb = it->second;
        m_botCallWaits.erase(it);
        if (!cb)
            return;
        cb(ack->ok, ack->taskId, ack->botName,
           ack->ok ? string() : (ack->error.empty() ? string("派活失败") : ack->error));
        return;
    }

    // 知识库查询回包(cli -> server 的请求, server 查 knowledge.db 后回这里)。
    if (type == HubPack_knowledgeAck)
    {
        JZHubPackKnowledgeAck *ack = (JZHubPackKnowledgeAck *)pack.get();
        auto it = m_knowledgeWaits.find(ack->reqId);
        if (it == m_knowledgeWaits.end())
            return;
        KnowledgeHandler cb = it->second;
        m_knowledgeWaits.erase(it);
        if (!cb)
            return;
        if (!ack->ok)
            cb(false, jz_hub::KnowledgeResult(),
               ack->error.empty() ? string("知识库查询失败") : ack->error);
        else
            cb(true, ack->result, string());
        return;
    }

    // 验证子任务申请回包(server 分配 taskId/contextId)。
    if (type == HubPack_verifyTaskAck)
    {
        JZHubPackVerifyTaskAck *ack = (JZHubPackVerifyTaskAck *)pack.get();
        auto it = m_verifyTaskWaits.find(ack->reqId);
        if (it == m_verifyTaskWaits.end())
            return;
        VerifyTaskHandler cb = it->second;
        m_verifyTaskWaits.erase(it);
        if (!cb)
            return;
        cb(ack->ok, ack->taskId, ack->contextId,
           ack->ok ? string() : (ack->error.empty() ? string("验证子任务申请失败") : ack->error));
        return;
    }

    // 任务进度回包(task_status): 状态 + 已产出正文 + 子任务摘要, 拼成一段文本给模型。
    if (type == HubPack_taskStatusAck)
    {
        JZHubPackTaskStatusAck *ack = (JZHubPackTaskStatusAck *)pack.get();
        auto it = m_taskStatusWaits.find(ack->reqId);
        if (it == m_taskStatusWaits.end())
            return;
        TaskStatusHandler cb = it->second;
        m_taskStatusWaits.erase(it);
        if (!cb)
            return;
        cb(ack->ok, *ack, ack->ok ? string()
                                  : (ack->error.empty() ? string("任务状态查询失败") : ack->error));
        return;
    }

    // 聊天记录查询回包(chat_history)。
    if (type == HubPack_chatHistoryAck)
    {
        JZHubPackChatHistoryAck *ack = (JZHubPackChatHistoryAck *)pack.get();
        auto it = m_chatHistoryWaits.find(ack->reqId);
        if (it == m_chatHistoryWaits.end())
            return;
        ChatHistoryHandler cb = it->second;
        m_chatHistoryWaits.erase(it);
        if (!cb)
            return;
        if (!ack->ok)
            cb(false, jz_hub::ChatHistoryResult(),
               ack->error.empty() ? string("聊天记录查询失败") : ack->error);
        else
            cb(true, ack->result, string());
        return;
    }

    // 中止当前这一轮的回包(task_cancel)。
    if (type == HubPack_taskCancelAck)
    {
        JZHubPackTaskCancelAck *ack = (JZHubPackTaskCancelAck *)pack.get();
        auto it = m_taskCancelWaits.find(ack->reqId);
        if (it == m_taskCancelWaits.end())
            return;
        TaskCancelHandler cb = it->second;
        m_taskCancelWaits.erase(it);
        if (!cb)
            return;
        cb(ack->ok, ack->mode,
           ack->ok ? string() : (ack->error.empty() ? string("中止失败") : ack->error));
        return;
    }
}

bool JZHubLink::requestBotCall(const std::string &parentTaskId, const std::string &target,
                               const std::string &text, BotCallHandler cb)
{
    if (!m_client || !m_online || parentTaskId.empty())
        return false;

    // 派活要验群成员 + 建任务 + 落一条群消息, 比查群信息重, 给 20s。
    static const int kBotCallTimeoutMs = 20000;

    JZHubPackBotCallReq req;
    req.reqId = "bc" + std::to_string(++m_botCallSeq);
    req.parentTaskId = parentTaskId;
    req.target = target;
    req.text = text;
    const string reqId = req.reqId;
    m_botCallWaits[reqId] = std::move(cb);
    if (!sendPack(&req))
    {
        m_botCallWaits.erase(reqId);
        return false;
    }
    JZTimer::singleShot(kBotCallTimeoutMs, this, [this, reqId]()
    {
        auto it = m_botCallWaits.find(reqId);
        if (it == m_botCallWaits.end())
            return;
        BotCallHandler fail = it->second;
        m_botCallWaits.erase(it);
        if (fail)
            fail(false, string(), string(), "派活超时(server 没有回包)");
    });
    return true;
}

bool JZHubLink::requestGroupInfo(const std::string &channelId, GroupInfoHandler cb)
{
    if (!m_client || !m_online || channelId.empty())
        return false;

    // 回包必须有兜底: server 掉线/卡住时, 工具层等不到结果就永远挂着这一格,
    // 整轮任务静默停住(web_search 早期就是这么踩的)。
    static const int kGroupInfoTimeoutMs = 15000;

    JZHubPackGroupInfoReq req;
    req.reqId = "gi" + std::to_string(++m_groupInfoSeq);
    req.channelId = channelId;
    const string reqId = req.reqId;
    m_groupInfoWaits[reqId] = std::move(cb);
    if (!sendPack(&req))
    {
        m_groupInfoWaits.erase(reqId);
        return false;
    }
    JZTimer::singleShot(kGroupInfoTimeoutMs, this, [this, reqId]()
    {
        auto it = m_groupInfoWaits.find(reqId);
        if (it == m_groupInfoWaits.end())
            return;
        GroupInfoHandler fail = it->second;
        m_groupInfoWaits.erase(it);
        if (fail)
            fail(false, jz_hub::GroupInfo(), "群信息查询超时(server 没有回包)");
    });
    return true;
}

bool JZHubLink::requestKnowledge(const jz_hub::KnowledgeReq &req, KnowledgeHandler cb)
{
    if (!m_client || !m_online)
        return false;

    // 检索要扫全库(server 侧全量扫 + 打分), 比查群信息重, 给 20s。
    // 同样必须有兜底: 等不到回包时工具层要回一句话给模型, 不能把整轮挂死。
    static const int kKnowledgeTimeoutMs = 20000;

    JZHubPackKnowledgeReq pack;
    pack.reqId = "kb" + std::to_string(++m_knowledgeSeq);
    pack.body = req;
    const string reqId = pack.reqId;
    m_knowledgeWaits[reqId] = std::move(cb);
    if (!sendPack(&pack))
    {
        m_knowledgeWaits.erase(reqId);
        return false;
    }
    JZTimer::singleShot(kKnowledgeTimeoutMs, this, [this, reqId]()
    {
        auto it = m_knowledgeWaits.find(reqId);
        if (it == m_knowledgeWaits.end())
            return;
        KnowledgeHandler fail = it->second;
        m_knowledgeWaits.erase(it);
        if (fail)
            fail(false, jz_hub::KnowledgeResult(), "知识库查询超时(server 没有回包)");
    });
    return true;
}

bool JZHubLink::requestVerifyTask(const std::string &parentTaskId, const std::string &prompt,
                                  VerifyTaskHandler cb)
{
    if (!m_client || !m_online || parentTaskId.empty())
        return false;

    static const int kVerifyTaskTimeoutMs = 20000;

    JZHubPackVerifyTaskReq req;
    req.reqId = "vt" + std::to_string(++m_verifyTaskSeq);
    req.parentTaskId = parentTaskId;
    req.prompt = prompt;
    const string reqId = req.reqId;
    m_verifyTaskWaits[reqId] = std::move(cb);
    if (!sendPack(&req))
    {
        m_verifyTaskWaits.erase(reqId);
        return false;
    }
    JZTimer::singleShot(kVerifyTaskTimeoutMs, this, [this, reqId]()
    {
        auto it = m_verifyTaskWaits.find(reqId);
        if (it == m_verifyTaskWaits.end())
            return;
        VerifyTaskHandler fail = it->second;
        m_verifyTaskWaits.erase(it);
        if (fail)
            fail(false, string(), string(), "验证子任务申请超时(server 没有回包)");
    });
    return true;
}

bool JZHubLink::requestTaskStatus(const std::string &taskId, TaskStatusHandler cb)
{
    if (!m_client || !m_online || taskId.empty())
        return false;

    // 查一条任务的状态: 只是读记录, 与群信息同档给 15s。
    static const int kTaskStatusTimeoutMs = 15000;

    JZHubPackTaskStatusReq req;
    req.reqId = "ts" + std::to_string(++m_taskStatusSeq);
    req.taskId = taskId;
    const string reqId = req.reqId;
    m_taskStatusWaits[reqId] = std::move(cb);
    if (!sendPack(&req))
    {
        m_taskStatusWaits.erase(reqId);
        return false;
    }
    JZTimer::singleShot(kTaskStatusTimeoutMs, this, [this, reqId]()
    {
        auto it = m_taskStatusWaits.find(reqId);
        if (it == m_taskStatusWaits.end())
            return;
        TaskStatusHandler fail = it->second;
        m_taskStatusWaits.erase(it);
        if (fail)
            fail(false, JZHubPackTaskStatusAck(), "任务状态查询超时(server 没有回包)");
    });
    return true;
}

bool JZHubLink::requestTaskCancel(const std::string &taskId, const std::string &mode,
                                  const std::string &text, TaskCancelHandler cb)
{
    if (!m_client || !m_online || taskId.empty())
        return false;

    // 中止一轮: 与派活同档给 20s(它要在 server 侧找 run + 给 cli 发包 + 留痕)。
    static const int kTaskCancelTimeoutMs = 20000;

    JZHubPackTaskCancelReq req;
    req.reqId = "tc" + std::to_string(++m_taskCancelSeq);
    req.taskId = taskId;
    req.mode = mode.empty() ? string("stop") : mode;
    req.text = text;
    const string reqId = req.reqId;
    m_taskCancelWaits[reqId] = std::move(cb);
    if (!sendPack(&req))
    {
        m_taskCancelWaits.erase(reqId);
        return false;
    }
    JZTimer::singleShot(kTaskCancelTimeoutMs, this, [this, reqId]()
    {
        auto it = m_taskCancelWaits.find(reqId);
        if (it == m_taskCancelWaits.end())
            return;
        TaskCancelHandler fail = it->second;
        m_taskCancelWaits.erase(it);
        if (fail)
            fail(false, string(), "中止请求超时(server 没有回包)");
    });
    return true;
}

bool JZHubLink::requestChatHistory(const std::string &channelId, long long beforeMs, int limit,
                                   const std::string &keyword, const std::string &excludeBotId,
                                   ChatHistoryHandler cb)
{
    if (!m_client || !m_online || channelId.empty())
        return false;

    // 一次 SQLite 查询, 与群信息同档给 15s(它还要序列化整段记录)。
    static const int kChatHistoryTimeoutMs = 15000;

    JZHubPackChatHistoryReq req;
    req.reqId = "ch" + std::to_string(++m_chatHistorySeq);
    req.channelId = channelId;
    req.beforeMs = beforeMs;
    req.limit = limit > 0 ? limit : 30;
    req.keyword = keyword;
    req.excludeBotId = excludeBotId;
    const string reqId = req.reqId;
    m_chatHistoryWaits[reqId] = std::move(cb);
    if (!sendPack(&req))
    {
        m_chatHistoryWaits.erase(reqId);
        return false;
    }
    JZTimer::singleShot(kChatHistoryTimeoutMs, this, [this, reqId]()
    {
        auto it = m_chatHistoryWaits.find(reqId);
        if (it == m_chatHistoryWaits.end())
            return;
        ChatHistoryHandler fail = it->second;
        m_chatHistoryWaits.erase(it);
        if (fail)
            fail(false, jz_hub::ChatHistoryResult(), "聊天记录查询超时(server 没有回包)");
    });
    return true;
}

void JZHubLink::sendHello()
{
    if (!m_client)
        return;

    JZHubPackHello hello;
    hello.agentId = m_agentId;
    hello.token = m_config.token;      // 这台 cli 自己的接入凭据(server 查注册表核对)
    hello.name = m_config.name;
    hello.version = m_config.version;
    hello.rootDir = m_config.rootDir;
    hello.project = m_config.project;
    hello.modelName = m_config.modelName;
    hello.contextWindow = m_config.contextWindow;
    hello.modelWindows = m_config.modelWindows;
    hello.nodes = m_nodesProvider ? m_nodesProvider() : vector<jz_hub::NodeInfo>();
    sendPack(&hello);
}

void JZHubLink::sendHeartbeat()
{
    if (!m_client || !m_online)
        return;

    JZHubPackHeartbeat hb;
    hb.busy = m_busy;
    hb.round = m_round;
    hb.taskId = m_taskId;
    hb.nodes = m_nodesProvider ? m_nodesProvider() : vector<jz_hub::NodeInfo>();
    sendPack(&hb);
}

void JZHubLink::scheduleReconnect()
{
    if (m_config.host.empty())
        return;

    // 只登记"最早什么时候能再连"(退避), 真正的重连由常驻看护 timer 兑现 —— 一条路径管到底
    const int delayMs = m_retryMs;
    m_retryMs = min(m_retryMs * 2, 30000);
    m_nextRetryMs = JZDateTime::currentMSecsSinceEpoch() + delayMs;
    jzInfo().noquote().nospace() << "server 连接 " << delayMs << "ms 后重试";
}

void JZHubLink::setTaskState(bool busy, int round, const string &taskId)
{
    m_busy = busy;
    m_round = round;
    m_taskId = taskId;
    // 状态变了立刻上报一次, 别等下一个 5s 心跳(管理台看到的忙闲才跟手)
    sendHeartbeat();
}

void JZHubLink::sendWorkspaceFiles(const string &userId, const string &rootDir,
                                   const vector<string> &paths,
                                   const vector<string> &kinds)
{
    // 文件变动只是"刷新提示": 离线/没连上就丢, 不排队、不重发。
    if (!m_client || !m_online || userId.empty() || paths.empty() || paths.size() != kinds.size())
        return;

    JZHubPackWorkspaceFiles pack;
    pack.userId = userId;
    pack.rootDir = rootDir;
    pack.paths = paths;
    pack.kinds = kinds;
    sendPack(&pack);
}

void JZHubLink::sendTaskEvent(const string &taskId, const string &type,
                              const jz_hub::TaskEventData &data)
{
    if (!m_client || !m_online || taskId.empty())
        return;

    JZHubPackTaskEvent ev;
    ev.taskId = taskId;
    ev.type = type;
    ev.data = data;

    // 载荷结构已经"一次成型"(cli 侧不再有 JSON 可裁), 超限只按结构体积判,
    // 退到 truncated(原始字节数 + 4KiB 预览), 绝不硬切正文。
    // context_history 是存档数据, 阈值放大到单包上限附近(见 kMaxCtxEventBytes)。
    const bool isCtx = (type == "context_history");
    size_t bytes = hubEventBytes(data);
    if (bytes > (isCtx ? kMaxCtxEventBytes : kMaxEventBytes))
    {
        // 单条消息的图把包撑爆了: 先丢图保住消息本身(历史少一张图, 总比整条消息没了强)
        if (isCtx && data.context_history.isSome() && !data.context_history.value().images.empty())
        {
            jz_hub::TaskEventData slim = data;
            slim.context_history.value().images.clear();
            jzWarning() << "context_history 超过单包余量, 丢弃该条消息的图片: bytes="
                        << (int64_t)bytes;
            bytes = hubEventBytes(slim);
            if (bytes <= kMaxCtxEventBytes)
            {
                ev.data = slim;
                sendPack(&ev);
                return;
            }
        }

        jz_hub::EventTruncated tr;
        tr.truncated = true;
        tr.bytes = (int64_t)bytes;
        tr.preview = headBytes(eventPreviewSource(data), kPreviewBytes);
        ev.data = jz_hub::TaskEventData();
        ev.data.truncated = JZOptional<jz_hub::EventTruncated>::Some(tr);
    }
    sendPack(&ev);
}

void JZHubLink::sendTaskInputMiss(const string &taskId, const string &text)
{
    if (!m_client || !m_online || taskId.empty())
        return;
    JZHubPackTaskInputMiss miss;
    miss.taskId = taskId;
    miss.text = text;
    sendPack(&miss);
}

void JZHubLink::sendContextMiss(const string &taskId)
{
    if (!m_client || !m_online || taskId.empty())
        return;
    JZHubPackContextMiss miss;
    miss.taskId = taskId;
    sendPack(&miss);
}

void JZHubLink::sendTaskEnd(const string &taskId, const jz_hub::TaskEndResult &result)
{
    if (!m_client || !m_online)
    {
        jzWarning().noquote().nospace() << "与 server 断开, 任务 " << taskId << " 的回包没能送达";
        return;
    }

    JZHubPackTaskEnd end;
    end.taskId = taskId;
    end.result = result;
    sendPack(&end);
}

void JZHubLink::notifyState()
{
    if (m_onState)
        m_onState();
}
