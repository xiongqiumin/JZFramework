#ifndef JZ_ACCOUNT_POOL_H_
#define JZ_ACCOUNT_POOL_H_

#include <stdint.h>

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "JZResult.h"

// ---------------------------------------------------------------------------
// JZAccountPool —— 号池(LLM API 账号池)
//
// 使用循环只有两步:
//   1) borrow(botId, sessionKey, model) —— 按模型借一个号, 拿到端点 + token;
//   2) settle(账号代号, 本次消耗) —— 回填用量/冷却, 返回 true = 该换号了,
//      调用方再 borrow 一次; false = 可继续用。
//
// bot / cli 只写模型名, 不持有 token; 换号/停用/限额/能力(上下文/思考/图片)都在池里。
//
// 粘性: 同一会话(sessionKey = contextId, 没有则 botId)优先复用上次成功的号 ——
// 多轮对话落在同一个账号上才吃得到 prompt cache, 也不会因跨上游而行为漂移。
// 粘性只是"优先", 该号冷却/超额/在途超上限时自动溢出到别的号, 且不影响归属。
//
// 纯内存, 不做存储/读取; 号的注入由接入方调 setAccounts()。
// 账号 id 是进程内自增, **跨进程不稳定** —— 外部要持久化就存 name, 不要存 id。
// ---------------------------------------------------------------------------

// 一个账号声明它支持的一个模型: 名字 + 能力。端点/token 在账号上, 能力在模型上。
struct JZPoolModel
{
    std::string name;
    int contextWindow = 0;      // 必填正整数
    std::string thinking;       // auto / on / off; 空 = auto
    bool vision = false;        // 支持图片输入
    std::string body;           // 本模型专属请求体附加字段(JSON 对象文本), 可空
};

// 池里的一个号。quotaDaily/quotaMonthly 单位 = 元(与任务 billing.cost 同口径);
// <=0 表示不限。used* / 状态由 settle() 维护。
struct JZPoolAccount
{
    uint64_t id = 0;             // 0 则由池生成(仅进程内标识, 持久化请用 name)
    std::string name;            // 唯一代号(粘性/结算都用它)
    std::string provider;        // packy / deepseek / openai / custom, 仅标记
    std::string url;             // 完整的 chat/completions 端点
    std::string token;
    std::vector<JZPoolModel> models;  // 支持的模型 + 能力; 空 = 不限模型(能力取任务要求)
    std::string status;          // active / disabled / exhausted; 空 = active
    int priority = 100;          // 小值优先

    double quotaDaily = 0;
    double usedDaily = 0;
    double quotaMonthly = 0;
    double usedMonthly = 0;
    int64_t quotaDayStamp = 0;   // yyyyMMdd(本地时区), 跨天归零 usedDaily
    int64_t quotaMonthStamp = 0; // yyyyMM, 跨月归零 usedMonthly

    int64_t coolUntilMs = 0;
    int64_t lastUsedMs = 0;
    int totalRequests = 0;
    int failedRequests = 0;
    double totalCost = 0;
    std::string lastError;

    int64_t createdAt = 0;
    int64_t updatedAt = 0;
};

// 借到的号。accountName 就是 settle() 要传回去的代号。
struct JZAccountLease
{
    bool valid = false;
    uint64_t accountId = 0;
    std::string accountName;
    std::string botId;
    std::string sessionKey;
    std::string model;
    JZPoolModel modelInfo;       // 借到的号对这次模型的声明(上下文/思考/图片)
    int64_t borrowedAtMs = 0;
    std::string url;             // 端点 + token, 只对 server 内部可见
    std::string token;
    std::vector<std::string> candidates;  // 还有哪些号支持该模型(排障/换号提示用)
};

// 任务完成后回填的消耗。cost 单位 = 元; retryAfterSec 只有 429 有意义。
struct JZAccountUsage
{
    bool success = true;
    int statusCode = 0;          // HTTP 状态码, 0 = 未知
    int requests = 0;
    double cost = 0;
    int retryAfterSec = 0;
    std::string error;
};

class JZAccountPool
{
public:
    JZAccountPool();
    ~JZAccountPool();

    // 注入号源(初始化/换配置时调用一次)。按 name 合并运行态: 同名号保留 used*/冷却/状态,
    // 只更新配置字段 —— 否则改一次配置就把当日额度清零了。
    bool setAccounts(const std::vector<JZPoolAccount> &accounts, std::string &error);

    bool empty() const { return m_accounts.empty(); }
    // 号池快照(管理台用; 调用方自己决定 token 打不打码)
    std::vector<JZPoolAccount> snapshot() const;
    // 当前在途租约数(运维视图: 号名 -> 在途任务数; 没在途的不出现在表里)
    std::map<std::string, int> inflightSnapshot() const;

    // 某个模型是否有可用号(提交前校验用, 不动在途计数)
    bool hasModel(const std::string &model) const;
    // 模型能力: 取第一个声明了该模型的号
    bool modelInfo(const std::string &model, JZPoolModel &out) const;
    // 默认模型名: selected 优先, 否则第一个号的第一项
    std::string defaultModel() const;
    void setDefaultModel(const std::string &name);

    // 任务没真正发出去(超包/下发失败): 只退还租约, 不改号的状态(不是号的错)
    void release(const std::string &accountName);

    // 接口 1 —— 借: 候选 = active + 支持 model + 未冷却 + 未超额 + 在途 < maxInflight;
    // 排序 = 会话粘性优先 → priority 小 → 在途少 → 用量比例低 → 最久未用。
    JZAccountLease borrow(const std::string &botId, const std::string &sessionKey,
                          const std::string &model, int maxInflight, std::string &error);

    // 接口 2 —— 结算: JZResult 的 bool = 是否需要换号。
    //   Ok(true)  当前号失效/冷却/超额 → 调用方重新 borrow();
    //   Ok(false) 正常, 可继续用这个号;
    //   Error     号不存在(配置换掉了 / 名字写错了)。
    // 逾期或重复结算都容忍: 租约计数是"按号聚合"的, 只丢掉该号最老的一条租约 ——
    // 迟到/重复的 settle 仍然会回填成本与状态, 只是不再影响在途数。
    JZResult<bool> settle(const std::string &accountName, const JZAccountUsage &usage);

private:
    void rollover(JZPoolAccount &a, int64_t nowMs) const;
    static bool supportsModel(const JZPoolAccount &a, const std::string &model);
    static const JZPoolModel *findModel(const JZPoolAccount &a, const std::string &model);
    static double usageRatio(const JZPoolAccount &a);
    static bool exhausted(const JZPoolAccount &a);
    static uint64_t newId();

    // 租约表: accName -> 每次借出的时间戳(过期的直接丢掉, 防漏 settle 永久占在途)
    int inflightOf(const std::string &accName, int64_t nowMs);
    void dropLease(const std::string &accName, int64_t nowMs);

    mutable std::mutex m_mutex;
    std::vector<JZPoolAccount> m_accounts;
    std::map<std::string, std::vector<int64_t> > m_leases;
    std::map<std::string, std::string> m_sticky;  // sessionKey -> accName(上次成功的号)
    std::string m_defaultModel;
};

#endif // !JZ_ACCOUNT_POOL_H_
