#include "JZHubLink.h"

#include <algorithm>

#include "JZAgentHubPacket.h"
#include "JZDebug.h"
#include "JZNet/JZNetClient.h"
#include "JZNet/JZNetPacket.h"
#include "JZTimer.h"

using namespace std;

// 事件单包上限: 网页 <=128KiB 滚到可见自动回拉, 更大保留点击确认 —— 这里必须
// 高于 128KiB, 否则超过阈值的内容在上行时就只剩预览, 点确认也取不到完整内容。
// 1MiB 仍远低于 JZNetPackManager 默认单包上限(10MB); 超了不硬切 JSON,
// 换成一个说明性的小对象(带原始 bytes + 4KiB preview)。
static const size_t kMaxEventBytes = 1024 * 1024;
static const size_t kMaxResultBytes = 1024 * 1024;
static const size_t kPreviewBytes = 4 * 1024;

static string stripNewline(string s)
{
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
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

static string capPayload(const Json::Value &v, size_t maxBytes, uint8_t &encoding)
{
    string payload = stripNewline(Json::FastWriter().write(v));
    encoding = 0;

    // 工具输出/JSON 重复度高, 超过 4KB 就先压; 压后仍不超既有上限才用。
    string zipped;
    hubPackZipEncode(payload, zipped, encoding);
    if (encoding == 1 && zipped.size() <= maxBytes)
        return zipped;
    encoding = 0;
    if (payload.size() <= maxBytes)
        return payload;

    // 压不下来才退回说明性截断, 不硬切 JSON。
    Json::Value small(Json::objectValue);
    small["truncated"] = true;
    small["bytes"] = (Json::Int64)payload.size();
    small["preview"] = headBytes(payload, kPreviewBytes);
    return stripNewline(Json::FastWriter().write(small));
}

static bool parseJson(const string &text, Json::Value &out)
{
    Json::Reader reader;
    return reader.parse(text, out) && !out.isNull();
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
    if (!m_config.token.empty())
        m_client->setToken(m_config.token);

    // 文件同步与任务控制面共用同一条 TCP: 把 client 交给 FileTrans 发/收文件包。
    m_fileTrans.setClient(m_client);

    connect(&m_client->sigConnected, this, &JZHubLink::onConnected);
    connect(&m_client->sigDisconnected, this, &JZHubLink::onDisconnected);
    connect(&m_client->sigPacketReceive, this, [this](JZNetPackPtr pack) { onPacket(pack); });

    jzInfo().noquote().nospace() << "连接 server(控制面) " << m_config.host << ":" << m_config.port
                                 << "  agentId=" << m_agentId;
    m_client->connectToHost(m_config.host, m_config.port);
}

void JZHubLink::onConnected()
{
    sendHello();

    // 与 JZNodeLink 同一个理由: JZNet 的 token 只派生密钥, 写错的表现是"包解不开",
    // 不给超时的话现场只会看到"连上了但什么也没发生"。
    JZTimer::singleShot(3000, this, [this]()
    {
        if (m_helloAcked)
            return;
        m_lastError = "server 没有回应 hello(3s): 多半是 token 不匹配或端口不对";
        jzWarning().noquote().nospace() << m_lastError;
        if (m_client)
            m_client->disconnectFromHost();
    });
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
                kv.second(false, Json::Value(), "与 server 的连接已断开, 群信息查询失败");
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

    if (type == HubPack_taskSubmit)
    {
        JZHubPackTaskSubmit *in = (JZHubPackTaskSubmit *)pack.get();
        string bodyText;
        if (!hubPackZipDecode(in->body, in->encoding, bodyText))
        {
            Json::Value r;
            r["status"] = "failed";
            r["error"] = "taskSubmit body 解压失败";
            sendTaskEnd(in->taskId, r);
            return;
        }
        Json::Value body;
        if (!parseJson(bodyText, body) || !body.isObject())
        {
            jzWarning().noquote().nospace() << "taskSubmit 的 body 不是 JSON 对象, 已丢弃";
            Json::Value r;
            r["status"] = "failed";
            r["error"] = "taskSubmit body 不是合法 JSON";
            sendTaskEnd(in->taskId, r);
            return;
        }
        if (!m_acceptTasks)
        {
            Json::Value r;
            r["status"] = "failed";
            r["error"] = "server 处于维护模式, 不接受任务";
            sendTaskEnd(in->taskId, r);
            return;
        }
        jzInfo().noquote().nospace() << "收到任务: " << in->taskId;
        if (m_onSubmit)
            m_onSubmit(in->taskId, body);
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
            r = m_onFs(in->op, in->body);
        }

        JZHubPackFsRes res;
        res.reqId = in->reqId;
        res.ok = r.ok;
        res.error = r.error;
        // 原始文件字节也走 zlib, 文本类文件压缩收益很大。
        res.body = r.body;
        res.encoding = 0;
        string wire;
        hubPackZipEncode(r.body, wire, res.encoding);
        if (res.encoding == 1)
            res.body = wire;
        res.size = r.size;
        res.mtime = r.mtime;
        res.truncated = r.truncated;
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
        Json::Value info;
        string infoText;
        if (!ack->ok)
            cb(false, Json::Value(), ack->error.empty() ? string("群信息查询失败") : ack->error);
        else if (!hubPackZipDecode(ack->info, ack->encoding, infoText) ||
                 !parseJson(infoText, info) || !info.isObject())
            cb(false, Json::Value(), "群信息回包解析失败");
        else
            cb(true, info, string());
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
            fail(false, Json::Value(), "群信息查询超时(server 没有回包)");
    });
    return true;
}

void JZHubLink::sendHello()
{
    if (!m_client)
        return;

    JZHubPackHello hello;
    hello.agentId = m_agentId;
    hello.name = m_config.name;
    hello.version = m_config.version;
    hello.rootDir = m_config.rootDir;
    hello.project = m_config.project;
    hello.modelName = m_config.modelName;
    hello.contextWindow = m_config.contextWindow;
    hello.modelWindows = m_config.modelWindows;
    hello.nodes = nodesJson();
    hello.bots = m_config.bots;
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
    hb.nodes = nodesJson();
    sendPack(&hb);
}

void JZHubLink::scheduleReconnect()
{
    if (m_config.host.empty())
        return;

    const int delayMs = m_retryMs;
    m_retryMs = min(m_retryMs * 2, 30000);

    jzInfo().noquote().nospace() << "server 连接 " << delayMs << "ms 后重试";
    JZTimer::singleShot(delayMs, this, [this]()
    {
        if (m_client)
        {
            m_client->deleteLater();
            m_client = nullptr;
        }
        connectToServer();
    });
}

string JZHubLink::nodesJson() const
{
    return m_nodesProvider ? m_nodesProvider() : string("[]");
}

void JZHubLink::setTaskState(bool busy, int round, const string &taskId)
{
    m_busy = busy;
    m_round = round;
    m_taskId = taskId;
    // 状态变了立刻上报一次, 别等下一个 5s 心跳(管理台看到的忙闲才跟手)
    sendHeartbeat();
}

void JZHubLink::sendTaskEvent(const string &taskId, const string &type, const Json::Value &data)
{
    if (!m_client || !m_online || taskId.empty())
        return;

    JZHubPackTaskEvent ev;
    ev.taskId = taskId;
    ev.type = type;
    ev.data = capPayload(data, kMaxEventBytes, ev.encoding);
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

void JZHubLink::sendTaskEnd(const string &taskId, const Json::Value &result)
{
    if (!m_client || !m_online)
    {
        jzWarning().noquote().nospace() << "与 server 断开, 任务 " << taskId << " 的回包没能送达";
        return;
    }

    JZHubPackTaskEnd end;
    end.taskId = taskId;
    end.result = capPayload(result, kMaxResultBytes, end.encoding);
    sendPack(&end);
}

void JZHubLink::notifyState()
{
    if (m_onState)
        m_onState();
}
