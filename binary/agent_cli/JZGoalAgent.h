#ifndef JZ_GOAL_AGENT_H_
#define JZ_GOAL_AGENT_H_

#include <functional>
#include <string>

#include "JZAgent.h"
#include "JZObject.h"

// ---------------------------------------------------------------------------
// JZGoalAgent —— Goal/验收用的"进程内 agent"(不是独立 exe)。
//
// 原 JZVerifySubAgent: 每次 evaluate() 新建 JZAgent(无历史), 只做一次性评测。
// 现在 Goal 与 Verify 合并: 内部 JZAgent **跨轮保留**, 有自己的独立上下文(它自己的 LLMContext) ——
//   1) 首次: 把主 agent 当前 history 压缩成摘要, 作为 goal 的第一条上下文(seedContext);
//   2) goal 输出(计划/结论)交给主 agent 当输入;
//   3) 主 agent 每轮完成后, 最后一轮回复回流进 goal 上下文(seedContext 追加);
//   4) goal 基于自己的上下文继续评判, 用 verdict 工具交结论。
//
// 为什么独立上下文: judge 不能被主 agent 自己的解释带偏, 也不能让 goal 消息混进主 agent
// 的 contextHash(那会破坏指纹校验)。
//
// 结论怎么拿: 评审用**工具**交结论(`JZVerdictTool`, 声明在下面、实现在 cpp) —— 一次 tool_call
//   就是一次判定: {passed, comment}。reason/advice 合并成一个 comment(评审要说的全部话)。
//   工具是结构化的: 模型不必为了"输出格式"再写一段 JSON, 也不会因为多话一句就把解析打崩。
//   没调工具就收尾(轮数用尽/模型忘了调) = **这轮评测失败**(err 里说明原因), 不从文字里猜结论,
//   调用方按错误处理(主 agent 报错); 文字回复只作为排查材料放进 result.comment/raw。
// ---------------------------------------------------------------------------
struct JZGoalResult
{
    bool passed = false;
    std::string comment;   // 评审意见: 判定理由 + 改进建议(一段话, 由评审自己组织)
    std::string raw;       // 模型原始回复(排查用)
};

// ---------------------------------------------------------------------------
// JZVerdictTool —— 评审交结论的**唯一出口**(只挂在 goal agent 上, 见 JZGoalAgent.cpp)
// 放在头文件里: JZGoalAgent 要持有它(m_verdictTool)并在每轮 evaluate 前清空。
// ---------------------------------------------------------------------------
class JZVerdictTool : public JZAgentTool
{
public:
    JZVerdictTool();

    // 本轮结论是否已经交上来了
    bool hasVerdict() const { return m_has; }
    // 取走结论并清空(一轮只取一次)
    JZGoalResult takeVerdict();
    // 清空(每轮 evaluate 前调: 上一轮的结论不能冒充这一轮的)
    void clear();

    void call(const ToolCall &params) override;

private:
    JZGoalResult m_verdict;
    bool m_has = false;
};

class JZGoalAgent : public JZObject
{
public:
    typedef std::function<void(bool ok, const JZGoalResult &result, const std::string &err)> Done;

    explicit JZGoalAgent(JZObject *parent = nullptr);
    ~JZGoalAgent() override;

    // 运行前新建并初始化内部 JZAgent(不发起请求): 调用方随后可通过 agent() 装配工具/工作区。
    // 返回 false = 正忙/已准备好/配置缺失(见 error)。
    bool prepare(const JZAgentConfig &cfg, std::string &error);

    // 把一段文本作为 goal 自己的历史消息灌进去(不发起 LLM 请求)。
    // 首次: 压缩后的主 agent 上下文摘要; 之后: 主 agent 每轮最后一轮回复。
    // 需要先 prepare()。消息以 user 角色入库, 不进界面、只进 goal agent 的上下文。
    void appendContext(const std::string &text);

    // 设置评测契约(system prompt): prompt 为空用内置默认契约, 有工具时用带工具核验的版本。
    // 常驻 agent 在任务开始时设一次即可; 只在文本变化时才真正下发给内部 agent。
    void setSystemPrompt(const std::string &prompt);

    // evidence  : 给 judge 看的本轮材料(任务要求 + 主 agent 回复 + 上次验证输出, 由调用方拼好)
    //             本轮材料作为**临时用户输入**发给模型; 模型回复与它会一起进 goal 的独立 history。
    // 模型和契约在 prepare()/setSystemPrompt() 时已定, 这里只提交本轮材料。
    // 返回 false = 未发起(正忙 / 材料为空), 不会回调; true = 异步进行中, 完成走 done。
    bool evaluate(const std::string &evidence, Done done);

    // 内部 JZAgent 的原始指针。prepare() 之后、evaluate() 完成/abort 之前非空;
    // 所有权归本类, 完成/abort 后失效, 调用方只能借用, 不得 delete/跨轮保存。
    JZAgent *agent() const { return m_agent; }

    bool busy() const { return m_busy; }

    // 丢弃在途评测(任务被取消/重置时)。不会触发 done 回调。
    void abort();

    // 复位到新任务: 丢弃在途评测、清空 goal 自己的上下文, 回 Inactive,
    // **保留内部 JZAgent 与已装配的工具/工作区**(工具只在 prepare 时装一次)。
    // 不会触发 done 回调。
    void reset();

private:
    void finish(const std::string &err);

    JZAgent *m_agent = nullptr;
    std::string m_reply;
    int64_t m_evidenceSeq = 0;               // 每轮材料的自增标记(见 cpp 的 tagEvidence)
    JZVerdictTool *m_verdictTool = nullptr;   // 交结论的工具(prepare 时挂, 见 cpp)
    std::string m_lastSystemPrompt;   // 上次设给内部 agent 的 system prompt, 避免每轮重复设置
    Done m_done;
    bool m_busy = false;
};

#endif // !JZ_GOAL_AGENT_H_
