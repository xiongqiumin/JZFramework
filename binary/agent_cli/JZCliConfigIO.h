#ifndef JZ_CLI_CONFIG_IO_H_
#define JZ_CLI_CONFIG_IO_H_

#include <string>

#include "JZAgentCliTask.h"   // JZCliConfig
#include "JZJsonStream.h"     // 配置读取/结构体反序列化统一用它

// 配置子结构 ⇄ JSON(nodes[] / mcp.servers[] / llm.models[] 共用):
//   缺字段 = 结构体默认值, 类型不对 = 由 stream 记错(文案见 JZCliConfigIO.cpp)。
// 所有"配置对象"的读取都走这些 operator>>, 别在各处再手写 isMember/asString。
void operator>>(JZJsonStream &s, JZCliModelEntry &v);
void operator>>(JZJsonStream &s, JZCliMcpServer &v);
void operator>>(JZJsonStream &s, JZCliBotConfig &v);

// 读 agent_cli 的配置文件(config.json / agent1.json ...)。
//   - 缺项 / 缺分组: 保持 JZCliConfig 里的默认值
//   - 类型不对: 记错并返回 false(不会带着一半默认值静默启动)
// 从 main.cpp 抽出来的原因: agent_cli_server 的 inproc 模式把 cli 跑在**同进程的线程**里
// (源码引用, 不再 exec agent_cli.exe), 那条路径必须与独立 exe 用完全同一套解析。
bool jzCliLoadConfig(const std::string &path, JZCliConfig &config, std::string &error);
// 已有 JSON 对象时直接解析, 与文件入口同一套规则。
bool jzCliParseConfig(const Json::Value &root, JZCliConfig &config, std::string &error);

// 记忆根目录: 统一放在 <rootDir>/.jzagent/memory/ 下面(启动打印与任务共用)。
//   global 记忆 = <dir>/<memory.file 末段, 空则 .agent_memory.md>
//   daily  记忆 = <dir>/daily/YYYY-MM-DD.md(按天分文件, 见 JZMemoryTool)
std::string jzCliMemoryDir(const JZCliConfig &config);
// 全局记忆文件全路径(启动打印用; 工具的 setup 拿 dir 自己拼)。
std::string jzCliMemoryFilePath(const JZCliConfig &config);
// 全局 skills 根: 归一到 <...>/.jzagent(配置给父目录就补 .jzagent)。
std::string jzCliGlobalSkillsDir(const JZCliConfig &config);
// 模型上下文窗口: 只取 llm.models 同名项的 contextWindow(每个模型必填, 无全局默认值)。
int jzCliContextWindow(const JZCliConfig &config, const std::string &modelName);

// 默认配置(config.json 的出厂内容)。真源只有这一份: 独立 exe 的 --init 与桌面壳
// 「没有配置就铺一份」都调它 —— 别在各自文件里再抄一份 JSON(两份必然漂)。
const char *jzCliDefaultConfigText();

// 把默认配置写到 path。已存在则返回 false(不覆盖), error 给出原因。
bool jzCliWriteDefaultConfig(const std::string &path, std::string &error);

#endif
