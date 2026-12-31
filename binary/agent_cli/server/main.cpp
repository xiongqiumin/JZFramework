// JZAgentHttpServer —— agent_cli 管理服务器
//
//   1) 控制面(hub): 等远端 cli 主动连进来, 点名下发 A2A Task;
//   2) 管理一系列 JZAgentCli 实例: 每个作为一个子进程拉起并监管(启停/重启/状态);
//   3) 收集各 agent 的 stdout/stderr 日志, 提供后台网页 + 管理 API 查询。
//
// 配置放在 server.json(默认 exe 同目录, 可用 -c 指定); 命令行只负责:
//   -c 指定配置文件 / --init 生成默认配置 / --check 校验并打印生效配置 / -h 帮助。

#include <stdio.h>
#include <stdlib.h>

#include <csignal>
#include <fstream>
#include <sstream>
#include <string>

#include "JZAgentHttpServer.h"
#include "JZServerExtraTools.h"
#include "JZApplication.h"
#include "JZCliConfigIO.h"   // 内置 agent 与 agent_cli 共用配置解析
#include "JZCommandLineParser.h"
#include "JZCrashReport.h"
#include "JZDir.h"
#include "JZFileInfo.h"
#include "JZJson.h"
#include "JZLog.h"
#include "JZPlatform.h"
#include "JZTimer.h"
#include "JZDebug.h"
#include "JZGlobal.h"        // jzBuildInfo(): -v 输出的构建信息

using namespace std;

// -v 打印的版本号(与 kDefaultConfigJson 里的 "version" 保持一致)。
static const char *kAgentServerVersion = "1.0.0";

// ===========================================================================
// 默认配置(--init 写出的文本)。
//   http.*     后台网页 / 管理 API 的监听地址。
//   http.trustProxy  是否信任反向代理写的 X-Forwarded-For(默认 false = 只认 TCP 对端)。
//              挡在 nginx 后面且端口只对反代可达时才开; 否则客户端能自带这个头伪装 IP,
//              按 IP 的失败封禁(http.auth.*)就形同虚设。
//   http.ssl.* HTTPS 默认开启(单向 TLS, 只加密不认证客户端); 证书路径相对配置文件目录。
//              要跑起来必须先备好 certs/{server.crt,server.key}; 缺文件时 server 直接启动失败,
//              不会退回明文。应用层鉴权是账号密码(users 表 PBKDF2), 见 tools/init_db.py。
//   agents[]   被管理的一系列 agent_cli(各作为一个子进程拉起并监管)。
//   内网穿透不在本进程内: 需要时用独立的 jzfrps / jzfrpc 进程。
// ===========================================================================
static const char *kDefaultConfigJson = R"json({
    "logFile":        "",
    "logRotateDaily": false,
    "dataDir":        "",
    "sitesDir":       "",
    "site": {
        "enabled":          true,
        "maxApps":          8,
        "requestTimeoutMs": 2000,
        "idleSeconds":      120,
        "tscPath":          ""
    },
    "http": {
        "bind":   "127.0.0.1",
        "port":   8088,
        "trustProxy": false,
        "publicBase": "",
        "auth": { "maxFails": 5, "banSeconds": 300 },
        "ssl": {
            "enabled":  true,
            "certFile": "certs/server.crt",
            "keyFile":  "certs/server.key"
        }
    },
    "hub": {
        "bind":  "0.0.0.0",
        "port":  8090,
        "token": ""
    },
    "agents": [
        {
            "name":    "agent-1",
            "enabled": true,
            "args":    ["-c", "agent1.json"],
            "dir":     ""
        }
    ]
}
)json";

// agents[].tools / args: 字符串数组。不是数组 / 项不是字符串就当没配 ——
// server 配置是"能读就读"(与 agent_cli 自己的严格配置不同), 不为一个拼错的数组拒绝启动。
static void readStringArray(const Json::Value &obj, const char *name, std::vector<std::string> &out)
{
    const Json::Value *arr = obj.isMember(name) ? &obj[name] : nullptr;
    if (!arr || !arr->isArray())
        return;
    for (Json::ArrayIndex i = 0; i < arr->size(); ++i)
    {
        // 单项交给 JZJsonStream 读: 不是字符串就跳过这一项(不整段丢弃)
        JZJsonStream s(&(*arr)[i]);
        std::string item;
        s >> item;
        if (!s.isError() && !item.empty())
            out.push_back(item);
    }
}

static string pathJoin(const string &dir, const string &name)
{
    if (dir.empty())
        return name;
    char last = dir.back();
    if (last == '/' || last == '\\')
        return dir + name;
    return dir + "/" + name;
}

// 配置文件所在目录(用于把证书相对路径解析成绝对路径)
static string dirName(const string &path)
{
    size_t p = path.find_last_of("/\\");
    return (p == string::npos) ? string() : path.substr(0, p);
}

// 相对路径按 baseDir 展开; 已经是绝对路径(盘符 / 以 / 或 \ 开头)的原样返回
static string resolvePath(const string &baseDir, const string &path)
{
    if (path.empty())
        return path;
    bool isAbs = path[0] == '/' || path[0] == '\\' ||
                 (path.size() > 1 && path[1] == ':');
    if (isAbs)
        return path;
    return pathJoin(baseDir, path);
}

static string joinStrings(const vector<string> &v, const string &sep)
{
    string out;
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

static bool writeDefaultConfig(const string &path, string &error)
{
    if (JZFileInfo::exists(path))
    {
        error = "配置文件已存在: " + path;
        return false;
    }
    ofstream ofs(path, ios::binary);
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

// ---------------------------------------------------------------------------
// 分层配置取值: 优先 "<group>.<name>", 回落顶层 legacy("<legacy>")。
// ---------------------------------------------------------------------------
static const Json::Value *findMember(const Json::Value &root, const string &group,
                                     const string &name, const string &legacy)
{
    // name 支持 "a.b.c" 多级嵌套(如 http.ssl.enabled -> root["http"]["ssl"]["enabled"])
    if (!group.empty() && root.isMember(group) && root[group].isObject())
    {
        const Json::Value *cur = &root[group];
        size_t start = 0;
        while (true)
        {
            size_t dot = name.find('.', start);
            std::string seg = (dot == std::string::npos)
                ? name.substr(start) : name.substr(start, dot - start);
            if (!cur->isObject() || !cur->isMember(seg))
                break;
            cur = &(*cur)[seg];
            if (dot == std::string::npos)
                return cur;
            start = dot + 1;
        }
    }
    if (!legacy.empty() && root.isMember(legacy))
        return &root[legacy];
    return nullptr;
}

static void readBool(const Json::Value &root, const string &group, const string &name,
                     const string &legacy, bool &out)
{
    const Json::Value *v = findMember(root, group, name, legacy);
    if (v && v->isBool())
        out = v->asBool();
}

static void readInt(const Json::Value &root, const string &group, const string &name,
                    const string &legacy, int &out)
{
    const Json::Value *v = findMember(root, group, name, legacy);
    if (v && v->isNumeric())
        out = v->asInt();
}

static void readString(const Json::Value &root, const string &group, const string &name,
                       const string &legacy, string &out)
{
    const Json::Value *v = findMember(root, group, name, legacy);
    if (v && v->isString())
        out = v->asString();
}

static bool loadConfig(const string &path, JZCliServerConfig &config, string &error)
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
    if (!root.isObject())
    {
        error = "配置文件根必须是 JSON 对象";
        return false;
    }

    // http: 后台网页 / 管理 API
    readString(root, "http", "bind", "httpBind", config.http.bind);
    readInt(root, "http", "port", "httpPort", config.http.port);

    // http.ssl: HTTPS(默认开, 单向 TLS)。证书路径相对配置文件目录。
    readBool(root, "http", "ssl.enabled", "httpSslEnabled", config.http.sslEnabled);
    // 反向代理后面才打开: 客户端 IP 取 X-Forwarded-For 而不是 TCP 对端。
    // 默认关 —— 开着而端口又直接暴露在外 = 谁都能伪造 IP, 按 IP 的失败封禁失效。
    readBool(root, "http", "trustProxy", "httpTrustProxy", config.http.trustProxy);
    // http.publicBase: 对外基址(空 = 按请求 Host 拼)。群信息里的下载链接没有请求上下文,
    // 只有配了它才能给绝对地址; 反代改 Host 时也靠它兜底。
    readString(root, "http", "publicBase", "httpPublicBase", config.http.publicBase);
    while (!config.http.publicBase.empty() &&
           (config.http.publicBase.back() == '/' || config.http.publicBase.back() == '\\'))
        config.http.publicBase.pop_back();
    readInt(root, "http", "auth.maxFails", "httpAuthMaxFails", config.http.authMaxFails);
    readInt(root, "http", "auth.banSeconds", "httpAuthBanSec", config.http.authBanSeconds);
    if (config.http.authMaxFails < 1)
        config.http.authMaxFails = 1;      // 0/负数会让"永远不封"变成"一次就封"的错觉
    if (config.http.authBanSeconds < 0)
        config.http.authBanSeconds = 0;
    readString(root, "http", "ssl.certFile", "httpSslCert", config.http.certFile);
    readString(root, "http", "ssl.keyFile", "httpSslKey", config.http.keyFile);
    // 群聊计费配额: 普通用户每天可 @bot 派活的次数; <=0 = 不限(管理员本来就不限)
    readInt(root, "http", "chat.memberDailyQuota", "httpChatMemberDailyQuota",
            config.http.chatMemberDailyQuota);
    // 群聊单轮时长限制(毫秒): chat 任务超时仍在进行 → 发超时提示(禁工具+总结); <=0 不限
    readInt(root, "http", "chat.turnTimeoutMs", "httpChatTurnTimeoutMs",
            config.http.chatTurnTimeoutMs);
    // bot 上下文新鲜度窗口(小时): 距上一条群消息超过它 → 下一次 @bot 起一代全新上下文;
    // <=0 = 不按时间换(旧行为: 一直累到压缩/手动重置)
    readInt(root, "http", "chat.contextFreshHours", "httpChatContextFreshHours",
            config.http.chatContextFreshHours);
    if (config.http.chatContextFreshHours < 0)
        config.http.chatContextFreshHours = 0;
    // 单聊文件留存天数: dm 空间目录最后一次改动超过这么多天就整目录删掉; <=0 = 永不清理
    readInt(root, "http", "chat.dmFileTtlDays", "httpChatDmFileTtlDays",
            config.http.chatDmFileTtlDays);
    if (config.http.chatDmFileTtlDays < 0)
        config.http.chatDmFileTtlDays = 0;

    if (config.http.certFile.empty())
        config.http.certFile = "certs/server.crt";
    if (config.http.keyFile.empty())
        config.http.keyFile = "certs/server.key";

    const string cfgDir = dirName(path);

    // logFile: 空 = <exeDir>/data/logs; 相对路径按"配置文件所在目录"解析
    if (root.isMember("logFile") && root["logFile"].isString() && !root["logFile"].asString().empty())
        config.logFile = resolvePath(cfgDir, root["logFile"].asString());
    readBool(root, "", "logRotateDaily", "logRotateDaily", config.logRotateDaily);

    // dataDir / sitesDir: 空 = <exeDir>/data 与 <dataDir>/sites; 相对路径按配置文件目录展开
    readString(root, "", "dataDir", "dataDir", config.dataDir);
    readString(root, "", "sitesDir", "sitesDir", config.sitesDir);
    if (!config.dataDir.empty())
        config.dataDir = resolvePath(cfgDir, config.dataDir);
    if (!config.sitesDir.empty())
        config.sitesDir = resolvePath(cfgDir, config.sitesDir);

    // 页面级 server-side JS(体验页动态后端): 见 JZSiteRuntime.h
    readBool(root, "site", "enabled", "siteEnabled", config.site.enabled);
    readInt(root, "site", "maxApps", "siteMaxApps", config.site.maxApps);
    readInt(root, "site", "requestTimeoutMs", "siteRequestTimeoutMs", config.site.requestTimeoutMs);
    readInt(root, "site", "idleSeconds", "siteIdleSeconds", config.site.idleSeconds);
    readString(root, "site", "tscPath", "siteTscPath", config.site.tscPath);
    if (!config.site.tscPath.empty())
        config.site.tscPath = resolvePath(cfgDir, config.site.tscPath);

    config.http.certFile = resolvePath(cfgDir, config.http.certFile);
    config.http.keyFile = resolvePath(cfgDir, config.http.keyFile);

    // hub: 控制面(JZNet), agent_cli 出站连这里 —— 这才是"管远端 cli"的通道,
    //      http.* 只是给人看的网页/API, 两者是两个端口。
    readString(root, "hub", "bind", "hubBind", config.hub.bind);
    readInt(root, "hub", "port", "hubPort", config.hub.port);
    // 单一握手口令(只派生加密密钥): 要与每台 cli 配置里的 server.hubToken 一致; 空 = 明文。
    // "谁可以上线"不在这里, 是应用层 hello 按注册表(data/agents.json)核对每台 cli 自己的 token。
    readString(root, "hub", "token", "hubToken", config.hub.token);
    if (config.hub.port <= 0 || config.hub.port > 65535 || config.hub.port == config.http.port)
    {
        error = "hub.port 不合法(不能等于 http.port): " + to_string(config.hub.port);
        return false;
    }

    // llm: 模型清单(端点 / token / 上下文窗口) + 请求参数。**唯一真源**:
    //   cli 配置文件里不再有 llm 段, 连上 hub 后由 server 经 llmConfig 包下发。
    {
        const Json::Value *llm = findMember(root, "", "llm", "llm");
        if (llm && llm->isObject())
        {
            const Json::Value &models = (*llm)["models"];
            if (models.isArray())
            {
                for (Json::ArrayIndex i = 0; i < models.size(); ++i)
                {
                    const Json::Value &it = models[i];
                    if (!it.isObject())
                        continue;
                    JZJsonStream ms(&it);
                    jz_hub::LlmModel m;
                    ms.readMemberDefault("name", m.name, string());
                    ms.readMemberDefault("url", m.url, string());
                    ms.readMemberDefault("token", m.token, string());
                    ms.readMemberDefault("contextWindow", m.contextWindow, 0);
                    ms.readMemberDefault("thinking", m.thinking, string());
                    ms.readMemberDefault("vision", m.vision, false);
                    ms.readMemberDefault("body", m.body, string());
                    if (m.name.empty() || m.url.empty() || m.contextWindow <= 0)
                    {
                        error = "llm.models[" + to_string((int)i) + "] 必须含 name、url、contextWindow";
                        return false;
                    }
                    config.llm.models.push_back(m);
                }
            }
            readString(root, "llm", "selected", "llmSelected", config.llm.selected);
            readInt(root, "llm", "netTimeoutMs", "llmNetTimeoutMs", config.llm.netTimeoutMs);
            readString(root, "llm", "thinking", "llmThinking", config.llm.thinking);
            const Json::Value &body = (*llm)["body"];
            if (body.isObject())
            {
                Json::FastWriter fw;
                string text = fw.write(body);
                while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                    text.pop_back();
                config.llm.body = text;
            }
        }
    }

    // search: 搜索源配置(**唯一真源**, hello 之后经 searchConfig 包下发)。
    //   sources[] 每源一条: name / type + 该后端自己的任意键; server 不认识各后端专属字段,
    //   把整条源 JSON 文本存进 s.config 下发, **由 cli 端对应后端策略自己解析与校验**
    //   (如 deepseek 的 token、bing 的 setlang/cc、baidu 的 rn 等)。
    //   type 必填: "selfhosted" / "deepseek" / "bing" / "baidu"; sources[] 顺序即尝试顺序。
    //   鉴权凭据只落 server 配置, 不下发到 cli 配置文件。
    {
        const Json::Value *search = findMember(root, "", "search", "search");
        if (search && search->isObject())
        {
            const Json::Value &sources = (*search)["sources"];
            if (sources.isArray())
            {
                for (Json::ArrayIndex i = 0; i < sources.size(); ++i)
                {
                    const Json::Value &it = sources[i];
                    if (!it.isObject())
                        continue;
                    JZJsonStream ms(&it);
                    jz_hub::SearchSource s;
                    ms.readMemberDefault("name", s.name, string());
                    ms.readMemberDefault("url", s.url, string());
                    ms.readMemberDefault("user", s.user, string());
                    ms.readMemberDefault("password", s.password, string());
                    ms.readMemberDefault("insecure", s.insecure, false);
                    ms.readMemberDefault("type", s.type, string());
                    ms.readMemberDefault("token", s.token, string());
                    if (s.name.empty() || s.type.empty())
                    {
                        error = "search.sources[" + to_string((int)i) + "] 必须含 name、type"
                                "（selfhosted / deepseek / bing / baidu）";
                        return false;
                    }
                    Json::FastWriter fw;
                    s.config = fw.write(it);   // 整条源 JSON 交后端策略自己解析
                    config.search.sources.push_back(s);
                }
            }
        }
    }

    // pool: 号池(可选)。配了 accounts 就按任务借号 —— bot / cli 只写模型名,
    //   端点、token、上下文窗口、"是否思考"、"是否支持图片"全部挂在号的模型声明上。
    //   额度单位 = 元(与任务 billing.cost 同口径), <=0 不限。
    {
        const Json::Value *pool = findMember(root, "", "pool", "pool");
        if (pool && pool->isObject())
        {
            readInt(root, "pool", "maxInflight", "poolMaxInflight", config.poolMaxInflight);
            readString(root, "pool", "defaultModel", "poolDefaultModel", config.poolDefaultModel);
            const Json::Value &accs = (*pool)["accounts"];
            if (accs.isArray())
            {
                for (Json::ArrayIndex i = 0; i < accs.size(); ++i)
                {
                    const Json::Value &a = accs[i];
                    if (!a.isObject())
                        continue;
                    JZPoolAccount p;
                    p.name = a.get("name", "").asString();
                    p.provider = a.get("provider", "").asString();
                    p.url = a.get("url", "").asString();
                    p.token = a.get("token", "").asString();
                    p.status = a.get("status", "").asString();
                    p.priority = a.get("priority", 100).asInt();
                    p.quotaDaily = a.get("quotaDaily", 0).asDouble();
                    p.quotaMonthly = a.get("quotaMonthly", 0).asDouble();
                    const Json::Value &ms = a["models"];
                    if (ms.isArray())
                    {
                        for (Json::ArrayIndex k = 0; k < ms.size(); ++k)
                        {
                            const Json::Value &m = ms[k];
                            if (!m.isObject())
                                continue;
                            JZPoolModel pm;
                            pm.name = m.get("name", "").asString();
                            pm.contextWindow = m.get("contextWindow", 0).asInt();
                            pm.thinking = m.get("thinking", "auto").asString();
                            pm.vision = m.get("vision", false).asBool();
                            pm.body = m.get("body", "").asString();
                            p.models.push_back(pm);
                        }
                    }
                    if (!p.name.empty())
                        config.poolAccounts.push_back(p);
                }
            }
        }
    }

    // agents[]: 被管理的一系列 agent_cli
    const Json::Value *agents = findMember(root, "", "agents", "agents");
    if (agents && agents->isArray())
    {
        for (Json::ArrayIndex i = 0; i < agents->size(); ++i)
        {
            const Json::Value &a = (*agents)[i];
            if (!a.isObject())
                continue;
            JZCliServerAgentConfig ac;
            JZJsonStream as(&a);
            as.readMemberDefault("name", ac.name, string());
            as.readMemberDefault("enabled", ac.enabled, true);
            as.readMemberDefault("dir", ac.dir, string());
            readStringArray(a, "tools", ac.tools);
            readStringArray(a, "args", ac.args);
            if (!ac.name.empty())
                config.agents.push_back(ac);
        }
    }

    return true;
}

static void printConfig(const string &configPath, const JZCliServerConfig &config)
{
    // 打到 stderr: stdout 留给将来扩展(如 ACP 通道)
    jzStdout("配置文件: %s\n", configPath.c_str());
    jzStdout("  角色      agent_cli 管理服务器(控制面 + 后台网页 + agent 监管)\n");

    // http 网页 / API(HTTPS 只加密; /api/* 由账号密码 + 会话 token 鉴权)
    jzStdout("  网页      %s://%s:%d\n",
            config.http.sslEnabled ? "https" : "http", config.http.bind.c_str(),
            config.http.port);
    if (config.http.sslEnabled)
    {
        jzStdout("    TLS     证书=%s[%s]  私钥=%s[%s]  单向(不认证客户端)\n",
                config.http.certFile.c_str(), JZFileInfo::exists(config.http.certFile) ? "在" : "缺失",
                config.http.keyFile.c_str(), JZFileInfo::exists(config.http.keyFile) ? "在" : "缺失");
    }
    else
        jzStdout("    ⚠ HTTPS 已关闭: 明文 HTTP(仅限完全可信的隔离网络)\n");
    {
        // ⚠ 先拼成 std::string 再 .c_str(): 三元表达式两支类型不同(const char* / string)
        //   会统一成 std::string, 直接把 string 交给 %s 就是未定义行为(实测打出乱码)。
        const string auth = "账号密码(users 表 PBKDF2; 随机 session token 只做缓存, cookie jz_user; "
                            "来源: cookie / X-JZ-Token / Bearer; "
                            "登录失败 5 分钟内 " + std::to_string(config.http.authMaxFails) +
                            " 次封 " + std::to_string(config.http.authBanSeconds) + " 秒)";
        jzStdout("    鉴权     %s\n", auth.c_str());
    }
    // 客户端 IP 从哪来: 决定"按 IP 的失败封禁"是否可信
    jzStdout("    客户端IP %s\n", config.http.trustProxy
            ? "取自 X-Forwarded-For(确认端口只对反向代理可达, 否则可被伪造)"
            : "TCP 对端(不信任 X-Forwarded-For)");
    jzStdout("    对外基址 %s\n", config.http.publicBase.empty()
            ? "(未配置: 按请求 Host 现拼)"
            : config.http.publicBase.c_str());

    // 控制面(agent_cli 出站连这里)
    jzStdout("  控制面    hub(JZNet) %s:%d  hub.token=%s  接入凭据=每台 cli 独立 token(管理台注册)\n",
            config.hub.bind.c_str(), config.hub.port,
            config.hub.token.empty() ? "(无: 明文传输)" : "(已启用)");

    // 日志: 目录 + 固定文件名(Server.log); 按天轮转时是 Server-yyyyMMdd.log
    jzStdout("  日志      %s/Server%s.log%s\n",
            jzLogDirOf(config.logFile, JZPlatform::applicationDirPath() + "/data/logs").c_str(),
            config.logRotateDaily ? "-yyyyMMdd" : "",
            config.logRotateDaily ? "  (按天轮转)" : "");

    // agents
    if (config.agents.empty())
        jzStdout("  Agents    无(不管理任何 agent_cli)\n");
    else
    {
        jzStdout("  Agents    %d 个:\n", (int)config.agents.size());
        for (const auto &ac : config.agents)
            jzStdout("    - %s  %s  [inproc] %s%s\n", ac.name.c_str(),
                    ac.enabled ? "[自启]" : "[手动]",
                    ac.args.empty() ? "(默认 cli.json)" : "",
                    ac.args.empty() ? "" : joinStrings(ac.args, " ").c_str());
    }
}

// Debug CRT 的断言默认是**弹窗**(Abort/Retry/Ignore): 服务进程没人去点, 弹出来就是"卡住",
// 也看不到报告。这里默认改成写 stderr(会进 Server 日志), 需要弹窗时设 JZ_ASSERT_MODE=window。
// (2026-12 起改由 JZPlatform::disableErrorDialogs() 统一做: JZApplication 构造时已自动调用,
//  server 不需要再自己装一遍。)
int main(int argc, char *argv[])
{
    // JZApplication 构造时已经会自动调一次(见 JZPlatform::disableErrorDialogs), 这里提前再调一次
    // 是为覆盖"JZApplication 还没构造"的那一段: main 开头的命令行解析/版本打印若断言,
    // 服务进程也只会写 stderr 退出, 不弹窗卡住(幂等, 多调一次无害)。
    JZPlatform::disableErrorDialogs();

    JZCommandLineParser parser;
    parser.setDescription("JZAgentHttpServer - agent_cli 管理服务器(控制面 + 管理台)\n");

    string cmdConfig;
    parser.addOption(JZCommandLineOption("--config", "-c",
        "配置文件路径(默认 exe 同目录 server.json)"), &cmdConfig);

    bool cmdInit = false;
    parser.addOption(JZCommandLineOption("--init", "",
        "生成默认 server.json 后退出(不启动)"), &cmdInit);

    bool cmdCheck = false;
    parser.addOption(JZCommandLineOption("--check", "",
        "校验配置并打印生效配置后退出(不启动)"), &cmdCheck);

    bool cmdVersion = false;
    parser.addOption(JZCommandLineOption("--version", "-v",
        "打印版本与构建信息后退出(不需要配置文件)"), &cmdVersion);

    if (!parser.parse(argc, argv))
        return 1;

    // -v 放在读配置之前: 配置缺/路径错时也要能看出版本
    if (cmdVersion)
    {
        printf("agent_cli_server %s\n  %s\n", kAgentServerVersion, jzBuildInfo());
        return 0;
    }

    // 早于所有 jzStdout/jzStderr: JZLogManager 继承 JZObject, 首次构造需要 jzApp 已就绪
    JZApplication app;

    string configPath = cmdConfig.empty()
        ? pathJoin(JZPlatform::applicationDirPath(), "server.json")
        : cmdConfig;

    if (cmdInit)
    {
        string err;
        if (!writeDefaultConfig(configPath, err))
        {
            jzStdout("%s\n", err.c_str());
            return 1;
        }
        jzStdout("已生成默认配置文件: %s\n", configPath.c_str());
        return 0;
    }

    JZCliServerConfig config;
    string err;
    if (!loadConfig(configPath, config, err))
    {
        jzStdout("%s\n", err.c_str());
        return 1;
    }

    if (cmdCheck)
    {
        printConfig(configPath, config);
        return 0;
    }

    // 崩溃报告: 符号化堆栈 + minidump 写到 <exe目录>/crash/, 同时打到 stderr。
    // 之前没有它时, 崩溃只能从 WER 里看到 "MSVCP140D.dll + 0x2299c" 这种 dll 偏移, 定位不了。
    JZCrashReportManager::instance()->init([](const JZCrashReport &rpt) {
        jzStderr("[crash] %s\n%s\n", rpt.msg.c_str(), rpt.stack.c_str());
        fflush(stderr);
    });

    // 日志: General 模块落盘到 <logFile目录或 exeDir/data/logs>/Server.log。
    // logFile 一律按**目录**解释(与 agent_cli / agent_node 同一口径, 见 jzLogDirOf):
    // 老配置里写了 data/server.log 这种完整文件名也认, 只取目录。
    // 之前 server 根本没初始化 JZLogManager, 所有 jzInfo/jzWarning 全是空转 ——
    // 排查"任务下发/续会话/agent 上下线"时什么都看不到。
    {
        const string logDir = jzLogDirOf(config.logFile,
                                         JZPlatform::applicationDirPath() + "/data/logs");
        JZDir().mkpath(logDir);

        JZLogConfig lc;
        lc.shouldPrintTime = true;
        lc.logPath = logDir;
        lc.rotateDaily = config.logRotateDaily;
        JZLogManager::instance()->setConfig(lc);

        JZLogModuleConfig general;
        general.name = "Server";                       // 落到 Server.log / Server-yyyyMMdd.log
        general.type = JZLogModuleConfig::File;
        JZLogManager::instance()->setModuleConfig(LogModule_General, general);

        // inproc 的 cli 与本进程共用 JZLog: 它的回合诊断(LogModule_Agent)也落这里。
        // ⚠ logPath 是进程级全局量, 所以 inproc cli 的日志与 Server.log 同目录 ——
        //    配置里各 cli 的 logFile 只对"独立进程模式"有意义。
        if (!config.agents.empty())
        {
            JZLogModuleConfig agentLog;
            agentLog.name = "Agent";                   // 落到 Agent.log / Agent-yyyyMMdd.log
            agentLog.type = JZLogModuleConfig::File;
            JZLogManager::instance()->addModule(LogModule_Agent, agentLog);
            JZLogManager::instance()->setModuleConfig(LogModule_Agent, agentLog);
        }
    }

    // 优雅退出: SIGTERM/SIGINT 不要直接死进程 —— 那样 C++ 析构不跑, 被托管的 agent_cli
    // 会变孤儿(实测孤儿还会带着同一个 agentId 反复重连, 和重启后的新进程互相顶替, 一秒一次)。
    // 这里信号处理器只置一个标志(异步信号安全), 由事件循环里的定时器转成 app.quit():
    // 正常退出后 JZAgentHttpServer / JZProcess 的析构会把子进程整棵树收掉。
    static volatile sig_atomic_t g_stopRequest = 0;
    std::signal(SIGTERM, [](int) { g_stopRequest = 1; });
    std::signal(SIGINT, [](int) { g_stopRequest = 1; });
    {
        JZTimer *watch = new JZTimer();
        connect(&watch->sigTimeout, []()
                {
                    if (!g_stopRequest)
                        return;
                    g_stopRequest = 0;
                    jzInfo() << "收到退出信号, 正在停止托管的 agent...";
                    jzApp->quit();
                });
        watch->start(200);
    }

    JZAgentHttpServer server;
    // 注册内部 worker 可用的 server_* 工具工厂(异步代理, 只在 agents[].tools[] 里列出才挂载)。
    jzRegisterServerExtraTools(&server);
    if (!server.init(config, err))
    {
        jzStdout("%s\n", err.c_str());
        return 1;
    }

    // 控制面 + 后台网页/API + 拉起 enabled 的 agent。
    // 端口没起来(占用 / bind 地址不对)就当启动失败退出: 半死不活的进程最难查 ——
    // 看起来"在跑", 实际上谁也连不上, HTTPS 下还会被误判成证书问题。
    string startError;
    if (!server.start(startError))
    {
        jzStdout("%s\n", startError.c_str());
        return 1;
    }

    jzStdout("JZAgentHttpServer 就绪: %s=%s:%d  hub=%s:%d  agents=%d",
            config.http.sslEnabled ? "https" : "http", config.http.bind.c_str(), config.http.port,
            config.hub.bind.c_str(), config.hub.port, (int)config.agents.size());

    const int ret = app.exec();
    jzUnregisterServerExtraTools();
    return ret;
}
