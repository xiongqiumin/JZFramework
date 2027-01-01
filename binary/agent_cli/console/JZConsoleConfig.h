#ifndef JZ_CONSOLE_CONFIG_H_
#define JZ_CONSOLE_CONFIG_H_

#include <string>

#include "JZAgentCliTask.h"   // JZCliTaskConfig(运行时配置, 不做序列化)
#include "JZJson.h"

// ---------------------------------------------------------------------------
// JZConsoleConfig —— agent_cli_console 的**配置文件**类型(cli_console.json)。
//   与 agent_cli 的 JZCliConfig 分开(各自一份配置, 文件/类型/默认模板都独立):
//     * 解析文件 JSON 后填进 taskConfig(运行时统一结构 JZCliTaskConfig);
//     * console 是本地控制台(不连 server), 模型等执行参数都在这份配置里;
//     * 默认模板见 JZConsoleConfig::defaultText()(--init 写出)。
//   JZCliTaskConfig 本身不做 JSON 序列化, 只被运行期消费。
// ---------------------------------------------------------------------------
struct JZConsoleConfig
{
    JZCliTaskConfig taskConfig;

    // 读配置文件: 缺项/缺分组保持默认值; 类型不对直接报错返回 false(不静默启动)
    static bool load(const std::string &path, JZConsoleConfig &out, std::string &error);
    // 已有 JSON 对象时直接解析, 与文件入口同一套规则。
    static bool parse(const Json::Value &root, JZConsoleConfig &out, std::string &error);
    // 默认配置模板(cli_console.json 的出厂内容)
    static const char *defaultText();
    // 写默认配置到 path(已存在返回 false, 不覆盖)
    static bool writeDefault(const std::string &path, std::string &error);
};

#endif // JZ_CONSOLE_CONFIG_H_
