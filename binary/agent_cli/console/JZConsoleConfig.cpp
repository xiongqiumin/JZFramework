// JZConsoleConfig 实现 —— agent_cli_console 的配置文件(cli_console.json)读写。
#include "JZConsoleConfig.h"

#include <fstream>
#include <sstream>

#include "JZCliConfigIO.h"   // jzCliParseTaskConfig: 与 cli 共用同一套字段解析/校验
#include "JZFileInfo.h"

using namespace std;

// 默认配置(cli_console.json 的出厂内容)。
//   console 是本地控制台(不连 server): 模型清单(llm.models[])直接写在这份配置里;
//   server.* 段不存在(console 不连接控制面)。
static const char *kConsoleDefaultConfigJson = R"json({
    "agentName":            "agent_cli_console",
    "version":              "1.0.0",
    "logFile":              "",
    "logRotateDaily":       false,

    "llm": {
        "models":           [],
        "netTimeoutMs":     120000,
        "maxRounds":        200,
        "maxTokens":        8192,
        "maxRetries":       10,
        "maxFixRetries":    2,
        "retryDelayMs":     1000,
        "thinking":         "auto",
        "body":             {}
    },

    "maxRoundPolicy":       "error",
    "maxRoundWrapUpPrompt": "",

    "loop": {
        "enabled":          true,
        "window":           24,
        "repeat":           5,
        "sameResult":       5,
        "pollRepeat":       16,
        "pollSameResult":   6,
        "lineRepeat":       6,
        "blockRepeat":      3,
        "periodMax":        256,
        "periodRepeat":     8
    },

    "verify": {
        "mode":             "script",
        "maxRounds":        30,
        "timeoutMs":        60000,
        "model":            "",
        "prompt":           ""
    },

    "memory": {
        "enabled":          true,
        "file":             "",
        "maxBytes":         8192
    },

    "system": {
        "extra":            "",
        "extraFile":        ""
    },

    "extraTools": [],

    "terminal": {
        "rootDir":          "",
        "trustedDirs":      [],
        "shellProgram":     "",
        "programs":         {},
        "recycleSec":       900,
        "allowTerminal":    true,
        "allowFileTools":   true,
        "profile":          "standard"
    },

    "network": {
        "enabled":          true,
        "maxSearchUses":    10,
        "searchUrl":        "",
        "proxyUrl":         ""
    },

    "mcp": {
        "enabled":          true,
        "servers":          []
    },

    "task": {
        "queues":           4,
        "maxPending":       32
    }
}
)json";

const char *JZConsoleConfig::defaultText()
{
    return kConsoleDefaultConfigJson;
}

bool JZConsoleConfig::writeDefault(const std::string &path, std::string &error)
{
    if (JZFileInfo::exists(path))
    {
        error = "配置文件已存在: " + path;
        return false;
    }
    ofstream ofs(path.c_str(), ios::binary);
    if (!ofs)
    {
        error = "无法写入配置文件: " + path;
        return false;
    }
    ofs << kConsoleDefaultConfigJson;
    if (!ofs)
    {
        error = "写入配置文件失败: " + path;
        return false;
    }
    return true;
}

bool JZConsoleConfig::parse(const Json::Value &root, JZConsoleConfig &out, std::string &error)
{
    return jzCliParseTaskConfig(root, out.taskConfig, error);
}

bool JZConsoleConfig::load(const std::string &path, JZConsoleConfig &out, std::string &error)
{
    ifstream ifs(path, ios::binary);
    if (!ifs)
    {
        error = "配置文件不存在或无法打开: " + path;
        return false;
    }
    stringstream ss;
    ss << ifs.rdbuf();
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(ss.str(), root))
    {
        error = "配置文件 JSON 解析失败: " + reader.getFormattedErrorMessages();
        return false;
    }
    return parse(root, out, error);
}
