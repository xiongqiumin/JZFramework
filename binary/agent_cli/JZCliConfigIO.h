#ifndef JZ_CLI_CONFIG_IO_H_
#define JZ_CLI_CONFIG_IO_H_

#include <string>

#include "JZAgentCliTask.h"   // JZCliTaskConfig(运行时配置, 不做序列化)
#include "JZJsonStream.h"     // 配置读取/结构体反序列化统一用它

// 配置子结构 ⇄ JSON(nodes[] / mcp.servers[] / llm.models[] 共用):
//   缺字段 = 结构体默认值, 类型不对 = 由 stream 记错(文案见 JZCliConfigIO.cpp)。
// 所有"配置对象"的读取都走这些 operator>>, 别在各处再手写 isMember/asString。
void operator>>(JZJsonStream &s, JZCliModelEntry &v);
void operator>>(JZJsonStream &s, JZCliMcpServer &v);
void operator>>(JZJsonStream &s, JZCliBotConfig &v);

// ---------------------------------------------------------------------------
// 文件配置类型: agent_cli 与 agent_cli_console 各自一份配置文件(JSON)。
//   现阶段两者的字段内容都与运行时 JZCliTaskConfig 一致, 只是类型与读写入口分开:
//     * JZCliConfig     = cli.json / agent.json       (agent_cli / server inproc 托管)
//     * JZConsoleConfig = cli_console.json            (agent_cli_console 本地控制台)
//   远期 cli 配置文件只保留连接参数(server.* 等), 其余执行参数全部由 server 下发;
//   届时只需改 JZCliConfig 的字段与转换, 不影响 console。
//   运行时的 JZCliTaskConfig 本身不做 JSON 序列化(它是 cli/console 解析后的统一形态,
//   只被内部消费; --init 的默认模板与 --check 的打印都不依赖对它的序列化)。
// ---------------------------------------------------------------------------
struct JZCliConfig
{
    JZCliTaskConfig taskConfig;

    // 读配置文件: 缺项/缺分组保持默认值; 类型不对直接报错返回 false(不静默启动)
    static bool load(const std::string &path, JZCliConfig &out, std::string &error);
    // 已有 JSON 对象时直接解析, 与文件入口同一套规则。
    static bool parse(const Json::Value &root, JZCliConfig &out, std::string &error);
    // 默认配置模板(出厂内容)
    static const char *defaultText();
    // 写默认配置到 path(已存在返回 false, 不覆盖)
    static bool writeDefault(const std::string &path, std::string &error);
};

struct JZConsoleConfig
{
    JZCliTaskConfig taskConfig;

    static bool load(const std::string &path, JZConsoleConfig &out, std::string &error);
    static bool parse(const Json::Value &root, JZConsoleConfig &out, std::string &error);
    static const char *defaultText();
    static bool writeDefault(const std::string &path, std::string &error);
};

// 底层: 把已有 JSON 直接解析进运行时配置(agent_cli_test 的用例 config 覆盖等内部路径用)。
bool jzCliParseTaskConfig(const Json::Value &root, JZCliTaskConfig &config, std::string &error);

// 记忆根目录: 统一放在 <rootDir>/.jzagent/memory/ 下面(启动打印与任务共用)。
//   global 记忆 = <dir>/<memory.file 末段, 空则 .agent_memory.md>
//   daily  记忆 = <dir>/daily/YYYY-MM-DD.md(按天分文件, 见 JZMemoryTool)
std::string jzCliMemoryDir(const JZCliTaskConfig &config);
// 全局记忆文件全路径(启动打印用; 工具的 setup 拿 dir 自己拼)。
std::string jzCliMemoryFilePath(const JZCliTaskConfig &config);
// 全局 skills 根: 归一到 <...>/.jzagent(配置给父目录就补 .jzagent)。
std::string jzCliGlobalSkillsDir(const JZCliTaskConfig &config);
// 模型上下文窗口: 只取 llm.models 同名项的 contextWindow(每个模型必填, 无全局默认值)。
int jzCliContextWindow(const JZCliTaskConfig &config, const std::string &modelName);

// 默认配置(config.json 的出厂内容)。真源只有这一份: --init 与桌面壳「没有配置就铺一份」
// 都调它 —— 别在各自文件里再抄一份 JSON(两份必然漂)。
const char *jzCliDefaultConfigText();

// 把默认配置写到 path。已存在则返回 false(不覆盖), error 给出原因。
bool jzCliWriteDefaultConfig(const std::string &path, std::string &error);

#endif
