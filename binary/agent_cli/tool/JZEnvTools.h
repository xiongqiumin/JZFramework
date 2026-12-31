#ifndef JZ_ENV_TOOLS_H_
#define JZ_ENV_TOOLS_H_

// ---------------------------------------------------------------------------
// env: 把**本机环境说明**从各条工具描述里收出来, 单独成一个工具。
//
//   以前工作目录 / 权限档 / 授信目录 / 本机程序表 / TS 运行时边界 / 记忆根目录
//   全都拼在 terminal_run 与各文件工具的描述后面 —— 同一段话在工具表里出现十几遍,
//   换一条命令就要重复烧一遍 token; 而且"配置"混在"用法"里, 改配置时容易半截。
//   远端节点清单(原写死在 remote_ssh / file_sync 的描述里)同样收进来: host 填的就是这些
//   节点名, 而"有哪些节点"是配置 —— 换机器/换 bot 就变, 不该在工具描述里各存一份。
//   所以工具描述只写"这个工具怎么用"(固定文案, 不随机器变), 环境事实一律走 env 按需取,
//   平时不占上下文。
//
// ⚠ 只有 read / search, 没有 replace: 正文完全由宿主算出(见 JZAgentCliTask::registerTaskTools
//   的 envNote), 模型改它改不出新事实, 只会与配置漂移 —— 与 memory(模型自己攒的结论)相反。
//
// ⚠ 正文里的**动态事实**(节点在线/离线)不在 setup 时定死: 注册工具时节点往往还没连上,
//   之后才连上/掉线, 而任务对象是每条任务新建的 —— 用 provider 现取, 模型 read 到的一定是
//   它此刻看到的连接状态(见 JZAgentCliTask 里挂 env 的那段)。
//
// 与其它工具的分工: 权限的**执行**仍在执行层(JZShellPolicy / zoneCheckAccess), env 只是
// 让模型在执行前能自己看到规则, 不必撞了拒绝回包才猜。
// ---------------------------------------------------------------------------

#include <functional>
#include <string>

#include "JZCodeTools.h"      // JZCodeTool / ToolCall / ParamType

class JZEnvTool : public JZCodeTool
{
public:
    JZEnvTool();

    // 一次性把环境说明灌满(宿主在注册时调用; 之后模型可以自己 read / search)
    void setup(const std::string &text);

    // 动态事实(节点在线/离线等)走这个: 每次 read / search 现算一遍, 覆盖 setup 灌的那份。
    // 两者可以并用 —— provider 为空时就用 setup 的静态正文。
    void setProvider(const std::function<std::string()> &provider);

    void call(const ToolCall &params) override;

private:
    // 取正文: provider 优先(现算), 没有 provider 就用 setup 灌的静态文本
    std::string text() const;

    std::string m_text;
    std::function<std::string()> m_provider;
};

#endif // !JZ_ENV_TOOLS_H_