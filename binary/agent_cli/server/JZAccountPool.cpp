#include "JZAccountPool.h"

#include "JZDateTime.h"

#include <atomic>
#include <set>

using namespace std;

namespace {

// 一条租约最多占多久: 调用方漏 settle(cli 崩了/任务被杀)时自动回收,
// 否则那个号会永远带着 +1 的在途数被"在途最少"排序冷落。
const int64_t kLeaseTtlMs = 6LL * 3600 * 1000;

bool validateAccount(const JZPoolAccount &a, string &error)
{
    if (a.name.empty())
    {
        error = "号名不能为空";
        return false;
    }
    if (a.url.empty())
    {
        error = "号 " + a.name + " 没有配端点(url)";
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
    for (size_t i = 0; i < a.models.size(); ++i)
    {
        if (a.models[i].name.empty())
        {
            error = "号 " + a.name + " 的模型名不能为空";
            return false;
        }
        if (a.models[i].contextWindow <= 0)
        {
            error = "号 " + a.name + " 的模型 " + a.models[i].name + " 缺 contextWindow";
            return false;
        }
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
    return findModel(a, model) != nullptr;
}

const JZPoolModel *JZAccountPool::findModel(const JZPoolAccount &a, const string &model)
{
    for (size_t i = 0; i < a.models.size(); ++i)
        if (a.models[i].name == model)
            return &a.models[i];
    return nullptr;
}

// 日/月两个额度都得看: 只算日的话"日额度大、月额度小"的号会被一直优先借,
// 直到月额度被直接击穿。
double JZAccountPool::usageRatio(const JZPoolAccount &a)
{
    double r = 0;
    if (a.quotaDaily > 0)
        r = a.usedDaily / a.quotaDaily;
    if (a.quotaMonthly > 0 && a.usedMonthly / a.quotaMonthly > r)
        r = a.usedMonthly / a.quotaMonthly;
    return r;
}

bool JZAccountPool::exhausted(const JZPoolAccount &a)
{
    return (a.quotaDaily > 0 && a.usedDaily >= a.quotaDaily) ||
           (a.quotaMonthly > 0 && a.usedMonthly >= a.quotaMonthly);
}

void JZAccountPool::rollover(JZPoolAccount &a, int64_t nowMs) const
{
    JZDateTime now = JZDateTime::fromMSecsSinceEpoch(nowMs);
    const int64_t day = now.year() * 10000 + now.month() * 100 + now.day();
    const int64_t month = now.year() * 100 + now.month();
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
    // "超额"是当前额度用完, 不是永久失效: 跨天/跨月回血后必须自动复活,
    // 否则这个号从第二天起永远借不到(before: status 停在 exhausted)。
    if (a.status == "exhausted" && !exhausted(a))
        a.status = "active";
}

uint64_t JZAccountPool::newId()
{
    static atomic<uint64_t> seq(0);
    return ++seq;
}

int JZAccountPool::inflightOf(const string &accName, int64_t nowMs)
{
    map<string, vector<int64_t> >::iterator it = m_leases.find(accName);
    if (it == m_leases.end())
        return 0;
    vector<int64_t> &v = it->second;
    size_t keep = 0;
    for (size_t i = 0; i < v.size(); ++i)
        if (nowMs - v[i] < kLeaseTtlMs)
            v[keep++] = v[i];
    v.resize(keep);
    if (v.empty())
    {
        m_leases.erase(it);
        return 0;
    }
    return (int)v.size();
}

void JZAccountPool::dropLease(const string &accName, int64_t nowMs)
{
    map<string, vector<int64_t> >::iterator it = m_leases.find(accName);
    if (it == m_leases.end())
        return;
    vector<int64_t> &v = it->second;
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (nowMs - v[i] < kLeaseTtlMs)
        {
            v.erase(v.begin() + (int32_t)i);
            break;
        }
    }
    if (v.empty())
        m_leases.erase(it);
}

bool JZAccountPool::setAccounts(const vector<JZPoolAccount> &accounts, string &error)
{
    lock_guard<mutex> lock(m_mutex);
    const int64_t now = JZDateTime::currentMSecsSinceEpoch();

    // 先整体校验, 全过再替换(不能改到一半)
    vector<JZPoolAccount> in;
    in.reserve(accounts.size());
    set<string> seen;
    for (size_t i = 0; i < accounts.size(); ++i)
    {
        if (!validateAccount(accounts[i], error))
            return false;
        if (!seen.insert(accounts[i].name).second)
        {
            error = "号名重复: " + accounts[i].name;
            return false;
        }
    }

    for (size_t i = 0; i < accounts.size(); ++i)
    {
        JZPoolAccount a = accounts[i];
        // 按 name 合并运行态: 改配置不该把当天的用量/冷却/停用状态抹掉
        for (size_t k = 0; k < m_accounts.size(); ++k)
        {
            if (m_accounts[k].name != a.name)
                continue;
            const JZPoolAccount &old = m_accounts[k];
            a.id = old.id ? old.id : (a.id ? a.id : newId());
            a.usedDaily = old.usedDaily;
            a.usedMonthly = old.usedMonthly;
            a.quotaDayStamp = old.quotaDayStamp;
            a.quotaMonthStamp = old.quotaMonthStamp;
            a.coolUntilMs = old.coolUntilMs;
            a.lastUsedMs = old.lastUsedMs;
            a.totalRequests = old.totalRequests;
            a.failedRequests = old.failedRequests;
            a.totalCost = old.totalCost;
            a.lastError = old.lastError;
            if (a.status.empty() || a.status == "active")
                a.status = old.status.empty() ? "active" : old.status;   // 保留 exhausted/disabled
            a.createdAt = old.createdAt ? old.createdAt : now;
            break;
        }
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

    m_accounts.swap(in);

    // 粘性与租约: 号被删了就把指向它的记录清掉
    set<string> alive;
    for (size_t i = 0; i < m_accounts.size(); ++i)
        alive.insert(m_accounts[i].name);
    for (map<string, string>::iterator it = m_sticky.begin(); it != m_sticky.end(); )
    {
        if (alive.find(it->second) == alive.end())
            it = m_sticky.erase(it);
        else
            ++it;
    }
    for (map<string, vector<int64_t> >::iterator it = m_leases.begin(); it != m_leases.end(); )
    {
        if (alive.find(it->first) == alive.end())
            it = m_leases.erase(it);
        else
            ++it;
    }

    // 默认模型: 第一台号的第一个模型(由接入方按 config 的 selected 传进来会更准)
    m_defaultModel.clear();
    if (!m_accounts.empty() && !m_accounts[0].models.empty())
        m_defaultModel = m_accounts[0].models[0].name;
    return true;
}

vector<JZPoolAccount> JZAccountPool::snapshot() const
{
    lock_guard<mutex> lock(m_mutex);
    return m_accounts;
}

map<string, int> JZAccountPool::inflightSnapshot() const
{
    lock_guard<mutex> lock(m_mutex);
    const int64_t now = JZDateTime::currentMSecsSinceEpoch();
    map<string, int> out;
    for (map<string, vector<int64_t> >::const_iterator it = m_leases.begin(); it != m_leases.end(); ++it)
    {
        int n = 0;
        for (size_t i = 0; i < it->second.size(); ++i)
            if (now - it->second[i] < kLeaseTtlMs)
                ++n;   // 过期租约(漏 settle)不算在途
        if (n > 0)
            out[it->first] = n;
    }
    return out;
}

bool JZAccountPool::hasModel(const string &model) const
{
    lock_guard<mutex> lock(m_mutex);
    for (size_t i = 0; i < m_accounts.size(); ++i)
        if (supportsModel(m_accounts[i], model))
            return true;
    return false;
}

bool JZAccountPool::modelInfo(const string &model, JZPoolModel &out) const
{
    lock_guard<mutex> lock(m_mutex);
    for (size_t i = 0; i < m_accounts.size(); ++i)
    {
        const JZPoolModel *m = findModel(m_accounts[i], model);
        if (m)
        {
            out = *m;
            return true;
        }
    }
    return false;
}

string JZAccountPool::defaultModel() const
{
    lock_guard<mutex> lock(m_mutex);
    return m_defaultModel;
}

void JZAccountPool::setDefaultModel(const string &name)
{
    lock_guard<mutex> lock(m_mutex);
    m_defaultModel = name;
}

void JZAccountPool::release(const string &accountName)
{
    lock_guard<mutex> lock(m_mutex);
    dropLease(accountName, JZDateTime::currentMSecsSinceEpoch());
}

// ---------------------------------------------------------------------------
// 接口 1 —— 借
// ---------------------------------------------------------------------------

JZAccountLease JZAccountPool::borrow(const string &botId, const string &sessionKey,
                                     const string &model, int maxInflight, string &error)
{
    lock_guard<mutex> lock(m_mutex);
    const int64_t now = JZDateTime::currentMSecsSinceEpoch();
    if (maxInflight <= 0)
        maxInflight = 4;

    // 会话粘性: 上一轮用的号还能用就继续用它(缓存/行为一致); 只是"优先", 不硬绑。
    string stickyName;
    size_t stickyIdx = m_accounts.size();
    bool stickyHardUnusable = false;
    if (!sessionKey.empty())
    {
        map<string, string>::const_iterator it = m_sticky.find(sessionKey);
        if (it != m_sticky.end())
        {
            stickyName = it->second;
            for (size_t i = 0; i < m_accounts.size(); ++i)
                if (m_accounts[i].name == stickyName)
                {
                    stickyIdx = i;
                    break;
                }
            if (stickyIdx == m_accounts.size())
                stickyHardUnusable = true;   // 号被删了
        }
    }
    if (stickyIdx != m_accounts.size())
    {
        JZPoolAccount &a = m_accounts[stickyIdx];
        rollover(a, now);
        stickyHardUnusable = (a.status != "active" || a.coolUntilMs > now || exhausted(a) ||
                              !supportsModel(a, model));
    }

    size_t best = m_accounts.size();
    vector<pair<double, double> > bestKey;
    int cooling = 0, exhaustedCnt = 0, disabled = 0;
    int64_t soonestCoolMs = 0;
    vector<string> candidates;

    for (size_t i = 0; i < m_accounts.size(); ++i)
    {
        JZPoolAccount &a = m_accounts[i];
        rollover(a, now);
        if (!supportsModel(a, model))
            continue;
        if (candidates.size() < 8)
            candidates.push_back(a.name);

        if (a.status == "disabled")
        {
            ++disabled;
            continue;
        }
        if (a.status == "exhausted" || exhausted(a))
        {
            ++exhaustedCnt;
            continue;
        }
        if (a.coolUntilMs > now)
        {
            ++cooling;
            const int64_t left = a.coolUntilMs - now;
            if (soonestCoolMs == 0 || left < soonestCoolMs)
                soonestCoolMs = left;
            continue;
        }
        const int inflight = inflightOf(a.name, now);

        // 粘住的号只要没挤爆就直接用(并发溢出交给别的号, 但不改归属)
        if ((int)stickyIdx == (int)i && inflight < maxInflight)
        {
            best = i;
            bestKey.clear();
            break;
        }
        if (inflight >= maxInflight)
            continue;   // 并发溢出: 这次不选它, 也不影响会话粘性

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
        error = "号池里没有可用的号: " +
                (model.empty() ? string("(不限模型)") : ("model=" + model));
        if (cooling > 0 && soonestCoolMs > 0)
            error += " —— " + std::to_string(cooling) + " 个冷却中, 最快 " +
                     std::to_string((soonestCoolMs + 999) / 1000) + "s 后恢复";
        if (exhaustedCnt > 0)
            error += " —— " + std::to_string(exhaustedCnt) + " 个额度已用尽";
        if (disabled > 0)
            error += " —— " + std::to_string(disabled) + " 个已停用";
        return JZAccountLease();
    }

    JZPoolAccount &acc = m_accounts[best];
    m_leases[acc.name].push_back(now);

    // 会话归属: 只在"原号彻底不能用了"或"第一次见这个会话"时改写;
    // 并发出了一口气时选到别的号, 归属仍留在原号上(下一轮还能回去吃缓存)。
    if (!sessionKey.empty() && (m_sticky.find(sessionKey) == m_sticky.end() || stickyHardUnusable))
        m_sticky[sessionKey] = acc.name;

    JZAccountLease lease;
    lease.valid = true;
    lease.accountId = acc.id;
    lease.accountName = acc.name;
    lease.botId = botId;
    lease.sessionKey = sessionKey;
    lease.model = model;
    if (const JZPoolModel *mi = findModel(acc, model))
        lease.modelInfo = *mi;
    lease.borrowedAtMs = now;
    lease.url = acc.url;
    lease.token = acc.token;
    lease.candidates = candidates;
    return lease;
}

// ---------------------------------------------------------------------------
// 接口 2 —— 结算: 回填消耗 + 决定要不要换号
// ---------------------------------------------------------------------------

JZResult<bool> JZAccountPool::settle(const string &accountName, const JZAccountUsage &usage)
{
    lock_guard<mutex> lock(m_mutex);
    JZPoolAccount *a = nullptr;
    for (size_t i = 0; i < m_accounts.size(); ++i)
    {
        if (m_accounts[i].name == accountName)
        {
            a = &m_accounts[i];
            break;
        }
    }
    if (!a)
        return JZResult<bool>::Error("结算失败: 号不存在: " + accountName);

    const int64_t now = JZDateTime::currentMSecsSinceEpoch();
    dropLease(accountName, now);
    rollover(*a, now);
    a->lastUsedMs = now;
    a->totalRequests += usage.requests > 0 ? usage.requests : 1;   // 失败也要计数

    bool needNewAccount = false;
    if (usage.success)
    {
        a->usedDaily += usage.cost;
        a->usedMonthly += usage.cost;
        a->totalCost += usage.cost;
        a->lastError.clear();
        if (exhausted(*a))
        {
            a->status = "exhausted";
            // 会话粘性指向的号用尽了: 清掉, 让下次 borrow 重新选(否则永远粘死)
            for (map<string, string>::iterator it = m_sticky.begin(); it != m_sticky.end(); )
            {
                if (it->second == accountName)
                    it = m_sticky.erase(it);
                else
                    ++it;
            }
            needNewAccount = true;
        }
    }
    else
    {
        ++a->failedRequests;
        a->lastError = usage.error.empty() ? "调用失败" : usage.error;
        if (usage.statusCode == 401 || usage.statusCode == 403)
            a->status = "disabled"; // 凭据失效: 不自动恢复, 要换 token
        else
        {
            int sec = usage.statusCode == 429 ? usage.retryAfterSec : 0;
            if (sec <= 0)
                sec = usage.statusCode == 429 ? 60 : 30;
            a->coolUntilMs = now + (int64_t)sec * 1000;
        }
        for (map<string, string>::iterator it = m_sticky.begin(); it != m_sticky.end(); )
        {
            if (it->second == accountName)
                it = m_sticky.erase(it);   // 用过的号坏了: 会话下次重选
            else
                ++it;
        }
        needNewAccount = true; // 失败/冷却中的号, 下一轮必须重新借
    }
    a->updatedAt = now;
    return JZResult<bool>::Ok(needNewAccount);
}
