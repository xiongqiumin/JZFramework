// JZVerifySubAgent.cpp —— 进程内验证 agent(内部 JZAgent, 按提示词产出评测结论)
#include "JZVerifySubAgent.h"

#include "json/json.h"

namespace {

// 用户没给提示词时的默认评测契约。要点: 只输出 JSON + passed/reason/advice 三个字段,
// advice 是"给执行者的下一步改进建议" —— 这是脚本判据给不了的东西。
const char *kDefaultVerifyPrompt =
    "你是任务验收评审。根据下面的【运行信息】【任务要求】和【执行结果】, 判断任务是否完成。\n"
    "只输出一个 JSON 对象, 不要输出任何其他文字:\n"
    "{\"passed\":<true|false>,\"reason\":\"<判定理由, 引用执行结果里的证据>\","
    "\"advice\":\"<未通过时给执行者的具体改进建议; 通过时为空字符串>\"}\n"
    "passed=true 只在你确信任务已完成时给出; 拿不准就判 false 并说明缺什么。";

// 评审拿到与主 agent 相同的工具和工作区时: 允许自行核验, 但只做验收不替主 agent 改产物。
const char *kDefaultVerifyToolPrompt =
    "你是任务验收评审。根据下面的【运行信息】【任务要求】和【执行结果】, 判断任务是否完成。\n"
    "你可以使用与执行者相同的工具、在同一个工作区里核验: 不要只相信回复文字,"
    "应按需读取文件或运行只读检查/测试来确认声明属实。\n"
    "你只做验收, 不要替执行者修改工作区产物; 检查结束后只输出一个 JSON 对象, 不要输出任何其他文字:\n"
    "{\"passed\":<true|false>,\"reason\":\"<判定理由, 引用你实际核验到的证据>\","
    "\"advice\":\"<未通过时给执行者的具体改进建议; 通过时为空字符串>\"}\n"
    "passed=true 只在你确信任务已完成时给出; 拿不准就判 false 并说明缺什么。";

std::string buildSystemPrompt(const std::string &userPrompt, bool hasTools)
{
    if (userPrompt.empty())
        return hasTools ? kDefaultVerifyToolPrompt : kDefaultVerifyPrompt;
    return userPrompt;   // 用户给了就用用户的(契约由提示词自己负责写清)
}

} // namespace

JZVerifySubAgent::JZVerifySubAgent(JZObject *parent)
    : JZObject(parent)
{
}

JZVerifySubAgent::~JZVerifySubAgent()
{
    abort();
}

void JZVerifySubAgent::abort()
{
    m_busy = false;
    Done cb = m_done;
    m_done = Done();
    if (m_agent)
    {
        // stop() 会触发 sigError/sigFinished; 先摘掉 done, finish() 里看到 m_done 空就不会回调。
        m_agent->stop(JZAgent::CustomError, "verify_abort");
        m_agent->deleteLater();
        m_agent = nullptr;
    }
    (void)cb;   // 故意不回调: 取消/重置时调用方不期待结果
}

bool JZVerifySubAgent::prepare(const JZAgentConfig &cfg, std::string &error)
{
    error.clear();
    if (m_busy)
    {
        error = "正忙";
        return false;
    }
    if (m_agent)
    {
        error = "已准备好";
        return false;
    }
    if (cfg.modelUrl.empty() || cfg.modelName.empty())
    {
        error = "模型配置为空";
        return false;
    }
    JZAgent *a = new JZAgent(this);
    if (!a->init(cfg))
    {
        a->deleteLater();
        error = "JZAgent init 失败";
        return false;
    }
    m_agent = a;
    return true;
}

bool JZVerifySubAgent::evaluate(const std::string &prompt, const std::string &evidence,
                                const JZAgentConfig &cfg, Done done)
{
    if (m_busy || cfg.modelUrl.empty() || cfg.modelName.empty() || evidence.empty())
        return false;

    if (!m_agent)
    {
        std::string prepErr;
        if (!prepare(cfg, prepErr))
        {
            Done cb = done;
            if (cb)
                cb(false, JZVerifyResult(), "JZVerifySubAgent: " + prepErr);
            return true;
        }
    }

    m_busy = true;
    m_done = done;
    m_reply.clear();

    m_agent->setSystemPrompt(buildSystemPrompt(prompt, !m_agent->toolNames().empty()));

    connect(&m_agent->sigReply, this, [this](const std::string &t) { m_reply += t; });
    connect(&m_agent->sigFinished, this, [this]() { finish(std::string()); });
    connect(&m_agent->sigError, this, [this](const std::string &e) { finish(e); });

    m_agent->request(evidence);
    return true;
}

JZVerifyResult JZVerifySubAgent::parseResult(const std::string &reply)
{
    JZVerifyResult out;
    out.raw = reply;
    // 评审可能经过多轮工具调用, 回复里夹带过程说明; 从后往前找能解析成对象且带 passed 的 JSON。
    const size_t lastBrace = reply.rfind('}');
    if (lastBrace == std::string::npos)
        return out;
    size_t b = lastBrace;
    while (b != std::string::npos)
    {
        size_t a = reply.rfind('{', b);
        while (a != std::string::npos)
        {
            Json::Value j;
            Json::Reader reader;
            if (reader.parse(reply.substr(a, b - a + 1), j) && j.isObject() && j.isMember("passed"))
            {
                if (j["passed"].isBool())
                    out.passed = j["passed"].asBool();
                else if (j["passed"].isString())
                {
                    std::string s = j["passed"].asString();
                    out.passed = (s == "true" || s == "1" || s == "yes");
                }
                if (j["reason"].isString())
                    out.reason = j["reason"].asString();
                if (j["advice"].isString())
                    out.advice = j["advice"].asString();
                return out;
            }
            if (a == 0)
                break;
            a = reply.rfind('{', a - 1);
        }
        if (b == 0)
            break;
        b = reply.rfind('}', b - 1);
    }
    return out;
}

void JZVerifySubAgent::finish(const std::string &err)
{
    JZVerifyResult result = parseResult(m_reply);
    // 没解析出 JSON 就算失败(判据必须明确), 别把"模型说了句我完成了"当成 passed。
    bool ok = err.empty() && !result.raw.empty()
        && (result.raw.find("\"passed\"") != std::string::npos);
    std::string failErr = err;
    if (ok && result.reason.empty() && result.advice.empty() && !result.passed)
        failErr = "verify agent 返回缺少 reason/advice";

    Done cb = m_done;
    m_done = Done();
    m_busy = false;
    if (m_agent)
    {
        m_agent->deleteLater();
        m_agent = nullptr;
    }
    if (cb)
        cb(ok && failErr.empty(), result, failErr);
}
