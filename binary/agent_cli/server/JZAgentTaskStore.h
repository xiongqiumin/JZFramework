#ifndef JZ_AGENT_TASK_STORE_H_
#define JZ_AGENT_TASK_STORE_H_

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "JZJson.h"

class JZSqlDatabase;

// 任务历史记录: server 是 owner。
// 只有一套模型: A2A v1.0 Task。内部字段名也用状态词本身, 不再存 running/success 那套。
struct JZAgentTaskRecord
{
    std::string taskId, agentId, prompt, verifyCmd;
    std::string state;
    std::string error;
    std::string contextId;
    std::string project;
    // 验证模式(如 "llm" = 走 verify sub-agent; Goal 任务用它): 落 payload meta, 控制台据此识别 Goal 任务
    std::string verifyMode;
    // 实际使用的模型名: 提交时解析一次(任务 modelName > bot 固定模型 > server 默认),
    // 落进 payload JSON 的 metadata, 控制台/任务记录据此显示"这条跑的是哪个模型"。
    std::string modelName;
    // 这条任务实际借到的号(号池账号代号); 空 = 没走号池。只进 payload meta, 不单开库列。
    std::string accountName;
    std::string origin;
    std::string parentTaskId;
    // 关联的独立验证子任务 id(只进 payload meta, 不单开库列): 前端「验证中」据此跳转
    std::string verifyTaskId;
    // 验证子任务的**上下文** id: goal agent 跨轮保留历史, 同一个父任务的每轮评审都用
    // 同一个 ctx(换 ctx = 丢掉上一轮的评测依据)。只进 payload meta。
    std::string verifyContextId;
    std::string lastEventType;
    int rounds = 0, round = 0;
    long long startMs = 0, endMs = 0, statusMs = 0;
    // 用户最后一次发请求的时间(创建/接着说): 控制台任务列表排序只看它,
    // 不受 reply/thinking/tool 等回复事件刷新影响; 随 payload meta 持久化。
    int64_t lastUserMs = 0;
    int eventSeq = 0;
    std::string submitterId;   // 发起请求的用户(群聊=@bot 的人); 其它来源可能为空
    Json::Value usage;
    Json::Value usageTurn;
    Json::Value billing;       // 任务完成时算一次: {prompt,cached,completion,cost,factor,requests}
    std::vector<std::string> events;
    std::string openKind;
    std::string openText;
    long long openAt = 0;
    std::vector<std::string> artifacts;
    std::vector<std::string> history;

    // SQLite: 启动时只载摘要 + payloadJson; 详情按需从 payloadJson 解析一次。
    mutable bool detailLoaded = true;
    std::string payloadJson;
};

class JZAgentTaskStore
{
public:
    using PayloadBuilder = std::function<std::string(JZAgentTaskRecord &)>;

    explicit JZAgentTaskStore(const std::string &dataDir);
    ~JZAgentTaskStore();

    // 改数据目录(必须在 open() 之前): 配置里的 dataDir 是 init() 时才知道的,
    // 而成员对象的构造发生在读配置之前。
    void setDataDir(const std::string &dataDir);

    bool open(std::string *error = nullptr);
    void close();
    bool isOpen() const { return m_db != nullptr; }
    const std::string &dbFile() const { return m_dbFile; }

    void setPayloadBuilder(PayloadBuilder builder) { m_payloadBuilder = std::move(builder); }

    bool load(std::vector<JZAgentTaskRecord> &records, std::string *error = nullptr) const;
    void ensureDetail(JZAgentTaskRecord &r) const;
    void upsert(JZAgentTaskRecord &r);
    void prune(const std::set<std::string> &liveIds);
    // 某用户从 sinceMs 起提交过多少条指定来源的任务(群聊配额按 origin='chat' 计)
    int countSubmits(const std::string &userId, const std::string &origin,
                     long long sinceMs) const;
    // 轻量计费行: 只取 taskId/agentId/state/contextId/origin/startMs/submitterId/billing,
    // 不读 payload_json(计费统计不需要详情, 全量 load() 太重)
    bool loadBillingRows(std::vector<JZAgentTaskRecord> &out) const;

private:
    JZSqlDatabase *m_db = nullptr;
    std::string m_dataDir;
    std::string m_dbFile;
    PayloadBuilder m_payloadBuilder;
};

#endif // JZ_AGENT_TASK_STORE_H_
