#include "JZAccountPool.h"

#include "JZDateTime.h"

#include <atomic>

using namespace std;

namespace {

bool validateAccount(const JZPoolAccount &a, string &error)
{
    if (a.name.empty())
    {
        error = "号名不能为空";
        return false;
    }
    if (a.priority < 0 || a.priority > 1000000)
    {
        error = "优先级必须在 0..1000000 之间";
        return false;
    }
    if (a.quotaDaily < 0 || a.quotaMonthly < 0)
    {
        error = "额度不能为负数";
        return false;
    }
    if (!a.status.empty() && a.status != "active" &&
        a.status != "disabled" && a.status != "exhausted")
    {
        error = "号状态只能是 active / disabled / exhausted";
        return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------

JZAccountPool::JZAccountPool()
{
}

JZAccountPool::~JZAccountPool()
{
}

bool JZAccountPool::supportsModel(const JZPoolAccount &a, const string &model)
{
    if (a.models.empty() || model.empty())
        return true;
    for (size_t i = 0; i < a.models.size(); ++i)
        if (a.models[i] == model)
            return true;
    return false;
}

double JZAccountPool::usageRatio(const JZPoolAccount &a)
{
    if (a.quotaDaily > 0)
        return a.usedDaily / a.quotaDaily;
    if (a.quotaMonthly > 0)
        return a.usedMonthly / a.quotaMonthly;
    return 0;
}

bool JZAccountPool::exhausted(const JZPoolAccount &a)
{
    return (a.quotaDaily > 0 && a.usedDaily >= a.quotaDaily) ||
           (a.quotaMonthly > 0 && a.usedMonthly >= a.quotaMonthly);
}

void JZAccountPool::rollover(JZPoolAccount &a, long long nowMs) const
{
    JZDateTime now = JZDateTime::fromMSecsSinceEpoch(nowMs);
    const long long day = now.year() * 10000 + now.month() * 100 + now.day();
    const long long month = now.year() * 100 + now.month();
    if (a.quotaDayStamp != day)
    {
        a.quotaDayStamp = day;
        a.usedDaily = 0;
    }
    if (a.quotaMonthStamp != month)
    {
        a.quotaMonthStamp = month;
        a.usedMonthly = 0;
    }
}

uint64_t JZAccountPool::newId()
{
    static atomic<uint64_t> seq(0);
    return ++seq;
}

bool JZAccountPool::setAccounts(const vector<JZPoolAccount> &accounts, string &error)
{
    lock_guard<mutex> lock(m_mutex);
    const long long now = JZDateTime::currentMSecsSinceEpoch();
    vector<JZPoolAccount> in;
    in.reserve(accounts.size());
    for (size_t i = 0; i < accounts.size(); ++i)
    {
        if (!validateAccount(accounts[i], error))
            return false;
        JZPoolAccount a = accounts[i];
        if (a.id == 0)
            a.id = newId();
        if (a.status.empty())
            a.status = "active";
        if (a.createdAt == 0)
            a.createdAt = now;
        a.updatedAt = now;
        rollover(a, now);
        in.push_back(a);
    }
    m_accounts = in;
    m_inflight.clear();
    return true;
}

// ---------------------------------------------------------------------------
// 接口 1 —— 借
// ---------------------------------------------------------------------------

JZAccountLease JZAccountPool::borrow(const string &botId, const string &model, string &error)
{
    lock_guard<mutex> lock(m_mutex);
    const long long now = JZDateTime::currentMSecsSinceEpoch();
    size_t best = m_accounts.size();
    vector<pair<double, double> > bestKey; // (优先级/在途数, 用量比例/最近使用) 越小越优先
    for (size_t i = 0; i < m_accounts.size(); ++i)
    {
        JZPoolAccount &a = m_accounts[i];
        rollover(a, now);
        if (a.status != "active" || a.coolUntilMs > now || exhausted(a) ||
            !supportsModel(a, model))
            continue;

        int inflight = 0;
        map<uint64_t, int>::const_iterator it = m_inflight.find(a.id);
        if (it != m_inflight.end())
            inflight = it->second;
        vector<pair<double, double> > key;
        key.push_back(make_pair((double)a.priority, (double)inflight));
        key.push_back(make_pair(usageRatio(a), (double)a.lastUsedMs));
        if (best == m_accounts.size() || key < bestKey)
        {
            best = i;
            bestKey = key;
        }
    }
    if (best == m_accounts.size())
    {
        error = "号池里没有支持该模型且可用的号: " + (model.empty() ? string("(不限)") : model);
        return JZAccountLease();
    }

    JZAccountLease lease;
    lease.valid = true;
    lease.accountId = m_accounts[best].id;
    lease.botId = botId;
    lease.model = model;
    lease.borrowedAtMs = now;
    lease.account = m_accounts[best]; // 带 token, 供内部下发
    ++m_inflight[lease.accountId];
    return lease;
}

// ---------------------------------------------------------------------------
// 接口 2 —— 结算: 回填消耗 + 决定要不要换号
// ---------------------------------------------------------------------------

JZResult<bool> JZAccountPool::settle(uint64_t accId, const JZAccountUsage &usage)
{
    lock_guard<mutex> lock(m_mutex);
    JZPoolAccount *a = nullptr;
    for (size_t i = 0; i < m_accounts.size(); ++i)
    {
        if (m_accounts[i].id == accId)
        {
            a = &m_accounts[i];
            break;
        }
    }
    if (!a)
        return JZResult<bool>::Error("结算失败: 号不存在: " + std::to_string(accId));

    map<uint64_t, int>::iterator ticket = m_inflight.find(accId);
    if (ticket == m_inflight.end() || ticket->second <= 0)
        return JZResult<bool>::Error("结算失败: 该号没有在途任务: " + std::to_string(accId));
    if (--ticket->second == 0)
        m_inflight.erase(ticket);

    const long long now = JZDateTime::currentMSecsSinceEpoch();
    rollover(*a, now);
    a->lastUsedMs = now;
    bool needNewAccount = false;
    if (usage.success)
    {
        a->usedDaily += usage.cost;
        a->usedMonthly += usage.cost;
        a->totalCost += usage.cost;
        a->totalRequests += usage.requests > 0 ? usage.requests : 1;
        a->lastError.clear();
        if (exhausted(*a))
        {
            a->status = "exhausted";
            needNewAccount = true;
        }
    }
    else
    {
        a->lastError = usage.error.empty() ? "调用失败" : usage.error;
        if (usage.statusCode == 401 || usage.statusCode == 403)
        {
            a->status = "disabled"; // 凭据失效: 不自动恢复, 要换 token
        }
        else
        {
            int sec = usage.statusCode == 429 ? usage.retryAfterSec : 0;
            if (sec <= 0)
                sec = usage.statusCode == 429 ? 60 : 30;
            a->coolUntilMs = now + (long long)sec * 1000;
        }
        needNewAccount = true; // 失败/冷却中的号, 下一轮必须重新借
    }
    a->updatedAt = now;
    return JZResult<bool>::Ok(needNewAccount);
}
