// JZSubAgentTool.cpp —— 子代理工具的实现
#include "JZSubAgentTool.h"

#include "JZDebug.h"
#include "JZObject.h"
#include "json/json.h"

namespace {

// 副手的契约(**固定这一条**, 调用方改不了): 把材料整理成一段给主 agent 看的结论。
// 要点与 JZGoalAgent 的内置契约同源(只输出结论、不过程复述), 但用途更宽 ——
// 副手可能被派去查状态/读日志/核验声明, 所以不写死字段名。
// ⚠ 这段**不含人设**(人设是调用方在 setupHandler 里 setSystemPrompt 给的), 也不含工具说明
//   (工具能力跟着各自的工具描述走, 见 JZAgentCliTask 的 appendToolNote 同一套分工)。
const char *kDefaultPrompt =
    "你是一个副手(sub-agent): 主 agent 把一件**具体的事**交给你, 你做完只回结论。\n"
    "  - 只输出主 agent 要的那部分结论, 不要复述过程、不要写“我接下来要…”;\n"
    "  - 结论里带上你**实际看到**的证据(文件路径/命令输出/数字), 别只给判断;\n"
    "  - 拿不准就说拿不准, 并说明缺什么; 不要为了给出结论而猜;\n"
    "  - 主 agent 只看得到你这一段文本, 看不到你的工具调用与中间输出。\n";

// 工具描述里那段"副手是怎么工作的"(给主 agent 看的, 与副手自己的契约是两回事):
// 主 agent 必须知道"调了它只拿到一段结论", 否则它会以为能拿到中间过程而反复追问。
const char *kToolDescription =
    "把一个**具体的事**交给副手(sub-agent)去查/核验, 你只拿到**一段结论文本**。\n"
    "适合“需要跑好几条命令才知道”的事(后台任务状态、日志末尾、目录里有什么、"
    "某个声明是否属实)—— 那些中间输出不该进你的上下文。\n"
    "  - 把要查的事**一次说清**(查什么、在哪、判断标准), 它不会反问你;\n"
    "  - 一件事不要反复调用(每次调用都是一次完整的副手会话);\n"
    "  - 它只查/只读: 要**动手改**东西时用自己的工具;\n"
    "  - 一条命令就能办完的事(如 ls 一个目录)直接自己跑, 不必绕副手。";

} // namespace

JZSubAgentTool::JZSubAgentTool(JZObject *parent)
    : JZAgentTool()
{
    // 基类构造里已把 sigResult 的 sender 设成 this。
    // 内部副手是懒创建的(见 prepare), 所以构造时 m_agent 为空。
    (void)parent;
    // 工具描述是**固定的**(所有副手工具都一样): 调用方只填 name + parameters。
    m_toolDefine.description = kToolDescription;
}

JZSubAgentTool::~JZSubAgentTool()
{
    if (m_agent)
    {
        // 与 JZGoalAgent::abort 同口径: 只硬中止在途请求, **不走 stop()** ——
        // stop() 会发 sigError/sigFinished, 而那时本对象正在析构, 回调会打到半成品上。
        m_agent->abortRun();
        m_agent->deleteLater();
        m_agent = nullptr;
    }
}

bool JZSubAgentTool::prepare(std::string &error)
{
    error.clear();
    if (m_busy)
    {
        error = "副手正忙";
        return false;
    }
    if (!m_setup)
    {
        error = "副手没有 setupHandler(调用方没给 JZAgent 的初始化回调)";
        return false;
    }

    // **每次调用新建一个副手**(并行的含义): 上一轮那个已经在 finish 里 deleteLater 了,
    // 所以这里不复用 —— 新 agent 没有上轮的历史/工具表/usage, 两次调用不可能串状态。
    // 代价是每次多一遍 init(建对象 + 读配置, 毫秒级); 查状态这类活值这个价。
    JZAgent *a = new JZAgent(this);
    if (!m_setup(a, error))
    {
        // setupHandler 失败(init 不过 / 端点没配): 销毁它, 本次调用按失败收尾
        a->deleteLater();
        return false;
    }
    m_agent = a;
    // 信号连在**这一次**的 agent 上(agent 每次都是新的, 所以不存在"累积多份连接"):
    //   JZGoalAgent 那边要小心这个坑(finish 不销毁 agent, 每轮 connect 会叠连接),
    //   这里每次新建 ⇒ 天然没这个问题, 但也**必须**在 finish 里把 agent 丢掉, 否则照样叠。
    connect(&m_agent->sigReply, this, [this](const std::string &t) { m_reply += t; });
    connect(&m_agent->sigFinished, this, [this]() { finish(m_reply); });
    connect(&m_agent->sigError, this, [this](const std::string &e)
    {
        // 副手报错也要给主 agent 一个结果(它据此决定换路子还是重试), 不能静默
        finish(std::string() + (m_reply.empty() ? std::string() : m_reply + "\n") +
               "[副手错误] " + e);
    });

    // 副手的契约: **人设由调用方给**(setupHandler 里 setSystemPrompt), 这里只补一条
    // 所有副手共用的"只回结论"。调用方已经写了同义的提示词时不重复补 ——
    // 判据是它的提示词里有没有出现过"结论"这两个字(够宽松, 不误伤)。
    if (a->systemPrompt().find("结论") == std::string::npos)
        a->setSystemPrompt(a->systemPrompt() + "\n" + kDefaultPrompt);
    return true;
}

void JZSubAgentTool::call(const ToolCall &params)
{
    m_pending = params;
    m_busy = true;
    m_reply.clear();

    std::string error;
    if (!prepare(error))
    {
        finish(error);
        return;
    }

    // 参数 -> 给副手的用户消息: 把参数按 name=value 摊开。
    // ⚠ 只有一个参数时**不加标题行** —— 那时"请处理下面的输入"是纯噪音, 副手直接看值就行。
    // ⚠ getMemberNames() 返回 Json::Value::Members(= std::vector<std::string>),
    //   不是 Json::Value —— 别赋给 Value 再用 operator[] 取。
    std::string prompt;
    const Json::Value &p = params.params;
    if (p.isObject())
    {
        const Json::Value::Members names = p.getMemberNames();
        if (names.size() > 1)
            prompt += "请处理下面的输入:\n";
        for (size_t i = 0; i < names.size(); ++i)
        {
            const Json::Value &v = p[names[i]];
            if (names.size() > 1)
                prompt += "  " + names[i] + " = ";
            prompt += v.isString() ? v.asString() : Json::FastWriter().write(v);
        }
    }
    if (prompt.empty())
    {
        finish("没有给副手的输入(promptBuilder 返回空)");
        return;
    }

    m_agent->request(prompt);
}

void JZSubAgentTool::cancel(const std::string &id)
{
    // 副手是同一个线程上的 JZAgent: 取消就是硬中止(不记历史, 与 abortRun 同口径)。
    // 与 JZGoalAgent::abort 的差别: 这里**不**销毁 agent —— 副手的 init/提示词/工具表
    // 由 setupHandler 定, 下次调用还要用。
    if (!m_busy)
        return;
    if (m_agent)
        m_agent->abortRun();
    m_busy = false;
    (void)id;
}

void JZSubAgentTool::finish(const std::string &reply)
{
    if (!m_busy)
        return;
    m_busy = false;

    std::string text = reply;
    // 截断(按 utf8 码点, 不切坏中文): 副手可能跑了一堆工具才给结论, 全文回给主 agent
    // 就等于把"过程输出"换了个形式塞回主上下文。8000 字节够一段结论, 又不至于冲满会话。
    static const int kMaxResultBytes = 8000;
    if ((int)text.size() > kMaxResultBytes)
    {
        size_t cp = 0, i = 0;
        while (i < text.size() && cp < (size_t)kMaxResultBytes)
        {
            const unsigned char c = (unsigned char)text[i];
            i += (c < 0x80) ? 1 : ((c >= 0xF0) ? 4 : ((c >= 0xE0) ? 3 : ((c >= 0xC0) ? 2 : 1)));
            ++cp;
        }
        text = text.substr(0, i) + "\n…(副手回复已截断)";
    }

    ToolCallResult result;
    result.id = m_pending.id;
    result.isOk = true;      // 副手"报错"也算一次结果(文本里带 [副手错误]), 见 call() 的 sigError
    result.result = text.empty() ? std::string("(副手没有给出内容)") : text;
    sigResult.emit(result);

    // 一次调用 = 一次完整会话: **把这个副手丢掉**(下次 call 新建一个)。
    // 不 reset() 复用 —— 复用会把上轮的历史/usage 留着, 副手越查越慢、上下文越来越满;
    // 而且 deleteLater 之后 m_agent 必须置空, 否则下一次 prepare 会拿它当"已建好"。
    if (m_agent)
    {
        m_agent->deleteLater();
        m_agent = nullptr;
    }
}