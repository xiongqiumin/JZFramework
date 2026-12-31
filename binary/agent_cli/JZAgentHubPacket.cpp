#include <mutex>

#include "JZAgentHubPacket.h"
#include "JZDebug.h"

// ---------------------------------------------------------------------------
// 与 JZAgentNodePacket 同一套规则: 只做字段序列化, 不含业务逻辑。
// 字段顺序一旦发布就不要改(两端版本不同会错位)。
// ---------------------------------------------------------------------------

// ---- hello ----
int JZHubPackHello::packetType() const
{
    return HubPack_hello;
}

void JZHubPackHello::saveToStream(JZDataStream &s) const
{
    s << agentId << name << version << rootDir << project << modelName << nodes;
    s << contextWindow << modelWindows;
    s << token;    // 追加在末尾(已有字段顺序不动)
}

void JZHubPackHello::loadFromStream(JZDataStream &s)
{
    s >> agentId >> name >> version >> rootDir >> project >> modelName >> nodes;
    s >> contextWindow >> modelWindows;
    s >> token;
}

// ---- helloAck ----
JZHubPackHelloAck::JZHubPackHelloAck()
{
    ok = false;
    acceptTasks = true;
    serverTimeMs = 0;
}

int JZHubPackHelloAck::packetType() const
{
    return HubPack_helloAck;
}

void JZHubPackHelloAck::saveToStream(JZDataStream &s) const
{
    s << ok << error << acceptTasks << serverTimeMs << endpointId;
}

void JZHubPackHelloAck::loadFromStream(JZDataStream &s)
{
    s >> ok >> error >> acceptTasks >> serverTimeMs >> endpointId;
}

// ---- heartbeat ----
JZHubPackHeartbeat::JZHubPackHeartbeat()
{
    busy = false;
    round = 0;
}

int JZHubPackHeartbeat::packetType() const
{
    return HubPack_heartbeat;
}

void JZHubPackHeartbeat::saveToStream(JZDataStream &s) const
{
    s << busy << round << taskId << nodes;
}

void JZHubPackHeartbeat::loadFromStream(JZDataStream &s)
{
    s >> busy >> round >> taskId >> nodes;
}

// ---- nodeConfig(server -> cli: 远端节点清单, 后台「CLI」页配置) ----
int JZHubPackNodeConfig::packetType() const
{
    return HubPack_nodeConfig;
}

void JZHubPackNodeConfig::saveToStream(JZDataStream &s) const
{
    s << nodes;
}

void JZHubPackNodeConfig::loadFromStream(JZDataStream &s)
{
    s >> nodes;
}

// ---- llmConfig(server -> cli: 模型清单, 定义真源在 server) ----
int JZHubPackLlmConfig::packetType() const
{
    return HubPack_llmConfig;
}

void JZHubPackLlmConfig::saveToStream(JZDataStream &s) const
{
    s << llm;
}

void JZHubPackLlmConfig::loadFromStream(JZDataStream &s)
{
    s >> llm;
}

// ---- searchConfig(server -> cli: 搜索源配置, 定义真源在 server) ----
int JZHubPackSearchConfig::packetType() const
{
    return HubPack_searchConfig;
}

void JZHubPackSearchConfig::saveToStream(JZDataStream &s) const
{
    s << search;
}

void JZHubPackSearchConfig::loadFromStream(JZDataStream &s)
{
    s >> search;
}

// ---- botConfig(server -> cli: bot 定义 + 落盘文件, 定义真源在 server) ----
int JZHubPackBotConfig::packetType() const
{
    return HubPack_botConfig;
}

void JZHubPackBotConfig::saveToStream(JZDataStream &s) const
{
    s << bots;
}

void JZHubPackBotConfig::loadFromStream(JZDataStream &s)
{
    s >> bots;
}

// ---- workspace(server -> cli: 控制台当前工作区) ----
int JZHubPackWorkspace::packetType() const
{
    return HubPack_workspace;
}

void JZHubPackWorkspace::saveToStream(JZDataStream &s) const
{
    s << userId << rootDir;
}

void JZHubPackWorkspace::loadFromStream(JZDataStream &s)
{
    s >> userId >> rootDir;
}

// ---- workspaceFiles(cli -> server: 工作区变动, 合并上报) ----
int JZHubPackWorkspaceFiles::packetType() const
{
    return HubPack_workspaceFiles;
}

void JZHubPackWorkspaceFiles::saveToStream(JZDataStream &s) const
{
    s << userId << rootDir << paths << kinds;
}

void JZHubPackWorkspaceFiles::loadFromStream(JZDataStream &s)
{
    s >> userId >> rootDir >> paths >> kinds;
}

// ---- taskSubmit ----
int JZHubPackTaskSubmit::packetType() const
{
    return HubPack_taskSubmit;
}

void JZHubPackTaskSubmit::saveToStream(JZDataStream &s) const
{
    s << taskId << body;
}

void JZHubPackTaskSubmit::loadFromStream(JZDataStream &s)
{
    s >> taskId >> body;
}

// ---- taskCancel ----
int JZHubPackTaskCancel::packetType() const
{
    return HubPack_taskCancel;
}

void JZHubPackTaskCancel::saveToStream(JZDataStream &s) const
{
    s << taskId;
}

void JZHubPackTaskCancel::loadFromStream(JZDataStream &s)
{
    s >> taskId;
}

// ---- taskInput(server -> cli: 运行中任务插队一条 pending 用户消息) ----
int JZHubPackTaskInput::packetType() const
{
    return HubPack_taskInput;
}

void JZHubPackTaskInput::saveToStream(JZDataStream &s) const
{
    s << taskId << text;
}

void JZHubPackTaskInput::loadFromStream(JZDataStream &s)
{
    s >> taskId >> text;
}

// ---- taskInputMiss(cli -> server: 插队未命中, 请补 recordContinue) ----
int JZHubPackTaskInputMiss::packetType() const
{
    return HubPack_taskInputMiss;
}

void JZHubPackTaskInputMiss::saveToStream(JZDataStream &s) const
{
    s << taskId << text;
}

void JZHubPackTaskInputMiss::loadFromStream(JZDataStream &s)
{
    s >> taskId >> text;
}

// ---- contextMiss(cli -> server: 增量上下文未命中, 请全量推一次) ----
int JZHubPackContextMiss::packetType() const
{
    return HubPack_contextMiss;
}

void JZHubPackContextMiss::saveToStream(JZDataStream &s) const
{
    s << taskId;
}

void JZHubPackContextMiss::loadFromStream(JZDataStream &s)
{
    s >> taskId;
}

// ---- taskInterrupt(server -> cli: 打断在跑任务, 下发收尾提示词) ----
int JZHubPackTaskInterrupt::packetType() const
{
    return HubPack_taskInterrupt;
}

void JZHubPackTaskInterrupt::saveToStream(JZDataStream &s) const
{
    s << taskId << text;
}

void JZHubPackTaskInterrupt::loadFromStream(JZDataStream &s)
{
    s >> taskId >> text;
}

// ---- reset ----
int JZHubPackReset::packetType() const
{
    return HubPack_reset;
}

void JZHubPackReset::saveToStream(JZDataStream &s) const
{
    s << scope;
}

void JZHubPackReset::loadFromStream(JZDataStream &s)
{
    s >> scope;
}

// ---- taskEvent ----
int JZHubPackTaskEvent::packetType() const
{
    return HubPack_taskEvent;
}

void JZHubPackTaskEvent::saveToStream(JZDataStream &s) const
{
    s << taskId << type << data;
}

void JZHubPackTaskEvent::loadFromStream(JZDataStream &s)
{
    s >> taskId >> type >> data;
}

// ---- taskEnd ----
int JZHubPackTaskEnd::packetType() const
{
    return HubPack_taskEnd;
}

void JZHubPackTaskEnd::saveToStream(JZDataStream &s) const
{
    s << taskId << result;
}

void JZHubPackTaskEnd::loadFromStream(JZDataStream &s)
{
    s >> taskId >> result;
}

// ---- fsReq(server -> cli: 在 cli 本机做一次文件操作) ----
int JZHubPackFsReq::packetType() const
{
    return HubPack_fsReq;
}

void JZHubPackFsReq::saveToStream(JZDataStream &s) const
{
    s << reqId << op << body << data;
}

void JZHubPackFsReq::loadFromStream(JZDataStream &s)
{
    s >> reqId >> op >> body >> data;
}

// ---- fsRes ----
JZHubPackFsRes::JZHubPackFsRes()
{
    ok = false;
    size = 0;
    mtime = 0;
    truncated = false;
}

int JZHubPackFsRes::packetType() const
{
    return HubPack_fsRes;
}

void JZHubPackFsRes::saveToStream(JZDataStream &s) const
{
    s << reqId << ok << error << body << size << mtime << truncated;
}

void JZHubPackFsRes::loadFromStream(JZDataStream &s)
{
    s >> reqId >> ok >> error >> body >> size >> mtime >> truncated;
}

// ---- groupInfoReq(cli -> server) ----
int JZHubPackGroupInfoReq::packetType() const
{
    return HubPack_groupInfoReq;
}

void JZHubPackGroupInfoReq::saveToStream(JZDataStream &s) const
{
    s << reqId << channelId;
}

void JZHubPackGroupInfoReq::loadFromStream(JZDataStream &s)
{
    s >> reqId >> channelId;
}

// ---- groupInfoAck ----
JZHubPackGroupInfoAck::JZHubPackGroupInfoAck()
{
    ok = false;
}

int JZHubPackGroupInfoAck::packetType() const
{
    return HubPack_groupInfoAck;
}

void JZHubPackGroupInfoAck::saveToStream(JZDataStream &s) const
{
    s << reqId << ok << error << info;
}

void JZHubPackGroupInfoAck::loadFromStream(JZDataStream &s)
{
    s >> reqId >> ok >> error >> info;
}

// ---- botCallReq(cli -> server) ----
int JZHubPackBotCallReq::packetType() const
{
    return HubPack_botCallReq;
}

void JZHubPackBotCallReq::saveToStream(JZDataStream &s) const
{
    s << reqId << parentTaskId << target << text;
}

void JZHubPackBotCallReq::loadFromStream(JZDataStream &s)
{
    s >> reqId >> parentTaskId >> target >> text;
}

// ---- botCallAck ----
JZHubPackBotCallAck::JZHubPackBotCallAck()
{
    ok = false;
}

int JZHubPackBotCallAck::packetType() const
{
    return HubPack_botCallAck;
}

void JZHubPackBotCallAck::saveToStream(JZDataStream &s) const
{
    s << reqId << ok << error << taskId << botName;
}

void JZHubPackBotCallAck::loadFromStream(JZDataStream &s)
{
    s >> reqId >> ok >> error >> taskId >> botName;
}

// ---- knowledgeReq(cli -> server: 知识库查询) ----
int JZHubPackKnowledgeReq::packetType() const
{
    return HubPack_knowledgeReq;
}

void JZHubPackKnowledgeReq::saveToStream(JZDataStream &s) const
{
    s << reqId << body;
}

void JZHubPackKnowledgeReq::loadFromStream(JZDataStream &s)
{
    s >> reqId >> body;
}

// ---- knowledgeAck ----
JZHubPackKnowledgeAck::JZHubPackKnowledgeAck()
{
    ok = false;
}

int JZHubPackKnowledgeAck::packetType() const
{
    return HubPack_knowledgeAck;
}

void JZHubPackKnowledgeAck::saveToStream(JZDataStream &s) const
{
    s << reqId << ok << error << result;
}

void JZHubPackKnowledgeAck::loadFromStream(JZDataStream &s)
{
    s >> reqId >> ok >> error >> result;
}

// ---- verifyTaskReq(cli -> server) ----
int JZHubPackVerifyTaskReq::packetType() const
{
    return HubPack_verifyTaskReq;
}

void JZHubPackVerifyTaskReq::saveToStream(JZDataStream &s) const
{
    s << reqId << parentTaskId << prompt;
}

void JZHubPackVerifyTaskReq::loadFromStream(JZDataStream &s)
{
    s >> reqId >> parentTaskId >> prompt;
}

// ---- verifyTaskAck ----
JZHubPackVerifyTaskAck::JZHubPackVerifyTaskAck()
{
    ok = false;
}

int JZHubPackVerifyTaskAck::packetType() const
{
    return HubPack_verifyTaskAck;
}

void JZHubPackVerifyTaskAck::saveToStream(JZDataStream &s) const
{
    s << reqId << ok << error << taskId << contextId;
}

void JZHubPackVerifyTaskAck::loadFromStream(JZDataStream &s)
{
    s >> reqId >> ok >> error >> taskId >> contextId;
}

// ---- taskStatus(查当前任务的进度) ----
int JZHubPackTaskStatusReq::packetType() const
{
    return HubPack_taskStatusReq;
}

void JZHubPackTaskStatusReq::saveToStream(JZDataStream &s) const
{
    s << reqId << taskId;
}

void JZHubPackTaskStatusReq::loadFromStream(JZDataStream &s)
{
    s >> reqId >> taskId;
}

JZHubPackTaskStatusAck::JZHubPackTaskStatusAck()
{
    ok = false;
}

int JZHubPackTaskStatusAck::packetType() const
{
    return HubPack_taskStatusAck;
}

void JZHubPackTaskStatusAck::saveToStream(JZDataStream &s) const
{
    s << reqId << ok << error << taskId << state << prompt << reply << childSummary;
}

void JZHubPackTaskStatusAck::loadFromStream(JZDataStream &s)
{
    s >> reqId >> ok >> error >> taskId >> state >> prompt >> reply >> childSummary;
}

// ---- taskCancel(中止当前这一轮) ----
int JZHubPackTaskCancelReq::packetType() const
{
    return HubPack_taskCancelReq;
}

void JZHubPackTaskCancelReq::saveToStream(JZDataStream &s) const
{
    s << reqId << taskId << mode << text;
}

void JZHubPackTaskCancelReq::loadFromStream(JZDataStream &s)
{
    s >> reqId >> taskId >> mode >> text;
}

JZHubPackTaskCancelAck::JZHubPackTaskCancelAck()
{
    ok = false;
}

int JZHubPackTaskCancelAck::packetType() const
{
    return HubPack_taskCancelAck;
}

void JZHubPackTaskCancelAck::saveToStream(JZDataStream &s) const
{
    s << reqId << ok << error << mode;
}

void JZHubPackTaskCancelAck::loadFromStream(JZDataStream &s)
{
    s >> reqId >> ok >> error >> mode;
}

// ---- chatHistory(聊天记录查询) ----
int JZHubPackChatHistoryReq::packetType() const
{
    return HubPack_chatHistoryReq;
}

void JZHubPackChatHistoryReq::saveToStream(JZDataStream &s) const
{
    s << reqId << channelId << beforeMs << limit << keyword << excludeBotId;
}

void JZHubPackChatHistoryReq::loadFromStream(JZDataStream &s)
{
    s >> reqId >> channelId >> beforeMs >> limit >> keyword >> excludeBotId;
}

JZHubPackChatHistoryAck::JZHubPackChatHistoryAck()
{
    ok = false;
}

int JZHubPackChatHistoryAck::packetType() const
{
    return HubPack_chatHistoryAck;
}

void JZHubPackChatHistoryAck::saveToStream(JZDataStream &s) const
{
    s << reqId << ok << error << result;
}

void JZHubPackChatHistoryAck::loadFromStream(JZDataStream &s)
{
    s >> reqId >> ok >> error >> result;
}

bool hubPackSendable(const JZNetPack *pack)
{
    if (!pack)
        return false;

    // 与 JZNetPacketProcessor::formatPacket 的明文部分完全一致(加密后长度 = 明文长度 + 20,
    // 接收侧按明文长度判上限), 这样预检通过的包一定不会在 formatPacket 里触发超限。
    JZByteArray buffer;
    JZDataStream s(&buffer, JZ::WriteOnly);
    s.setMaxSize(JZNetPackManager::maxPackSize());
    s << (uint8_t)PACK_HEAD;
    s << (int32_t)0;
    s << (int32_t)pack->packetType();
    pack->saveToStream(s);
    return !s.isError() && (int)buffer.size() <= JZNetPackManager::maxPackSize();
}

void JZAgentHubPacketInit()
{
    // 幂等 + 线程安全(JZNetPackManager::registPack 重复注册会断言)
    static std::once_flag once;
    std::call_once(once, [] {
        JZNetPackManager *m = JZNetPackManager::instance();
        m->registPack<JZHubPackHello>(HubPack_hello);
        m->registPack<JZHubPackHelloAck>(HubPack_helloAck);
        m->registPack<JZHubPackHeartbeat>(HubPack_heartbeat);
        m->registPack<JZHubPackTaskSubmit>(HubPack_taskSubmit);
        m->registPack<JZHubPackTaskCancel>(HubPack_taskCancel);
        m->registPack<JZHubPackReset>(HubPack_reset);
        m->registPack<JZHubPackTaskEvent>(HubPack_taskEvent);
        m->registPack<JZHubPackTaskEnd>(HubPack_taskEnd);
        m->registPack<JZHubPackTaskInput>(HubPack_taskInput);
        m->registPack<JZHubPackTaskInputMiss>(HubPack_taskInputMiss);
        m->registPack<JZHubPackTaskInterrupt>(HubPack_taskInterrupt);
        m->registPack<JZHubPackFsReq>(HubPack_fsReq);
        m->registPack<JZHubPackFsRes>(HubPack_fsRes);
        m->registPack<JZHubPackGroupInfoReq>(HubPack_groupInfoReq);
        m->registPack<JZHubPackGroupInfoAck>(HubPack_groupInfoAck);
        m->registPack<JZHubPackNodeConfig>(HubPack_nodeConfig);
        m->registPack<JZHubPackLlmConfig>(HubPack_llmConfig);
        m->registPack<JZHubPackBotCallReq>(HubPack_botCallReq);
        m->registPack<JZHubPackBotCallAck>(HubPack_botCallAck);
        m->registPack<JZHubPackBotConfig>(HubPack_botConfig);
        m->registPack<JZHubPackWorkspace>(HubPack_workspace);
        m->registPack<JZHubPackWorkspaceFiles>(HubPack_workspaceFiles);
        m->registPack<JZHubPackSearchConfig>(HubPack_searchConfig);
        m->registPack<JZHubPackKnowledgeReq>(HubPack_knowledgeReq);
        m->registPack<JZHubPackKnowledgeAck>(HubPack_knowledgeAck);
        m->registPack<JZHubPackContextMiss>(HubPack_contextMiss);
        m->registPack<JZHubPackVerifyTaskReq>(HubPack_verifyTaskReq);
        m->registPack<JZHubPackVerifyTaskAck>(HubPack_verifyTaskAck);
        m->registPack<JZHubPackTaskStatusReq>(HubPack_taskStatusReq);
        m->registPack<JZHubPackTaskStatusAck>(HubPack_taskStatusAck);
        m->registPack<JZHubPackTaskCancelReq>(HubPack_taskCancelReq);
        m->registPack<JZHubPackTaskCancelAck>(HubPack_taskCancelAck);
        m->registPack<JZHubPackChatHistoryReq>(HubPack_chatHistoryReq);
        m->registPack<JZHubPackChatHistoryAck>(HubPack_chatHistoryAck);
    });
}
