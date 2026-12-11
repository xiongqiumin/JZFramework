#ifndef JZ_ACCOUNT_POOL_H_
#define JZ_ACCOUNT_POOL_H_

#include <stdint.h>

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "JZResult.h"

// ---------------------------------------------------------------------------
// JZAccountPool —— 号池(LLM API 账号池), 极简版
//
// 使用循环只有两步:
//   1) borrow()         —— 按模型借一个号, 拿到 acc_id + 凭据;
//   2) settle(acc_id, 本次消耗) —— 策略更新号状态, 返回 true = 该换号了,
//                                  调用方再 borrow 一次; false = 可继续用。
//
// bot 只声明模型名, 不持有 token; 换号/停用/限额都在池里, 不改 bot 配置。
// 纯内存, 不做任何存储/读取; 号的注入由接入方调 setAccounts()。
//
// ⚠ 尚未接入 server 的 CMake / HTTP 路由 / bot 派活链路, 只先把概念落代码。
// ---------------------------------------------------------------------------

// 池里的一个号。quotaDaily/quotaMonthly 单位 = 元(与任务 billing.cost 同口径);
// <=0 表示不限。used* / 状态由 settle() 维护。
struct JZPoolAccount
{
    uint64_t id = 0;             // 0 则由池生成
    std::string name;
    std::string provider;        // packy / deepseek / openai / custom, 仅标记
    std::string url;             // 空 = 沿用 cli 的 llm.models[].url
    std::string token;
    std::vector<std::string> models;  // 支持的模型名; 空 = 不限模型
    std::string status;          // active / disabled / exhausted; 空 = active
    int priority = 100;          // 小值优先

    double quotaDaily = 0;
    double usedDaily = 0;
    double quotaMonthly = 0;
    double usedMonthly = 0;
    long long quotaDayStamp = 0; // yyyyMMdd(本地时区), 跨天归零 usedDaily
    long long quotaMonthStamp = 0; // yyyyMM, 跨月归零 usedMonthly

    long long coolUntilMs = 0;
    long long lastUsedMs = 0;
    int totalRequests = 0;
    double totalCost = 0;
    std::string lastError;

    long long createdAt = 0;
    long long updatedAt = 0;
};

// 借到的号。accountId 就是 settle() 要传回去的 acc_id。
struct JZAccountLease
{
    bool valid = false;
    uint64_t accountId = 0;
    std::string botId;
    std::string model;
    long long borrowedAtMs = 0;
    JZPoolAccount account;       // 含 token, 只对 server 内部可见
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

    // 注入号源(初始化/换配置时调用一次; 会重置池内状态与在途计数)。
    bool setAccounts(const std::vector<JZPoolAccount> &accounts, std::string &error);

    // 接口 1 —— 借: 候选 = active + 支持 model + 未冷却 + 未超额;
    // 排序 = priority 小 → 在途少 → 用量比例低 → 最久未用。
    JZAccountLease borrow(const std::string &botId, const std::string &model,
                          std::string &error);

    // 接口 2 —— 结算: JZResult 的 bool = 是否需要换号。
    //   Ok(true)  当前号失效/冷却/超额 → 调用方重新 borrow();
    //   Ok(false) 正常, 可继续用这个号;
    //   Error     号不存在 / 该号没有在途任务(重复结算)。
    JZResult<bool> settle(uint64_t accId, const JZAccountUsage &usage);

private:
    void rollover(JZPoolAccount &a, long long nowMs) const;
    static bool supportsModel(const JZPoolAccount &a, const std::string &model);
    static double usageRatio(const JZPoolAccount &a);
    static bool exhausted(const JZPoolAccount &a);
    static uint64_t newId();

    mutable std::mutex m_mutex;
    std::vector<JZPoolAccount> m_accounts;
    std::map<uint64_t, int> m_inflight; // acc_id -> 已借未结算的任务数
};

#endif // !JZ_ACCOUNT_POOL_H_
