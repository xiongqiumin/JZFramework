#ifndef JZ_SUB_AGENT_TOOL_H_
#define JZ_SUB_AGENT_TOOL_H_

#include <functional>
#include <string>

#include "JZAgent.h"
#include "JZAgentTool.h"

// ===========================================================================
// JZSubAgentTool —— "子代理工具"(框架级)
//
// 解决一个具体问题: **主上下文只想装聊天记录**, 而"查状态/翻文件/跑测试/读日志"这类活
// 需要多轮工具调用 + 一大堆中间输出。那些中间轮次直接进主上下文的话:
//   · 一次查询可能十几条 tool_call/tool_result, 把会话冲得又长又乱;
//   · contextHash(= sha256(messages + tools)) 跟着每轮漂, 前缀缓存整段失效;
//   · 模型会被自己上一轮的中间输出带偏(把猜测当成事实)。
// 于是把这类活收进**一个独立的 JZAgent**: 它有人设、工具表、上下文与 token 预算,
// 主 agent 只看得到"一次工具调用 + 一段结论文本"。
//
// 与 JZGoalAgent 并列(binary/agent_cli/JZGoalAgent.h), 不互相替代:
//   · JZGoalAgent —— 契约写死在类里(passed/reason/advice), agent **跨轮保留**, 供验收/Goal 用;
//   · JZSubAgentTool —— 契约也写死在类里(见 kDefaultPrompt, 就一条: 只回结论),
//     但**副手是谁/能用哪些工具由调用方定**(setSetupHandler), 所以查状态/核验/摘要都是它。
//     而且它是**并行**的: 一次调用 = 一个全新的 JZAgent, 用完即弃(见下面的生命周期)。
//
// 用法(装配都在挂进 agent 之前做完 —— addTool 之后改工具表/提示词会被 rejectWhileActive 拒):
//   auto *tool = new JZSubAgentTool(this);
//   tool->toolDefine().name = "task_status";           // 函数名/参数表由调用方直接填
//   tool->toolDefine().parameters = …;                 // (与别的工具同一套 ToolDefine 做法)
//   tool->setSetupHandler([](JZAgent *a, std::string &err) {
//       JZAgentConfig cfg;  cfg.modelUrl = …;  cfg.modelName = …;  …   // 端点/轮数/预算
//       if (!a->init(cfg)) { err = "init 失败"; return false; }
//       a->setSystemPrompt("…副手的人设…");
//       a->addTool(new JZXxxTool());          // 副手自己的工具表
//       return true;
//   });
//   agent->addTool(tool);
//
// ⚠ 生命周期: **每次 call 新建一个 JZAgent**(跑一遍 setupHandler), 这次调用收尾就 deleteLater。
//   所以副手既不跨调用记忆、也不跨调用保留工具表 —— 每次都是一次完整会话。
//   要"记住什么"就让它写文件(memory), 要"复用工具表"就把它写进 setupHandler(每次重建, 毫秒级)。
//   代价是每次多一遍 init; 换来的是"并行"与"零残留状态" —— 查状态这类活值这个价。
//
// ⚠ 输入 = **参数本身**: 调用时把要查的事写成参数(通常就一个 question), call() 把它
//   按 name=value 摊开发给副手 —— 没有"拼提示词"这一步。
// ===========================================================================

class JZSubAgentTool : public JZAgentTool
{
public:
    explicit JZSubAgentTool(JZObject *parent = nullptr);
    ~JZSubAgentTool() override;

    // ---- 内部 JZAgent 的初始化(**唯一**需要调用方给的东西) ----
    // **每次调用**都会新建一个 JZAgent 并跑它一次: 在里面 init(模型端点/轮数/token 预算)、
    // setSystemPrompt(人设)、addTool/addSkill(工具表)。
    // 返回 false + error = 装配失败(error 当结果回给主 agent)。
    // **必填**: 没有它这次调用直接失败 —— 本类不知道模型端点, 建不出 agent。
    typedef std::function<bool(JZAgent *agent, std::string &error)> SetupHandler;
    void setSetupHandler(const SetupHandler &h) { m_setup = h; }

    // 轮询类工具: 同样的参数反复调用是正常用法(查状态), 不该被循环检测打掉。
    bool isPollTool() const override { return true; }

protected:
    void call(const ToolCall &params) override;
    void cancel(const std::string &id) override;

private:
    bool prepare(std::string &error);       // 新建一个 JZAgent + 跑一次 setupHandler
    void finish(const std::string &reply);  // 一次调用的收尾(成功/失败都走这里, 恰好一次)

    ToolCall m_pending;                     // 在途那次调用的参数(finish 要回同一个 id)
    bool m_busy = false;

    SetupHandler m_setup;

    // ---- 在途那一次调用的副手(**一次一个**, 收尾即弃) ----
    // 并行的含义就在这里: 每次 call 新建, finish 时 deleteLater —— 没有跨调用的
    // agent/上下文/工具表, 所以两次调用之间不可能串状态。
    // ⚠ 同一时刻只有一次在途(cancel 也只中止它): 副手工具不排队, 第二个调用来了就
    //   覆盖前一个 —— 主 agent 一轮里发多个同名调用时, 拿到的是最后一次的结果。
    //   要并发查多件事, 挂多个不同名的副手工具(每个一套 setupHandler)。
    JZAgent *m_agent = nullptr;
    std::string m_reply;                    // 副手本轮回复(增量累积)
};

#endif // JZ_SUB_AGENT_TOOL_H_