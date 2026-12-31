// agent_cli 配置解析 —— 从 main.cpp 抽出来给 inproc(源码引用)模式复用。
#include "JZCliConfigIO.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

#include "JZCodeTools.h"   // codeNormalizePath
#include "JZDebug.h"
#include "JZDir.h"
#include "JZFileInfo.h"
#include "JZJson.h"
#include "JZJsonStream.h"   // 配置读取统一走它(operator>> 见 JZCliConfigIO.h)
#include "JZStd.h"

using namespace std;

// 记忆根目录: 统一放在 <rootDir>/.jzagent/memory/ 下面。
string jzCliMemoryDir(const JZCliTaskConfig &config)
{
    string root = codeNormalizePath(config.rootDir.empty() ? JZDir::currentPath() : config.rootDir);
    return codeNormalizePath(root + "/.jzagent/memory");
}

// 全局记忆文件全路径。
//   memory.file 只取末段文件名(相对路径也一样), 空 = .agent_memory.md;
//   绝对路径同样只取末段 —— 配到工作区外的路径不再生效, 免得记忆写散。
string jzCliMemoryFilePath(const JZCliTaskConfig &config)
{
    string name = config.memoryFile.empty()
        ? string(".agent_memory.md")
        : JZFileInfo(config.memoryFile).fileName();
    if (name.empty() || name == "." || name == "..")
        name = ".agent_memory.md";
    return codeNormalizePath(jzCliMemoryDir(config) + "/" + name);
}

// 全局 skills 根: 归一到 <...>/.jzagent(配置给父目录就补 .jzagent)。
//   空 = %USERPROFILE%; 最终读的是这个目录下的 skills/ 子目录。
string jzCliGlobalSkillsDir(const JZCliTaskConfig &config)
{
    string dir = config.skillsDir;
    if (dir.empty())
    {
        const char *home = getenv("USERPROFILE");
        if (home && *home)
            dir = home;
    }
    dir = codeNormalizePath(dir);
    if (dir.empty())
        return string();
    if (str_toLower(JZFileInfo(dir).fileName()) != ".jzagent")
        dir = codeNormalizePath(dir + "/.jzagent");
    return dir;
}

// 模型上下文窗口: 只取 llm.models 同名项的 contextWindow(每个模型必填)。
int jzCliContextWindow(const JZCliTaskConfig &config, const string &modelName)
{
    return config.model.windowFor(modelName);
}

// "D:/sdk:rw" -> {path:"D:/sdk", writable:true}(盘符冒号不能当分隔符, 只看末尾 ro/rw)
static bool parseTrusted(const string &text, TrustedDir &out)
{
    out.writable = false;
    out.path = text;
    size_t pos = text.rfind(':');
    if (pos != string::npos && pos + 1 < text.size())
    {
        string suffix = str_toLower(text.substr(pos + 1));
        if (suffix == "ro" || suffix == "rw")
        {
            out.writable = (suffix == "rw");
            out.path = text.substr(0, pos);
        }
    }
    return !out.path.empty();
}

// ---------------------------------------------------------------------------
// 配置读取(严格): 点号路径 + 类型检查全部交给 JZJsonStream(框架只有这一套 JSON 读取)。
//   - 缺项 / 缺分组: 保持结构体里的默认值(没配就不动)
//   - 类型不对: **立刻记错并停止**, 由 jzCliParseTaskConfig 报出去
//     (一个写错类型的端口号就是配置错误, 不能吞掉继续用默认值启动 —— 那种"看起来
//      正常"的启动最难查)
// ⚠ 不能直接 readMemberDefault("llm.netTimeoutMs"): 它对**中间分组缺失**会报
//   "missing member: llm", 而 llm / loop / memory 这些分组本来就可以整段不写。
//   所以先用 JZJsonStream::findValue / isExists 看"值在不在", 在才 push 给 stream 读
//   —— 类型校验仍然只有 JZJsonStream 一份, 不重复实现。
// ⚠ 只认分组格式; 不回落旧的平铺写法(modelUrl / httpBind)。
// ---------------------------------------------------------------------------
static const char *jsonTypeName(Json::ValueType t)
{
    switch (t)
    {
    case Json::nullValue:   return "null";
    case Json::intValue:    return "整数";
    case Json::uintValue:   return "整数";
    case Json::realValue:   return "小数";
    case Json::stringValue: return "字符串";
    case Json::booleanValue:return "true/false";
    case Json::arrayValue:  return "数组";
    case Json::objectValue: return "对象";
    default:                return "未知";
    }
}

// 按 JZJsonStream 的路径("llm.models.[0].contextWindow", 数组项带方括号)回查原值。
// 只用于把"实际是什么类型"补进错误文案。
static const Json::Value *findByStreamPath(const Json::Value &root, const string &path)
{
    const Json::Value *cur = &root;
    size_t start = 0;
    while (true)
    {
        const size_t dot = path.find('.', start);
        const string seg = (dot == string::npos) ? path.substr(start) : path.substr(start, dot - start);
        if (seg.empty())
            return nullptr;
        if (seg[0] == '[')
        {
            if (seg.size() < 3 || seg.back() != ']')
                return nullptr;
            bool ok = false;
            const int idx = str_toInt(seg.substr(1, seg.size() - 2), &ok);
            if (!ok || !cur->isArray() || idx < 0 || idx >= (int)cur->size())
                return nullptr;
            cur = &(*cur)[(Json::ArrayIndex)idx];
        }
        else
        {
            if (!cur->isObject() || !cur->isMember(seg))
                return nullptr;
            cur = &(*cur)[seg];
        }
        if (dot == string::npos)
            return cur;
        start = dot + 1;
    }
}

// JZJsonStream 的报错是 "<路径> value not int" 这类英文短句; 配置错误是给人看的,
// 统一翻成 "<路径> 应该是整数, 实际是 字符串"。
static string cfgErrorText(const Json::Value &root, const string &streamError)
{
    struct Want
    {
        const char *reason;
        const char *want;
    };
    static const Want kWants[] = {
        {"value not int", "整数"},
        {"value not string", "字符串"},
        {"value not bool", " true/false"},
        {"value not float", "数字"},
        {"is not an object", "对象"},
        {"is not object", "对象"},
        {"value is not array", "数组"},
    };

    for (const Want &w : kWants)
    {
        const string tail = string(" ") + w.reason;
        string path;
        if (streamError == w.reason)
            path.clear();                                   // 不知道具体项: 只报"应该是X"
        else if (str_endsWith(streamError, tail))
            path = streamError.substr(0, streamError.size() - tail.size());
        else
            continue;

        string shown;
        for (size_t i = 0; i < path.size(); ++i)
        {
            // stream 的数组项路径是 "models.[0]", 去掉下标前那个多余的点
            if (path[i] == '.' && i + 1 < path.size() && path[i + 1] == '[')
                continue;
            shown += path[i];
        }
        if (shown.empty())
            return string("应该是") + w.want;

        const Json::Value *v = findByStreamPath(root, path);
        if (v)
            return shown + " 应该是" + w.want + ", 实际是 " + jsonTypeName(v->type());
        return shown + " 应该是" + w.want;
    }
    return streamError;   // 其余原样带出去(内部错误, 正常配置不会出现)
}

struct CfgReader
{
    explicit CfgReader(const Json::Value &r) : root(r), stream(&r) {}

    bool ok() { return !stream.isError(); }

    // 第一个错误(中文, 带路径); 空 = 全部通过
    string error() { return cfgErrorText(root, stream.errorString()); }

    void str(const std::string &path, std::string &out) { read(path, out); }
    void i32(const std::string &path, int &out) { read(path, out); }
    void flag(const std::string &path, bool &out) { read(path, out); }

    // 配置里到底写没写这一项 —— 档位覆盖要用(写了才覆盖档位预设)
    bool has(const std::string &path) { return stream.isExists(path); }

    // 取子结构(数组 / 对象 / 标量): 要自己遍历的项用(models / servers / nodes / bots ...)
    const Json::Value *value(const std::string &path) { return stream.findValue(path); }

private:
    template <class T>
    void read(const std::string &path, T &out)
    {
        if (stream.isError())
            return;   // 已经错了: 后面的项不再读(报第一个就够)
        const Json::Value *v = stream.findValue(path);
        if (!v)
            return;   // 没配(含中间分组整段缺): 保持默认值
        stream.push(path, (Json::Value *)v);   // 路径名只用于 stream 的错误文案
        stream >> out;
        stream.pop();
    }

    const Json::Value &root;
    JZJsonStream stream;
};

// ---------------------------------------------------------------------------
// 配置子结构 ⇄ JSON: agent_cli 里凡是"配置对象"都走这几个 operator>>,
// 不再每处各写一遍 isMember / asString / asInt(缺字段按结构体默认值)。
// ---------------------------------------------------------------------------
void operator>>(JZJsonStream &s, JZCliModelEntry &v)
{
    s.readMemberDefault("name", v.name, std::string());
    s.readMemberDefault("url", v.url, std::string());
    s.readMemberDefault("token", v.token, std::string());
    s.readMemberDefault("contextWindow", v.contextWindow, 0);
    s.readMemberDefault("thinking", v.thinking, std::string());
    s.readMemberDefault("vision", v.vision, false);
    s.readMemberDefault("body", v.body, std::string());
}

void operator>>(JZJsonStream &s, JZCliMcpServer &v)
{
    s.readMemberDefault("name", v.name, std::string());
    s.readMemberDefault("transport", v.transport, std::string("stdio"));
    s.readMemberDefault("command", v.command, std::string());
    s.readMemberDefault("url", v.url, std::string());
    s.readMemberDefault("toolPrefix", v.toolPrefix, std::string());
    s.readMemberDefault("timeoutMs", v.timeoutMs, 10000);
    s.readMemberDefault("callTimeoutMs", v.callTimeoutMs, 120000);
    std::vector<std::string> args;
    s.readMemberDefault("args", args, std::vector<std::string>());
    v.args = args;
}

void operator>>(JZJsonStream &s, JZCliBotConfig &v)
{
    s.readMemberDefault("id", v.id, std::string());
    s.readMemberDefault("name", v.name, std::string());
    s.readMemberDefault("description", v.description, std::string());
    s.readMemberDefault("dir", v.dir, std::string());
    s.readMemberDefault("model", v.model, std::string());
    std::vector<std::string> tools;
    s.readMemberDefault("tools", tools, std::vector<std::string>());
    v.tools = tools;
    // 记忆开关: 只认 true / false; 不写 / null = 关(不继承 cli 的 memory.enabled)
    const Json::Value *mem = s.findValue("memory");
    if (mem && !mem->isNull())
    {
        bool on = false;
        s.readMember("memory", on);
        if (!s.isError())
            v.memoryOverride = on ? 1 : 0;
    }
    // 前台接待 bot: 只做路由(不挂终端/文件/联网工具), 要动手的活交给 call_bot
    s.readMemberDefault("routeOnly", v.routeOnly, false);
}

// 数组里的一项(如 mcp.servers[2]): 出错时把下标前缀拼进中文错误
template <class T>
static bool cfgParseItem(const Json::Value &item, const std::string &pathPrefix,
                         T &out, std::string &error)
{
    JZJsonStream s(&item);
    s >> out;
    if (!s.isError())
        return true;
    const string msg = cfgErrorText(item, s.errorString());
    // 带路径的文案(有空格)按 "<前缀>.<项>" 拼; 不带路径的整体当一项的说明
    error = pathPrefix.empty() ? msg
                               : (msg.find(' ') == string::npos ? pathPrefix + " " + msg
                                                                : pathPrefix + "." + msg);
    return false;
}

bool jzCliParseTaskConfig(const Json::Value &root, JZCliTaskConfig &config, string &error)
{
    if (!root.isObject())
    {
        error = "配置根必须是 JSON 对象";
        return false;
    }

    // 标识(顶层)
    CfgReader cfg(root);
    cfg.str("agentName", config.agentName);
    cfg.str("version", config.version);

    // extraTools[]: 按注册表挂载额外工具(内部 worker 的 server_* 工具等)。
    // 注册表中不存在的名字只跳过, 不影响基础工具。
    {
        const Json::Value *extras = cfg.value("extraTools");
        if (extras && extras->isArray()) {
            for (Json::ArrayIndex i = 0; i < extras->size(); ++i) {
                if (!(*extras)[i].isString())
                    continue;
                const std::string name = (*extras)[i].asString();
                if (name.empty())
                    continue;
                bool exists = false;
                for (const auto &old : config.extraTools) {
                    if (old == name) { exists = true; break; }
                }
                if (!exists)
                    config.extraTools.push_back(name);
            }
        }
    }

    // llm.models: managed 模式(cli 连 server)由 server 经 llmConfig 包下发, 配置文件里
    // 可以整段不写(写了也会被下发值整体替换); 独立运行/测试仍靠它。
    // 每项必须给 name + url + contextWindow, token 可空; 没有全局 contextWindow 兜底;
    // 默认模型 = 第一项; 网页只拿名字与窗口, 不输出 token。
    {
        const Json::Value *models = cfg.value("llm.models");
        if (models && !models->isArray())
        {
            error = "llm.models 必须是数组, 每项至少含 name、url 和 contextWindow";
            return false;
        }
        for (Json::ArrayIndex i = 0; models && i < models->size(); ++i)
        {
            JZCliModelEntry entry;
            if (!cfgParseItem((*models)[i], "llm.models[" + std::to_string((int)i) + "]", entry, error))
                return false;
            entry.name = str_trimmed(entry.name);
            entry.url = str_trimmed(entry.url);
            entry.token = str_trimmed(entry.token);
            if (entry.contextWindow <= 0)
            {
                error = "llm.models[" + std::to_string((int)i) + "].contextWindow 必须是正整数(每个模型必填)";
                return false;
            }
            if (entry.name.empty() || entry.url.empty())
            {
                error = "llm.models[" + std::to_string((int)i) + "] 的 name 和 url 都不能为空";
                return false;
            }
            bool exists = false;
            for (auto &old : config.model.models)
            {
                if (old.name != entry.name)
                    continue;
                exists = true;
                old.url = entry.url;
                old.token = entry.token;
                old.contextWindow = entry.contextWindow;
                break;
            }
            if (!exists)
                config.model.models.push_back(entry);
        }
        if (!config.model.models.empty())
            config.selectedModel = config.model.models.front().name;
    }
    cfg.i32("llm.netTimeoutMs", config.model.netTimeout);
    cfg.i32("llm.maxRounds", config.maxRounds);
    cfg.i32("llm.maxRetries", config.maxRetries);
    cfg.i32("llm.maxFixRetries", config.maxFixRetries);
    cfg.i32("llm.retryDelayMs", config.retryDelayMs);
    // 新配置形态: llm 段整体归 server(模型下发), 循环/重试这些 agent 参数留在 cli 顶层
    cfg.i32("maxRounds", config.maxRounds);
    // maxRounds 用尽策略: "error"(默认) / "wrapUp"(禁工具+总结收尾), 及自定义收尾提示词
    {
        string policy = "error";
        cfg.str("maxRoundPolicy", policy);
        config.maxRoundPolicy = (policy == "wrapUp" || policy == "wrapup")
            ? JZAgentConfig::MaxRoundWrapUp : JZAgentConfig::MaxRoundError;
        cfg.str("maxRoundWrapUpPrompt", config.maxRoundWrapUpPrompt);
    }
    cfg.i32("maxRetries", config.maxRetries);

    // 思考开关(llm.thinking): "auto"(默认, 不发字段) / "on" / "off"; 也接受 true/false。
    // ⚠ Auto 才是默认, 因为 OpenAI / Azure 这类端点不认 chat_template_kwargs, 发了会 400。
    {
        const Json::Value *think = cfg.value("llm.thinking");
        if (think)
        {
            if (think->isBool())
                config.model.thinkMode = think->asBool() ? ThinkMode::On : ThinkMode::Off;
            else if (think->isString())
            {
                const string t = str_toLower(think->asString());
                if (t == "on" || t == "true" || t == "1")
                    config.model.thinkMode = ThinkMode::On;
                else if (t == "off" || t == "false" || t == "0")
                    config.model.thinkMode = ThinkMode::Off;
                else if (t == "auto" || t == "default")
                    config.model.thinkMode = ThinkMode::Auto;
                else
                {
                    error = "llm.thinking 只能是 auto / on / off(或 true/false): " + think->asString();
                    return false;
                }
            }
            else
            {
                error = "llm.thinking 必须是字符串(auto/on/off)或布尔值";
                return false;
            }
        }
    }

    // 请求体附加字段(llm.body): 原样并进请求体, 用于私有参数 / 采样参数
    // (如 repeat_penalty / dry_multiplier / dry_base / dry_allowed_length、chat_template_kwargs)。
    const Json::Value *body = cfg.value("llm.body");
    if (body && body->isObject())
        config.model.extraBody = *body;
    // 模板里的 llm.maxTokens = OpenAI 输出 token 上限; 经 extraBody 通道发送, 与
    // 模型的 contextWindow(整个上下文窗口)不是一回事。llm.body.max_tokens 显式配置优先。
    const Json::Value *maxTokens = cfg.value("llm.maxTokens");
    if (maxTokens && maxTokens->isInt() && !config.model.extraBody.isMember("max_tokens"))
        config.model.extraBody["max_tokens"] = *maxTokens;

    // loop(循环检测: 工具重复调用 + 思考/回复原地打转 -> 直接中止本轮)
    //   工具侧: 结果也相同 = 证据更强, 阈值更低; 结果不同可能只是合法轮询(等编译/等运行)。
    //   轮询类工具(terminal_list)用 pollRepeat/pollSameResult 单独放宽 ——
    //   反复看"终端在不在跑"是正常用法, 用主阈值会误杀。
    //   输出侧: 同一行刷屏 / 同一段反复 / 周期串复读。
    cfg.flag("loop.enabled", config.loopDetect);
    cfg.i32("loop.window", config.loopWindow);
    cfg.i32("loop.repeat", config.loopRepeat);
    cfg.i32("loop.sameResult", config.loopSameResult);
    cfg.i32("loop.pollRepeat", config.loopPollRepeat);
    cfg.i32("loop.pollSameResult", config.loopPollSameResult);
    cfg.i32("loop.lineRepeat", config.loopLineRepeat);
    cfg.i32("loop.blockRepeat", config.loopBlockRepeat);
    cfg.i32("loop.periodMax", config.loopPeriodMax);
    cfg.i32("loop.periodRepeat", config.loopPeriodRepeat);

    // verify(验证脚本门控循环的默认值: /task 里同名参数可覆盖)
    cfg.i32("verify.maxRounds", config.verifyMaxRounds);
    cfg.i32("verify.timeoutMs", config.verifyTimeoutMs);
    // verify.mode: script(默认, 退出码判定) / llm(独立 sub-agent 按提示词评测)。
    // llm 模式可配 verify.model(评测模型名, 空=用当前模型) 与 verify.prompt(评测提示词, 空=内置契约)。
    {
        const Json::Value *mode = cfg.value("verify.mode");
        if (mode)
        {
            if (!mode->isString())
            {
                error = "verify.mode 必须是字符串(script / llm)";
                return false;
            }
            const string m = str_toLower(mode->asString());
            if (m == "llm" || m == "model" || m == "agent")
                config.verifyMode = JZVerifyMode::Llm;
            else if (m.empty() || m == "script" || m == "cmd")
                config.verifyMode = JZVerifyMode::Script;
            else
            {
                error = "verify.mode 只能是 script / llm: " + mode->asString();
                return false;
            }
        }
        cfg.str("verify.model", config.verifyModel);
        cfg.str("verify.prompt", config.verifyPrompt);
        if (!config.verifyModel.empty() && !config.model.find(config.verifyModel))
        {
            error = "verify.model 不在 llm.models[] 里: " + config.verifyModel;
            return false;
        }
    }

    // memory(跨任务长期记忆: 开工注入 + memory 工具读写; 文件统一落 <rootDir>/.jzagent/memory/)
    cfg.flag("memory.enabled", config.memoryEnabled);
    cfg.str("memory.file", config.memoryFile);
    cfg.i32("memory.maxBytes", config.memoryMaxBytes);

    // system(宿主常驻说明: 拼进 system prompt **一次** —— 之后每轮 /task 只叠加新消息, 不再重复贴。
    //   典型是"玩法任务书"这类整个会话都在场的约束; extraFile 相对路径按 rootDir 解析)
    cfg.str("system.extra", config.systemExtra);
    cfg.str("system.extraFile", config.systemExtraFile);

    // project 就是工作区根目录: `project.dir` 只是 `terminal.rootDir` 的别名,
    // 两个都没配 = 进程当前目录(见 JZAgentCli::init)。没有单独的"项目名"。
    cfg.str("project.dir", config.rootDir);
    // 全局 skills 根(.jzagent 或父目录, 归一后读 <...>/.jzagent/skills); 空 = %USERPROFILE%
    cfg.str("skillsDir", config.skillsDir);

    // terminal(工作区 / shell / 会话回收 / 工具与命令策略: 都是本地终端这一摊)
    cfg.str("terminal.rootDir", config.rootDir);
    cfg.str("terminal.shellProgram", config.shellProgram);
    cfg.i32("terminal.recycleSec", config.recycleSec);
    cfg.flag("terminal.allowTerminal", config.allowTerminal);
    cfg.flag("terminal.allowFileTools", config.allowFileTools);

    // 权限档位: strict / standard / loose(默认 standard)。见 JZVirtualTerminalConfig.h
    string profileText;
    cfg.str("terminal.profile", profileText);
    if (!profileText.empty() && !permissionProfileFromText(profileText, config.profile))
    {
        error = "terminal.profile 只能是 strict / standard / loose: " + profileText;
        return false;
    }

    // 兼容旧配置(已废弃): 三个单项开关显式写了就覆盖档位预设, 只写档位就别碰
    if (cfg.has("terminal.allowPackageManager"))
    {
        cfg.flag("terminal.allowPackageManager", config.allowPackageManager);
        config.hasAllowPackageManager = true;
    }
    if (cfg.has("terminal.allowNetwork"))
    {
        cfg.flag("terminal.allowNetwork", config.allowNetwork);
        config.hasAllowNetwork = true;
    }
    if (cfg.has("terminal.allowUnknownPrograms"))
    {
        cfg.flag("terminal.allowUnknownPrograms", config.allowUnknownPrograms);
        config.hasAllowUnknownPrograms = true;
    }
    // 兼容旧配置(已废弃): unrestricted: true 等价于宽松档
    if (profileText.empty() && cfg.has("terminal.unrestricted"))
    {
        bool legacyUnrestricted = false;
        cfg.flag("terminal.unrestricted", legacyUnrestricted);
        if (legacyUnrestricted)
            config.profile = PermissionProfile::Loose;
    }

    // 程序映射: 程序名 -> 可执行文件全路径, 如 {"tsc": "D:/app/ts_compiler/tsc/tsc.exe"}
    //   登记后: 短名字进白名单(能过审) + 执行时把短名换成这条全路径(能找到程序)。
    //   只认短名字(写全路径走路径审核); 没登记的程序 agent 就用不了(不做自动探测)。
    const Json::Value *progs = cfg.value("terminal.programs");
    if (progs && progs->isObject())
    {
        for (Json::Value::const_iterator it = progs->begin(); it != progs->end(); ++it)
        {
            string name = str_toLower(it.key().asString());
            string path = (*it).isString() ? (*it).asString() : string();
            if (!name.empty() && !path.empty())
                config.programPaths[name] = path;
        }
    }

    // network(联网工具: web_search / web_fetch)
    //   与 terminal 档位的 allowNetwork(命令能否用 curl/wget)是**两层**: 这里管 agent 自己的
    //   搜索/抓取工具。默认跟随档位(见下面末尾的推导), 显式写 network.enabled 就以它为准。
    if (cfg.has("network.enabled"))
    {
        cfg.flag("network.enabled", config.allowNetworkTools);
        config.hasNetworkTools = true;
    }
    // web_search 额度: 一次用户请求(一次 runTask)最多搜几次。默认 10; 写 0 或负数 = 不限流。
    //   计数在 JZWebSearchTool 里(每次 call 计 1, 多源回退算一次), 每次 runTask 复位。
    if (cfg.has("network.maxSearchUses"))
        cfg.i32("network.maxSearchUses", config.webSearchMaxUses);
    cfg.str("network.searchUrl", config.webSearchUrl);
    cfg.str("network.searchType", config.webSearchType);
    cfg.str("network.searchToken", config.webSearchToken);
    // 独立运行(非 managed)的老配置只写了 network.searchUrl 时补默认 type,
    // 保证策略工厂 type 必填的约束下仍能启动。
    if (!config.webSearchUrl.empty() && config.webSearchType.empty())
        config.webSearchType = "selfhosted";
    cfg.str("network.proxyUrl", config.proxyUrl);

    // mcp(连外部 MCP 服务器: 远端工具挂进本 agent; 字段说明见 JZAgentCli.h 的 JZCliMcpServer)
    //   格式: {"enabled":true, "servers":[{"name":"fs","transport":"stdio",
    //          "command":"npx","args":[...]}, {"name":"n1","transport":"http","url":"..."}]}
    cfg.flag("mcp.enabled", config.mcpEnabled);
    const Json::Value *mcpServers = cfg.value("mcp.servers");
    if (mcpServers && !mcpServers->isNull())
    {
        if (!mcpServers->isArray())
        {
            error = "mcp.servers 必须是数组";
            return false;
        }
        for (Json::ArrayIndex i = 0; i < mcpServers->size(); ++i)
        {
            JZCliMcpServer server;
            if (!cfgParseItem((*mcpServers)[i], "mcp.servers[" + to_string(i) + "]", server, error))
                return false;
            server.transport = str_toLower(server.transport);
            if (server.name.empty())
                server.name = server.transport;
            if (server.transport != "stdio" && server.transport != "http")
            {
                error = "mcp.servers[" + to_string(i) + "].transport 必须是 stdio 或 http";
                return false;
            }
            if (server.transport == "stdio" && server.command.empty())
            {
                error = "mcp.servers[" + to_string(i) + "](stdio) 缺 command";
                return false;
            }
            if (server.transport == "http" && server.url.empty())
            {
                error = "mcp.servers[" + to_string(i) + "](http) 缺 url";
                return false;
            }
            config.mcpServers.push_back(server);
        }
    }

    // nodes 不在 cli 配置里: 远端节点(link 模式 agent_node)的定义真源是 server
    // (管理台「CLI」页 → agents.json), cli 只认控制面 nodeConfig 包下发的清单
    // (见 JZHubLink::setNodeConfigHandler / JZAgentCli::applyNodeConfig)。

    // bots[] 不在 cli 配置里: bot 定义唯一真源是 server 的 bots 表(管理台维护),
    // 每条任务把 req.botConfig 一起下发(解析见 resolveBot → operator>> JZCliBotConfig)。

    // 日志(全局项, 不归终端)
    cfg.str("logFile", config.logFile);
    cfg.flag("logRotateDaily", config.logRotateDaily);

    // http
    cfg.str("http.bind", config.httpBind);
    cfg.i32("http.port", config.httpPort);
    cfg.str("http.token", config.httpToken);

    // 控制面(managed 模式): server.host 非空即受 server 调度
    //   ⚠ 这是**模式开关**, 不是可选项: managed 时不起 HTTP(见 startServerLink)。
    cfg.str("server.host", config.server.host);
    cfg.i32("server.port", config.server.port);
    cfg.str("server.hubToken", config.server.hubToken);   // 传输口令(和 server 的 hub.token 一致)
    cfg.str("server.token", config.server.token);         // 这台 cli 自己的接入 token
    cfg.str("server.agentId", config.server.agentId);

    // 任务队列: 每个队列一个独立 JZAgent(独立会话), 队列内串行/队列间并发
    cfg.i32("task.queues", config.task.queues);
    cfg.i32("task.maxPending", config.task.maxPending);
    cfg.i32("task.keepAlive", config.task.keepAlive);
    cfg.i32("task.idleRecycleSec", config.task.idleRecycleSec);
    if (config.task.queues < 1)
        config.task.queues = 4;
    if (config.task.queues > 32)
    {
        jzWarning() << "task.queues 过大(>32), 已按 32 处理";
        config.task.queues = 32;
    }
    if (config.managed())
    {
        if (config.server.port <= 0 || config.server.port > 65535)
        {
            error = "server.port 不合法: " + to_string(config.server.port);
            return false;
        }
        if (config.server.agentId.empty())
            config.server.agentId = config.agentName;
    }

    const Json::Value *dirs = cfg.value("terminal.trustedDirs");
    const Json::Value &arr = dirs ? *dirs : Json::Value::nullRef;
    if (!arr.isNull())
    {
        if (!arr.isArray())
        {
            error = "trustedDirs 必须是数组";
            return false;
        }
        for (Json::ArrayIndex i = 0; i < arr.size(); ++i)
        {
            const Json::Value &v = arr[i];
            TrustedDir dir;
            if (v.isString())
            {
                if (!parseTrusted(v.asString(), dir))
                {
                    error = "trustedDirs[" + to_string(i) + "] 目录为空";
                    return false;
                }
                config.trustedDirs.push_back(dir);
            }
            else if (v.isObject())
            {
                JZJsonStream ds(&v);
                if (!ds.readMember("path", dir.path) || dir.path.empty())
                {
                    error = "trustedDirs[" + to_string(i) + "].path 缺失或为空";
                    return false;
                }
                ds.readMemberDefault("writable", dir.writable, false);
                config.trustedDirs.push_back(dir);
            }
            else
            {
                error = "trustedDirs[" + to_string(i) + "] 必须是字符串或对象";
                return false;
            }
        }
    }

    // 标量项的类型错误在这里统一报出去(读的时候只记第一个, 后面不再读)
    if (!cfg.ok())
    {
        error = "配置项有误: " + cfg.error();
        return false;
    }

    // 联网工具跟随权限档位: 严格档禁联网 → 不注册 web_search/web_fetch;
    // 默认/宽松档允许联网 → 注册。配置里显式写了 network.enabled 就不动。
    if (!config.hasNetworkTools)
        config.allowNetworkTools = (config.profile != PermissionProfile::Strict);

    return true;
}

static bool loadConfigFile(const string &path, Json::Value &root, string &error)
{
    ifstream ifs(path, ios::binary);
    if (!ifs)
    {
        error = "配置文件不存在或无法打开: " + path;
        return false;
    }
    stringstream ss;
    ss << ifs.rdbuf();
    Json::Reader reader;
    if (!reader.parse(ss.str(), root))
    {
        error = "配置文件 JSON 解析失败: " + reader.getFormattedErrorMessages();
        return false;
    }
    return true;
}

// ---- 配置文件类型(JZCliConfig / JZConsoleConfig): 现阶段都解析同一套字段到 taskConfig;
//      远期 cli 配置文件只留连接参数时, 这里只改 JZCliConfig 的解析。 ----
bool JZCliConfig::load(const std::string &path, JZCliConfig &out, std::string &error)
{
    Json::Value root;
    if (!loadConfigFile(path, root, error))
        return false;
    return parse(root, out, error);
}

bool JZCliConfig::parse(const Json::Value &root, JZCliConfig &out, std::string &error)
{
    return jzCliParseTaskConfig(root, out.taskConfig, error);
}

const char *JZCliConfig::defaultText()
{
    return jzCliDefaultConfigText();
}

bool JZCliConfig::writeDefault(const std::string &path, std::string &error)
{
    return jzCliWriteDefaultConfig(path, error);
}

bool JZConsoleConfig::load(const std::string &path, JZConsoleConfig &out, std::string &error)
{
    Json::Value root;
    if (!loadConfigFile(path, root, error))
        return false;
    return parse(root, out, error);
}

bool JZConsoleConfig::parse(const Json::Value &root, JZConsoleConfig &out, std::string &error)
{
    return jzCliParseTaskConfig(root, out.taskConfig, error);
}

const char *JZConsoleConfig::defaultText()
{
    return jzCliDefaultConfigText();
}

bool JZConsoleConfig::writeDefault(const std::string &path, std::string &error)
{
    return jzCliWriteDefaultConfig(path, error);
}

// ===========================================================================
// 默认配置(--init 写出的文本)
//   层次化: 顶层只放标识, 其余按 JZCliTaskConfig 的主题归入子对象 —— llm / workspace /
//   tools / runtime / http。子对象内省掉前缀(如 http.bind, 而不是 http.httpBind)。
//   旧配置(全部平铺在顶层, 如 "httpBind")依然可读: 见上面的回落查找。
//   mcp.servers[] 一条 = 一个外部 MCP 服务器(见 JZAgentCli.h 的 JZCliMcpServer):
//     stdio: { "name":"fs", "transport":"stdio", "command":"npx",
//              "args":["-y","@modelcontextprotocol/server-filesystem","E:/work"] }
//     http : { "name":"node1", "transport":"http", "url":"http://127.0.0.1:39000/mcp" }
//   可选字段: toolPrefix(工具名前缀; 空 = 对端 serverName + "__") / timeoutMs / callTimeoutMs。
//   远端工具在启动时挂进 agent(任务开跑后再连上的挂不进去, 要重启进程)。
//   system.extra / system.extraFile = 宿主给的**常驻说明**(拼进 system prompt **一次**; 典型是"玩法任务书"
//   这类整个会话都在场的约束) —— 之后每轮 /task 只叠加新消息, 不用把同一段介绍重复贴; extraFile 相对
//   terminal.rootDir 解析。
// ===========================================================================
static const char *kDefaultConfigJson = R"json({
    "agentName":            "agent_cli",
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

    "server": {
        "host":             "",
        "port":             8090,
        "hubToken":         "",
        "token":            "",
        "agentId":          ""
    },

    "task": {
        "queues":           4,
        "maxPending":       32
    },

    "http": {
        "bind":             "127.0.0.1",
        "port":             8080,
        "token":            "",
        "dir":              ""
    }
}
)json";

const char *jzCliDefaultConfigText()
{
    return kDefaultConfigJson;
}

bool jzCliWriteDefaultConfig(const std::string &path, std::string &error)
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
    ofs << kDefaultConfigJson;
    if (!ofs)
    {
        error = "写入配置文件失败: " + path;
        return false;
    }
    return true;
}
