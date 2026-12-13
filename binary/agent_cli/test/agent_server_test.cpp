// agent_server_test —— 用 benchmark/server 的同一套用例评测「群聊 -> 派活 -> bot 回复」完整链路
//
// 与 agent_cli_test 的差别: agent_cli_test 是**进程内** JZAgentCli 直连模型(不走 server);
// 本程序评测的是 **server 端完整链路**, 和真实部署一模一样:
//   1) 初始化数据库(init_db.py 建管理员账号 + chat.db/tasks.db);
//   2) 拉起真实的 agent_cli_server 进程(配置 agents[] 用源码引用 JZInprocCli 内置 bot);
//   3) 通过 server 的 HTTP 管理 API: 登录管理员 -> 建群聊 -> 把 bot 拉进群 ->
//      生成邀请码 -> 客户自助注册 -> 把客户拉进群;
//   4) 客户在群里 @bot 发消息(用例 prompt 就是客户说的内容);
//   5) 轮询群消息直到 bot 回复, 用用例的 expect.contains 验证回复;
//   6) 杀 server 进程, 清理临时目录, 进入下一个用例。
//
// 配置(命令行 / 环境变量):
//   --modelUrl / --modelName / --modelToken   大模型接入(缺省读 exe 同目录的 test_llm.json)
//   --data    评测集目录(缺省 <本 exe 同目录>/data/agent_server_test)
//   --cases   逗号分隔的用例名/通配符, 仅跑匹配的(可多个; 标准通配符 * ?，'.' 为普通字符)
//   --server  agent_cli_server.exe 全路径(缺省从 build 目录探测)
//   --no-color   关闭 ANSI 彩色输出
//
// 退出码: 0=全部用例通过; 1=有失败; 2=前置条件缺失(模型未配置 / server exe 找不到 / 评测集加载失败)。
// ⚠ 需要真实模型(bot 回复由真 LLM 生成), 不进 ctest 快速回归, 只手动跑:
//   cd build/test/bin/<配置>
//   agent_server_test.exe --cases 'server_hello' --no-color

#define _CRT_SECURE_NO_WARNINGS

#include <cstdio>
#include <cctype>
#include <functional>
#include <sstream>
#include <string>
#include <vector>
#include <fstream>
#include <map>
#include <algorithm>

#include "JZApplication.h"
#include "json/json.h"
#include "JZByteArray.h"
#include "JZDebug.h"
#include "JZDir.h"
#include "JZElapsedTimer.h"
#include "JZEventLoop.h"
#include "JZFileInfo.h"
#include "JZPlatform.h"
#include "JZProcess.h"
#include "JZTimer.h"
#include "JZUuid.h"
#include "JZStd.h"
#include "JZCommandLineParser.h"
#include "tool/JZCodeTools.h"   // codeNormalizePath(路径规范化)
#include "JZNet/JZNetworkAccessManager.h"
#include "judge_agent.h"        // 页面设计打分(进程内类, 不再是独立 exe)
#include "JZAgent.h"            // JZAgentConfig(judge 打分模型配置)
#include "JZNet/JZNetworkReply.h"
#include "JZNet/JZNetworkRequest.h"
#include "JZNet/JZTcpServer.h"

#ifdef _WIN32
extern "C" {
__declspec(dllimport) void *__stdcall GetStdHandle(unsigned long nStdHandle);
__declspec(dllimport) int  __stdcall GetConsoleMode(void *hConsoleHandle, unsigned long *lpMode);
__declspec(dllimport) int  __stdcall SetConsoleMode(void *hConsoleHandle, unsigned long dwMode);
}
#endif

namespace
{

const unsigned long kStdOutputHandle = (unsigned long)-11;
const unsigned long kVirtualTerminal = 0x0004;
bool g_colorEnabled = false;

bool enableConsoleColor()
{
#ifdef _WIN32
    void *out = GetStdHandle(kStdOutputHandle);
    if (!out) return false;
    unsigned long mode = 0;
    if (!GetConsoleMode(out, &mode)) return false;
    if (!SetConsoleMode(out, mode | kVirtualTerminal)) return false;
    return true;
#else
    return true;
#endif
}

const char *clr(const char *ansi) { return g_colorEnabled ? ansi : ""; }
const char *CLR_RESET  = "\033[0m";
const char *CLR_GRAY   = "\033[90m";
const char *CLR_GREEN  = "\033[32m";
const char *CLR_RED    = "\033[31m";
const char *CLR_YELLOW = "\033[33m";

static std::string sec1(int64_t ms)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%.1f", ms / 1000.0);
    return std::string(buf);
}

// ---- 用例定义(benchmark/data 对齐; 另加 judge = 页面设计打分标准, 后续接入) ----
struct ServerCase
{
    std::string name;
    std::string prompt;       // 客户在群里 @bot 时说的话
    int maxAttempts = 3;
    int timeoutMs = 30000;
    std::string expectContains;
    std::string expectEquals;
    bool expectCaseInsensitive = false;
    // 续跑提示: 上一轮没成功(超时没回复 / 回复不符)时, 用它当客户的新消息再催一次,
    // 仍在同一个群里、同一个 bot 上下文里继续, 不重开环境。
    std::string retryHint;
    // setup 脚本: 相对用例 json 所在目录, 环境就绪后、C++ 提交 case.prompt 前同步执行。
    // 参数与 agent_cli_test 同语义, 另注入本用例的 server/token/channel/bot 现场。
    std::string setup;
    std::string verifyCmd;    // 页面产物验证(后续接入); 为空 = 不做产物检查
    std::string judge;        // 评分标准(后续接入)
    std::string sourceDir;
    // 给 bot 开终端工具: 只有需要"让 bot 忙起来"的用例(插队/停止执行)才打开 ——
    // 默认关着, 评测里的 bot 不该随手跑命令改机器。
    bool allowTerminal = false;
    // 不接模型: 只起 server + 建群, 然后直接跑 verify(纯 HTTP 冒烟: 群文件/权限这类
    // 与 LLM 无关的链路)。这类用例不要求 prompt, 也不重试(没有 bot 可催)。
    bool noLlm = false;
};

static bool parseCaseObject(const Json::Value &root, const std::string &src, ServerCase &c)
{
    if (!root.isObject())
    {
        jzWarning().nospace() << "[评测集] 不是 JSON 对象，跳过: " << src;
        return false;
    }
    c.name = root.isMember("name") && root["name"].isString()
                 ? root["name"].asString() : src;
    c.prompt = root.isMember("prompt") && root["prompt"].isString()
                   ? root["prompt"].asString() : "";
    c.maxAttempts = root.isMember("maxAttempts") ? root["maxAttempts"].asInt() : 3;
    c.timeoutMs = (root.isMember("timeout") ? root["timeout"].asInt() : 30) * 1000;
    c.setup = (root.isMember("setup") && root["setup"].isString())
                  ? root["setup"].asString() : "";
    c.verifyCmd = (root.isMember("verify") && root["verify"].isString())
                      ? root["verify"].asString() : "";
    c.judge = (root.isMember("judge") && root["judge"].isString())
                  ? root["judge"].asString() : "";
    c.retryHint = (root.isMember("retryHint") && root["retryHint"].isString())
                      ? root["retryHint"].asString() : "";
    c.allowTerminal = root.isMember("allowTerminal") && root["allowTerminal"].asBool();
    c.noLlm = root.isMember("noLlm") && root["noLlm"].asBool();
    {
        std::string s = src;
        size_t p = s.find_last_of("/\\");
        c.sourceDir = (p == std::string::npos) ? std::string(".") : s.substr(0, p);
    }
    if (root.isMember("expect") && root["expect"].isObject())
    {
        const Json::Value &exp = root["expect"];
        if (exp.isMember("contains") && exp["contains"].isString())
            c.expectContains = exp["contains"].asString();
        if (exp.isMember("equals") && exp["equals"].isString())
            c.expectEquals = exp["equals"].asString();
        if (exp.isMember("caseInsensitive"))
            c.expectCaseInsensitive = exp["caseInsensitive"].asBool();
    }
    if (c.noLlm && c.verifyCmd.empty())
    {
        jzWarning().nospace() << "[评测集] noLlm 用例必须给 verify(不派活就没有别的判据)，跳过: " << src;
        return false;
    }
    if (c.prompt.empty() && !c.noLlm)
    {
        jzWarning().nospace() << "[评测集] 用例缺少 prompt，跳过: " << src;
        return false;
    }
    return true;
}

static bool parseCaseText(const std::string &rawText, const std::string &src, ServerCase &c)
{
    std::string text = rawText;
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(text, root))
    {
        jzWarning().nospace() << "[评测集] 解析失败: " << src;
        return false;
    }
    return parseCaseObject(root, src, c);
}

static std::string parentDirOf(const std::string &path)
{
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? "." : path.substr(0, p);
}

static bool loadIndex(const std::string &indexPath, const std::string &baseDir,
                      std::vector<ServerCase> &out, std::string &err)
{
    std::ifstream in(indexPath, std::ios::binary);
    if (!in)
    {
        err = "无法打开评测集索引: " + indexPath;
        return false;
    }
    std::string line;
    while (std::getline(in, line))
    {
        size_t a = line.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) continue;
        size_t b = line.find_last_not_of(" \t\r\n");
        std::string trimmed = line.substr(a, b - a + 1);
        Json::Value idx;
        Json::Reader reader;
        if (!reader.parse(trimmed, idx)) continue;
        std::string rel;
        bool enabled = true;
        if (idx.isString()) rel = idx.asString();
        else if (idx.isObject())
        {
            if (idx.isMember("file") && idx["file"].isString()) rel = idx["file"].asString();
            if (idx.isMember("enabled")) enabled = idx["enabled"].asBool();
        }
        if (rel.empty() || !enabled) continue;
        std::string casePath = rel;
        if (!JZDir::isAbsolutePath(rel)) casePath = baseDir + "/" + rel;
        if (!JZFileInfo::exists(casePath)) continue;
        std::ifstream fin(casePath, std::ios::binary);
        if (!fin) continue;
        std::stringstream ss;
        ss << fin.rdbuf();
        ServerCase c;
        if (parseCaseText(ss.str(), casePath, c)) out.push_back(std::move(c));
    }
    if (out.empty()) { err = "索引中无可用用例"; return false; }
    return true;
}

static bool loadCases(const std::string &dataDir, std::vector<ServerCase> &out, std::string &err)
{
    if (!JZFileInfo::exists(dataDir))
    {
        err = "评测集路径不存在: " + dataDir;
        return false;
    }
    JZFileInfo dirInfo(dataDir);
    if (dirInfo.isDir())
    {
        std::string index = dataDir + "/cases.jsonl";
        if (JZFileInfo::exists(index))
            return loadIndex(index, dataDir, out, err);
        err = "评测集目录缺少 cases.jsonl 索引: " + dataDir;
        return false;
    }
    if (dataDir.size() >= 6 && dataDir.compare(dataDir.size() - 6, 6, ".jsonl") == 0)
        return loadIndex(dataDir, parentDirOf(dataDir), out, err);
    err = "评测集路径必须是目录或 .jsonl 索引文件: " + dataDir;
    return false;
}

static std::string lastDirName(const std::string &path)
{
    std::string s = path;
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    size_t pos = s.find_last_of('/');
    return pos == std::string::npos ? s : s.substr(pos + 1);
}

static std::string findUnder(const std::string &baseDir, const std::vector<std::string> &names)
{
    static const char *kSubs[] = { "/binary/bin/Release", "/binary/bin/Debug",
                                   "/bin/Release", "/bin/Debug", "" };
    std::string base = baseDir;
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    if (base.empty()) return std::string();
    for (const std::string &name : names)
        for (int k = 0; k < (int)(sizeof(kSubs) / sizeof(kSubs[0])); k++)
        {
            std::string cand = base + kSubs[k] + "/" + name;
            if (JZFileInfo::exists(cand))
                return codeNormalizePath(cand);
        }
    return std::string();
}

static std::string detectProgram(const std::string &nameNoExt)
{
    std::vector<std::string> names;
    names.push_back(nameNoExt + ".exe");
    names.push_back(nameNoExt);
    JZDir dir(JZPlatform::applicationDirPath());
    std::string exeDir = dir.path();
    for (int level = 0; level < 12; level++)
    {
        if (lastDirName(dir.path()) == "build")
            return findUnder(dir.path(), names);
        if (!dir.cdUp()) break;
    }
    return findUnder(exeDir, names);
}

// ---- 大模型接入: 一律从 exe 同目录的 test_llm.json 读 ----
static std::string llmConfigPath()
{
    JZDir dir(JZPlatform::applicationDirPath());
    return dir.path() + "/test_llm.json";
}

struct TestLlm
{
    std::string url;
    std::string name;
    std::string token;
    int contextWindow = 160000;
};

static bool loadLlmConfigFile(TestLlm &out, std::string &err)
{
    std::ifstream in(llmConfigPath(), std::ios::binary);
    if (!in)
    {
        err = "没有模型配置文件: " + llmConfigPath();
        return false;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(text, root) || !root.isObject())
    {
        err = "test_llm.json 解析失败: " + llmConfigPath();
        return false;
    }
    const Json::Value &g = (root["llm"].isObject() ? root["llm"] : root);
    auto str = [&g, &root](const char *key) -> std::string {
        if (g[key].isString()) return g[key].asString();
        if (root[key].isString()) return root[key].asString();
        return std::string();
    };
    auto num = [&g, &root](const char *key, int def) -> int {
        if (g[key].isInt()) return g[key].asInt();
        if (root[key].isInt()) return root[key].asInt();
        return def;
    };
    out.url = str("url");
    out.name = str("name");
    out.token = str("token");
    out.contextWindow = num("contextWindow", out.contextWindow);
    if (out.url.empty() || out.name.empty())
    {
        err = "test_llm.json 缺 url 或 name: " + llmConfigPath();
        return false;
    }
    return true;
}

static bool probeProgramRunnable(const std::string &name)
{
#ifdef _WIN32
    std::string probe = "\"" + name + "\" --version > nul 2>&1";
    FILE *f = _popen(probe.c_str(), "r");
#else
    std::string probe = "\"" + name + "\" --version > /dev/null 2>&1";
    FILE *f = popen(probe.c_str(), "r");
#endif
    if (!f) return false;
    char buf[256];
    while (std::fgets(buf, sizeof(buf), f)) { }
#ifdef _WIN32
    return _pclose(f) == 0;
#else
    return pclose(f) == 0;
#endif
}

static std::string detectPython()
{
    const char *cands[] = { "python3", "python", "py -3" };
    for (const char *c : cands)
    {
        std::string s = c;
        std::string name = s.substr(0, s.find(' '));
        if (probeProgramRunnable(name)) return s;
    }
    return std::string();
}

// ---- 空闲端口探测: 连续两个端口都绑定成功才算一组(http, hub) ----
static bool probePortPair(int base, int &httpPort, int &hubPort)
{
    for (int p = base; p < base + 400; p += 2)
    {
        JZTcpServer a, b;
        bool okA = a.listen("127.0.0.1", p);
        bool okB = b.listen("127.0.0.1", p + 1);
        bool both = okA && okB;
        if (both)
        {
            httpPort = a.port();
            hubPort = b.port();
        }
        a.close();
        b.close();
        if (both && httpPort > 0 && hubPort > 0) return true;
    }
    return false;
}

// ---- HTTP JSON 客户端(异步, 事件循环驱动) ----
class HttpJson : public JZObject
{
public:
    typedef std::function<void(int status, const Json::Value &json, const std::string &err)> Done;

    HttpJson(JZNetworkAccessManager *mgr, JZObject *parent)
        : JZObject(parent), m_mgr(mgr)
    {
    }

    void get(const std::string &url, const std::string &token, int timeoutMs, Done cb)
    {
        JZNetworkRequest req(url);
        req.setHeader(JZNetworkRequest::AcceptEncodingHeader, "identity");
        if (!token.empty())
            req.setHeader(JZNetworkRequest::AuthorizationHeader, "Bearer " + token);
        send(req, JZByteArray(), timeoutMs, cb);
    }

    void post(const std::string &url, const std::string &token, const Json::Value &body,
              int timeoutMs, Done cb)
    {
        JZNetworkRequest req(url);
        req.setHeader(JZNetworkRequest::ContentTypeHeader, "application/json");
        req.setHeader(JZNetworkRequest::AcceptEncodingHeader, "identity");
        if (!token.empty())
            req.setHeader(JZNetworkRequest::AuthorizationHeader, "Bearer " + token);
        Json::FastWriter writer;
        std::string js = writer.write(body);
        JZByteArray payload(js.data(), (int)js.size());
        send(req, payload, timeoutMs, cb);
    }

private:
    void send(const JZNetworkRequest &req, const JZByteArray &body, int timeoutMs, Done cb)
    {
        JZNetworkReply *reply = body.isEmpty() ? m_mgr->get(req) : m_mgr->post(req, body);
        if (!reply)
        {
            cb(0, Json::Value(Json::nullValue), "无法发起 HTTP 请求");
            return;
        }
        reply->setTimeOut(timeoutMs > 0 ? timeoutMs : 10000);
        connect(&reply->sigFinished, this, [this, reply, cb]() {
            int st = reply->httpStatusCode();
            JZByteArray data = reply->readAll();
            std::string text = str_fromLocal(data);
            Json::Value j;
            Json::Reader reader;
            if (!reader.parse(text, j))
                j = Json::Value(Json::nullValue);
            std::string err = reply->errorString();
            cb(st, j, err);
            reply->deleteLater();
        });
    }

    JZNetworkAccessManager *m_mgr;
};

const char *kAdminUser = "admin";
const char *kAdminPass = "admin-test-123456";

static void replaceAll(std::string &s, const std::string &from, const std::string &to)
{
    if (from.empty())
        return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos)
    {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

static std::string readFileText(const std::string &path, bool *ok)
{
    std::ifstream ifs(path, std::ios::binary);
    std::stringstream ss;
    ss << ifs.rdbuf();
    if (ok)
        *ok = !ifs.fail();
    return ss.str();
}

static std::string jsonErr(int st, const Json::Value &j, const std::string &err)
{
    std::string s;
    if (st > 0) s = "HTTP " + std::to_string(st);
    if (!err.empty()) { if (!s.empty()) s += ", "; s += err; }
    if (j.isObject() && j.get("error", "").isString() && !j["error"].asString().empty())
    {
        if (!s.empty()) s += "; ";
        s += j["error"].asString();
    }
    return s;
}

// ---- 单用例结果 ----
struct CaseResult
{
    std::string name;
    bool passed = false;
    std::string lastStatus;
    std::string lastError;
    std::string replyText;
    int64_t llmMs = 0;      // @bot 发出到收到回复(多轮续跑累加)
    int rounds = 1;         // 实际跑了几轮(1=首轮通过; >1 说明靠续跑反馈才过)
    std::string verifyOutput;  // 页面产物 verify 脚本输出
    double judgeScore = -1.0;  // -1 = 未打分(纯对话用例)
    std::string judgeComment;
    int64_t judgeMs = 0;
};

// ---------------------------------------------------------------------------
// ServerCaseRunner —— 单用例的完整群聊链路状态机
// ---------------------------------------------------------------------------
class ServerCaseRunner : public JZObject
{
public:
    ServerCaseRunner(JZEventLoop *loop, JZNetworkAccessManager *mgr, const std::string &serverExe,
                     const std::string &initDbPy, const std::string &pythonCmd,
                     const std::string &dataDir, const TestLlm &llm)
        : JZObject(nullptr), m_loop(loop), m_mgr(mgr), m_serverExe(serverExe),
          m_initDbPy(initDbPy), m_pythonCmd(pythonCmd), m_dataDir(dataDir), m_llm(llm)
    {
        m_http = new HttpJson(mgr, this);
        m_pollTimer = new JZTimer(this);
        m_judge = new JZJudgeAgent(this);
        connect(&m_pollTimer->sigTimeout, this, [this]() { onPollTick(); });
    }

    void setCases(const std::vector<ServerCase> &cases) { m_cases = cases; }

    void run()
    {
        if (m_cases.empty())
        {
            jzError() << "没有可运行的用例";
            m_loop->quit();
            return;
        }
        m_benchTimer.start();
        m_idx = 0;
        startCase(0);
    }

private:
    // ---- 用例启动: 临时目录 + 端口 + init_db + 配置 + server 进程 ----
    void startCase(size_t i)
    {
        m_case = m_cases[i];
        m_result = CaseResult{};
        m_result.name = m_case.name;
        m_round = 1;
        m_adminToken.clear();
        m_customerToken.clear();
        m_customerName.clear();
        m_channelId.clear();
        m_spaceId.clear();
        m_botKey.clear();
        m_botName.clear();
        m_customerId.clear();
        m_replySeq = 0;
        m_botReplySeen = false;
        m_pollPhase = 0;
        m_startPhase = 0;
        m_verifyOutput.clear();
        m_verifyOk = false;
        m_judgeScore = -1.0;
        m_judgeComment.clear();
        m_judgeMs = 0;

        m_caseDir = JZPlatform::applicationTmpPath() + "/agent_server_test_" +
                    JZUuid::createUuid().toString();
        // 页面用例: bot 工作目录等建完 bot 才知道(server 按 users.id 派生 bots/<id>)
        m_botDir.clear();
        JZDir().mkpath(m_caseDir + "/data");
        JZDir().mkpath(m_caseDir + "/sites");
        JZDir().mkpath(m_caseDir + "/logs");
        JZDir().mkpath(m_caseDir + "/ws");

        if (!probePortPair(18200, m_httpPort, m_hubPort))
        {
            failCase("无法找到空闲端口对(http+hub)");
            return;
        }
        jzDebug().nospace() << clr(CLR_YELLOW) << "==== 用例[" << m_case.name
                            << "] 开始 (root=" << m_caseDir << ", http=" << m_httpPort
                            << ", hub=" << m_hubPort << ") ====" << clr(CLR_RESET);

        std::string perr;
        if (!runInitDb(perr)) { failCase("init_db 失败: " + perr); return; }
        if (!writeConfigs(perr)) { failCase("写配置失败: " + perr); return; }

        m_server = new JZProcess(this);
        m_server->setStandardOutputFile(m_caseDir + "/logs/server.out.txt", JZProcess::Truncate);
        m_server->setStandardErrorFile(m_caseDir + "/logs/server.out.txt", JZProcess::Append);
        if (!m_server->start(m_serverExe, { "-c", m_caseDir + "/server.json" }))
        {
            failCase("无法启动 agent_cli_server: " + m_server->lastStartError());
            return;
        }
        jzDebug().nospace() << clr(CLR_GRAY) << "[server_test] server 进程已启动: "
                            << m_serverExe << " -c " << m_caseDir << "/server.json" << clr(CLR_RESET);

        m_httpBase = "http://127.0.0.1:" + std::to_string(m_httpPort);
        m_stepDeadline = JZPlatform::getTickCountMs() + 60000;
        m_pollTimer->start(500);
    }

    bool runInitDb(std::string &err)
    {
        if (m_pythonCmd.empty())
        {
            err = "找不到 python 解释器(python3/python/py), 无法初始化账号库";
            return false;
        }
        std::string py = m_pythonCmd;
        if (py.size() >= 2 && py.front() == '"' && py.back() == '"')
            py = py.substr(1, py.size() - 2);
        std::vector<std::string> parts;
        {
            size_t i = 0, n = py.size();
            while (i < n)
            {
                while (i < n && (py[i] == ' ' || py[i] == '\t')) i++;
                if (i >= n) break;
                size_t j = i;
                while (j < n && py[j] != ' ' && py[j] != '\t') j++;
                parts.push_back(py.substr(i, j - i));
                i = j;
            }
        }
        std::string program = parts.empty() ? std::string("python") : parts[0];
        std::vector<std::string> args(parts.begin() + 1, parts.end());
        args.push_back(m_initDbPy);
        args.push_back("--data");      args.push_back(m_caseDir + "/data");
        args.push_back("--name");      args.push_back(kAdminUser);
        args.push_back("--password");  args.push_back(kAdminPass);

        JZProcess proc;
        proc.setProcessChannelMode(JZProcess::MergedChannels);
        if (!proc.start(program, args))
        {
            err = "无法启动 init_db.py: " + program;
            return false;
        }
        if (!proc.waitForFinished(60000))
        {
            proc.killProcess();
            err = "init_db.py 超时(60s)";
            return false;
        }
        if (proc.exitCode() != 0)
        {
            err = "init_db.py 退出码 " + std::to_string(proc.exitCode()) + ": "
                  + str_fromLocal(proc.readAllStandardOutput());
            return false;
        }
        return true;
    }

    static bool writeText(const std::string &path, const std::string &text)
    {
        std::ofstream out(path, std::ios::binary);
        if (!out) return false;
        out << text;
        out.close();
        return true;
    }

    bool writeConfigs(std::string &err)
    {
        Json::Value cli(Json::objectValue);
        cli["agentName"] = "cli-test";
        cli["version"] = "1.0.0";
        Json::Value bot(Json::objectValue);
        bot["id"] = "bot-1";
        bot["name"] = "评测Bot";
        bot["description"] =
            "你是「评测Bot」。请直接、简洁地用中文回复群聊里的问题；"
            "如果只需要简单回复，先给出简短回复即可，不要沉默。";
        bot["dir"] = "bot-1";
        bot["model"] = m_llm.name;
        Json::Value tools(Json::arrayValue);
        tools.append("file_sync");         // 群文件空间用例: 本地产物同步到 server 群空间
        tools.append("write_file");        // file_sync 的产物要先生成在本地 workspace
        tools.append("group_info");        // 群信息: 群名/成员/聊天记录/群空间已有文件
        if (m_case.allowTerminal)
            tools.append("terminal_run");  // 插队用例: bot 要能跑命令(sleep)把自己弄成"在跑"
        bot["tools"] = tools;
        Json::Value bots(Json::arrayValue);
        bots.append(bot);
        cli["bots"] = bots;
        cli["logFile"] = m_caseDir + "/logs/cli.log";
        Json::Value llm(Json::objectValue);
        Json::Value models(Json::arrayValue);
        Json::Value m0(Json::objectValue);
        m0["name"] = m_llm.name;
        m0["url"] = m_llm.url;
        m0["token"] = m_llm.token;
        m0["contextWindow"] = m_llm.contextWindow;
        models.append(m0);
        llm["models"] = models;
        llm["netTimeoutMs"] = 120000;
        llm["maxRounds"] = 40;
        llm["maxRetries"] = 2;
        llm["maxFixRetries"] = 1;
        cli["llm"] = llm;
        Json::Value task(Json::objectValue);
        task["queues"] = 1;
        task["maxPending"] = 4;
        cli["task"] = task;
        Json::Value memory(Json::objectValue);
        memory["enabled"] = false;
        cli["memory"] = memory;
        Json::Value term(Json::objectValue);
        term["rootDir"] = m_caseDir + "/ws";
        term["trustedDirs"] = Json::Value(Json::arrayValue);
        term["shellProgram"] = "";
        term["programs"] = Json::Value(Json::objectValue);
        term["allowTerminal"] = m_case.allowTerminal;
        term["allowFileTools"] = true;   // write_file 在文件工具组里注册, 页面用例需要它
        term["profile"] = "standard";
        cli["terminal"] = term;
        Json::Value network(Json::objectValue);
        network["enabled"] = false;
        cli["network"] = network;
        Json::Value mcp(Json::objectValue);
        mcp["enabled"] = false;
        mcp["servers"] = Json::Value(Json::arrayValue);
        cli["mcp"] = mcp;
        Json::Value server(Json::objectValue);
        server["host"] = "127.0.0.1";
        server["port"] = m_hubPort;
        // token 留空: inproc cli 由 server 按注册表发自己的 token(它会覆盖这一项)
        server["token"] = "";
        server["agentId"] = "cli-test";
        cli["server"] = server;
        cli["nodes"] = Json::Value(Json::arrayValue);
        Json::Value http(Json::objectValue);
        http["bind"] = "127.0.0.1";
        http["port"] = 0;
        http["token"] = "";
        http["dir"] = "";
        cli["http"] = http;

        Json::Value scfg(Json::objectValue);
        scfg["logFile"] = m_caseDir + "/logs/server.log";
        scfg["logRotateDaily"] = false;
        scfg["dataDir"] = m_caseDir + "/data";
        scfg["sitesDir"] = m_caseDir + "/sites";
        Json::Value http2(Json::objectValue);
        http2["bind"] = "127.0.0.1";
        http2["port"] = m_httpPort;
        http2["trustProxy"] = false;
        Json::Value ssl(Json::objectValue);
        ssl["enabled"] = false;   // 本机回归不备证书
        http2["ssl"] = ssl;
        scfg["http"] = http2;
        Json::Value hub(Json::objectValue);
        hub["bind"] = "127.0.0.1";
        hub["port"] = m_hubPort;
        // 控制面传输口令留空 = 明文(本机回归): inproc cli 会用 server 的 hub.token, 两端一致
        scfg["hub"] = hub;
        Json::Value agents(Json::arrayValue);
        if (!m_case.noLlm)   // 纯 HTTP 用例不拉 cli(没人派活, 也不用等它上线)
        {
            Json::Value a0(Json::objectValue);
            a0["name"] = "cli-test";
            a0["enabled"] = true;
            Json::Value args(Json::arrayValue);
            args.append("-c");
            args.append(m_caseDir + "/cli.json");
            a0["args"] = args;
            a0["dir"] = m_caseDir;
            a0["tools"] = Json::Value(Json::arrayValue);
            agents.append(a0);
        }
        scfg["agents"] = agents;

        Json::FastWriter writer;
        if (!writeText(m_caseDir + "/cli.json", writer.write(cli)) ||
            !writeText(m_caseDir + "/server.json", writer.write(scfg)))
        {
            err = "写入配置文件失败";
            return false;
        }
        return true;
    }

    // ---- 轮询(两阶段: 0=等 server/cli 上线, 1=等 bot 回复) ----
    void onPollTick()
    {
        if (m_pollPhase == 0) pollStartup();
        else if (m_pollPhase == 1) pollReply();
    }

    void pollStartup()
    {
        if (JZPlatform::getTickCountMs() > m_stepDeadline)
        {
            m_pollTimer->stop();
            failCase("等待 server/cli 上线超时(60s)");
            return;
        }
        if (m_startPhase == 0)
        {
            // 先等 server http 起来并登录管理员(登录接口公开)
            Json::Value body(Json::objectValue);
            body["name"] = kAdminUser;
            body["password"] = kAdminPass;
            m_http->post(m_httpBase + "/api/auth/login", "", body, 5000,
                [this](int st, const Json::Value &j, const std::string &) {
                    if (st == 200 && j.isObject() && !j.get("token", "").asString().empty())
                    {
                        m_adminToken = j["token"].asString();
                        m_startPhase = 1;
                        jzDebug() << clr(CLR_GRAY) << "[server_test] 管理员登录成功" << clr(CLR_RESET);
                        if (m_case.noLlm)
                        {
                            // 不等 cli 上线: 纯 HTTP 用例只要 server + 管理员身份
                            m_pollTimer->stop();
                            stepCreateChannel();
                        }
                    }
                    // 否则等下一个 tick(server 可能还没就绪)
                });
            return;
        }
        // 已登录: 带 token 轮询 /api/status 等 cli 上线
        m_http->get(m_httpBase + "/api/status", m_adminToken, 5000,
            [this](int st, const Json::Value &j, const std::string &err) {
                if (st != 200 || !j.isObject())
                {
                    if (m_diagPrinted < 3)
                    {
                        m_diagPrinted++;
                        jzDebug().nospace() << clr(CLR_YELLOW) << "[diag] GET /api/status -> st="
                                            << st << " err=" << err.c_str() << clr(CLR_RESET);
                    }
                    return;
                }
                const Json::Value &online = j["online"];
                if (!online.isArray()) return;
                for (Json::ArrayIndex i = 0; i < online.size(); ++i)
                {
                    const Json::Value &a = online[i];
                    if (a.get("agentId", "").asString() == "cli-test")
                    {
                        m_pollTimer->stop();
                        jzDebug() << clr(CLR_GRAY) << "[server_test] cli 已上线(bot 清单已上报)"
                                  << clr(CLR_RESET);
                        stepCreateChannel();
                        return;
                    }
                }
            });
    }

    // ---- 链路步骤(与前端操作一一对应):
    //   建群 -> 拿 space/bot -> 拉 bot 进群 -> 生成注册邀请 -> 客户凭邀请注册(邀请后即可注册)
    //   -> 群邀请直接添加已存在的客户(管理员在右侧群成员列表加) -> 客户 @bot 发消息 -> 轮询回复
    void stepCreateChannel()
    {
        Json::Value body(Json::objectValue);
        body["name"] = "评测群";
        m_http->post(m_httpBase + "/api/channels", m_adminToken, body, 10000,
            [this](int st, const Json::Value &j, const std::string &err) {
                if (st != 200) { failCase("建群失败: " + jsonErr(st, j, err)); return; }
                m_channelId = j.get("id", "").asString();
                if (m_channelId.empty()) { failCase("建群响应缺 id"); return; }
                stepFetchChannels();
            });
    }

    void stepFetchChannels()
    {
        m_http->get(m_httpBase + "/api/channels", m_adminToken, 10000,
            [this](int st, const Json::Value &j, const std::string &err) {
                if (st != 200 || !j.isObject())
                {
                    failCase("拉群列表失败: " + jsonErr(st, j, err));
                    return;
                }
                const Json::Value &spaces = j["spaces"];
                if (!spaces.isArray()) { failCase("群列表无 spaces"); return; }
                for (Json::ArrayIndex i = 0; i < spaces.size(); ++i)
                    if (spaces[i].get("name", "").asString() == "评测群")
                    {
                        m_spaceId = spaces[i].get("id", "").asString();
                        break;
                    }
                if (m_spaceId.empty()) { failCase("找不到新建的群空间"); return; }
                if (m_case.noLlm)   // 纯 HTTP 用例: 有群就够, 直接跑 verify
                {
                    stepVerifyArtifact();
                    return;
                }
                stepFetchBots();
            });
    }

    // bot 定义现在存在 server 的 bots 表(不再由 cli 上报), 测试里直接建一个挂到
    // 本用例启动的 cli(agentId=cli-test) 上, 定义与 writeConfigs 写的一致。
    void stepFetchBots()
    {
        Json::Value body(Json::objectValue);
        body["action"] = "create";
        body["agentId"] = "cli-test";
        body["name"] = "评测Bot";
        body["dir"] = "bot-1";
        body["model"] = m_llm.name;
        Json::Value tools(Json::arrayValue);
        tools.append("file_sync");
        tools.append("write_file");
        tools.append("group_info");
        body["tools"] = tools;
        m_http->post(m_httpBase + "/api/admin/bots", m_adminToken, body, 10000,
            [this](int st, const Json::Value &j, const std::string &err) {
                if (st != 200 || !j.isObject()) { failCase("建 bot 失败: " + jsonErr(st, j, err)); return; }
                const Json::Value &bot = j["bot"];
                // server 的 botJsonOf 只给 userId(= users.id), 没有 id 别名
                m_botKey = bot.get("userId", bot.get("id", "")).asString();
                m_botName = bot.get("name", "").asString();
                if (m_botKey.empty()) { failCase("建 bot 响应缺 id"); return; }
                // bot 的工作目录由 server 按 users.id 派生(`bots/<userId>`, 见 botDirOf),
                // 请求里的 dir 只是网页展示用 —— 所以 ${root}/评分/verify 一律以响应里的 dir 为准。
                // (以前这里假定 ws/bot-1, 页面产物实际落在 ws/bots/<id>/ 下, verify 永远找不到。)
                const std::string bdir = bot.get("dir", "").asString();
                m_botDir = m_caseDir + "/ws/" + (bdir.empty() ? ("bots/" + m_botKey) : bdir);
                stepAddBot();
            });
    }

    void stepAddBot()
    {
        Json::Value body(Json::objectValue);
        body["spaceId"] = m_spaceId;
        Json::Value add(Json::arrayValue);
        Json::Value b(Json::objectValue);
        b["kind"] = "bot";
        b["id"] = m_botKey;
        add.append(b);
        body["add"] = add;
        m_http->post(m_httpBase + "/api/admin/space/members", m_adminToken, body, 10000,
            [this](int st, const Json::Value &j, const std::string &err) {
                if (st != 200) { failCase("拉 bot 进群失败: " + jsonErr(st, j, err)); return; }
                stepCreateInvite();
            });
    }

    // 生成注册邀请(管理员): 客户凭邀请码自助注册账号
    void stepCreateInvite()
    {
        Json::Value body(Json::objectValue);
        body["expiresDays"] = 7;
        m_http->post(m_httpBase + "/api/admin/invites", m_adminToken, body, 10000,
            [this](int st, const Json::Value &j, const std::string &err) {
                if (st != 200 || !j.isObject() || j.get("code", "").asString().empty())
                {
                    failCase("生成邀请失败: " + jsonErr(st, j, err));
                    return;
                }
                m_inviteCode = j["code"].asString();
                stepRegisterCustomer();
            });
    }

    // 客户凭注册邀请注册(邀请后就可以注册了), 成为已存在的账号
    void stepRegisterCustomer()
    {
        Json::Value body(Json::objectValue);
        body["code"] = m_inviteCode;
        body["name"] = "客户一";
        body["password"] = "customer-test-123456";
        m_http->post(m_httpBase + "/api/auth/register", "", body, 10000,
            [this](int st, const Json::Value &j, const std::string &err) {
                if (st != 200 || !j.isObject() || j.get("token", "").asString().empty())
                {
                    failCase("客户注册失败: " + jsonErr(st, j, err));
                    return;
                }
                m_customerToken = j["token"].asString();
                m_customerId = j["id"].asString();
                m_customerName = "客户一";
                jzDebug().nospace() << clr(CLR_GRAY) << "[server_test] 客户已注册: "
                                    << m_customerId.c_str() << clr(CLR_RESET);
                stepAddCustomer();
            });
    }

    // 群邀请: 直接添加已存在的客户进群(管理员在右侧群成员列表的"邀请成员"操作)
    void stepAddCustomer()
    {
        Json::Value body(Json::objectValue);
        body["spaceId"] = m_spaceId;
        Json::Value add(Json::arrayValue);
        Json::Value u(Json::objectValue);
        u["kind"] = "user";
        u["id"] = m_customerId;
        add.append(u);
        body["add"] = add;
        m_http->post(m_httpBase + "/api/admin/space/members", m_adminToken, body, 10000,
            [this](int st, const Json::Value &j, const std::string &err) {
                if (st != 200) { failCase("拉客户进群失败: " + jsonErr(st, j, err)); return; }
                jzDebug().nospace() << clr(CLR_GRAY) << "[server_test] 客户已进群: space="
                                    << m_spaceId.c_str() << " user=" << m_customerId.c_str()
                                    << clr(CLR_RESET);
                stepVerifyCustomer();
            });
    }

    // 从「右侧群成员列表」接口确认客户已被加进群(与 chat 页右侧成员列表同源)
    void stepVerifyCustomer()
    {
        m_http->get(m_httpBase + "/api/space/members?spaceId=" + m_spaceId, m_adminToken, 10000,
            [this](int st, const Json::Value &j, const std::string &err) {
                if (st != 200 || !j.isObject())
                {
                    failCase("拉右侧群成员列表失败(/api/space/members "
                             + std::to_string(st) + "): " + err);
                    return;
                }
                std::string has = "no";
                const Json::Value &members = j["members"];
                if (members.isArray())
                    // 字段名是 userId(/api/space/members 的输出); 早先误写成 refId, 一直打印 no
                    for (Json::ArrayIndex i = 0; i < members.size(); ++i)
                        if (members[i].get("kind", "").asString() == "user" &&
                            members[i].get("userId", "").asString() == m_customerId)
                            has = "yes";
                jzDebug().nospace() << clr(CLR_GRAY) << "[server_test] 右侧群成员列表已包含客户: "
                                    << has.c_str() << clr(CLR_RESET);
                stepSetup();
            });
    }

    // setup: 与 agent_cli_test 同语义 —— 环境就绪后、C++ 派活前同步跑一条 Python 客户端脚本。
    void stepSetup()
    {
        if (m_case.setup.empty())
        {
            stepSendMention();
            return;
        }
        std::string err;
        if (!runSetupScript(m_case, err))
        {
            failCase("setup 脚本失败: " + err);
            return;
        }
        stepSendMention();
    }

    void stepSendMention() { sendMention(m_case.prompt); }

    // 客户在群里 @bot 发一条消息。首轮发用例 prompt; 续跑发 verify 反馈 / retryHint。
    // 续跑不重开环境: 还是同一个群、同一个 bot 上下文, 模型接着上一轮改,
    // 与 agent_cli_test 的 max_verify_rounds(verify 反馈循环)同一语义。
    void sendMention(const std::string &text)
    {
        Json::Value body(Json::objectValue);
        body["channelId"] = m_channelId;
        body["text"] = text;
        Json::Value mentions(Json::arrayValue);
        Json::Value mb(Json::objectValue);
        mb["kind"] = "bot";
        mb["id"] = m_botKey;
        mb["name"] = m_botName;
        mentions.append(mb);
        body["mentions"] = mentions;
        m_sendMs = JZPlatform::getTickCountMs();
        m_http->post(m_httpBase + "/api/messages", m_customerToken, body, 10000,
            [this](int st, const Json::Value &j, const std::string &err) {
                if (st != 200 || !j.isObject())
                {
                    failCase("发消息失败: " + jsonErr(st, j, err)
                             + " (channel=" + m_channelId + ", space=" + m_spaceId
                             + ", customer=" + m_customerId + ")");
                    return;
                }
                const Json::Value &m = j["message"];
                m_replySeq = m.isObject() ? (long long)m.get("seq", (Json::Int64)0).asInt64() : 0;
                m_pollPhase = 1;
                m_pollDeadline = JZPlatform::getTickCountMs() + m_case.timeoutMs;
                m_pollTimer->start(500);
            });
    }

    // 上一轮没成功(超时没回复 / 回复不符合预期): 还有轮次就把 retryHint 当客户的新消息再催一次,
    // 还在同一个群里、同一个 bot 上下文里继续, 不重开环境。返回 true = 已发出去等下一轮。
    bool retryWithHint(const std::string &why)
    {
        if (m_round >= m_case.maxAttempts)
            return false;
        ++m_round;
        m_result.rounds = m_round;
        std::string hint = m_case.retryHint;
        if (hint.empty())
            hint = "上一次没有成功(" + why + "), 请再做一次。";
        jzDebug().nospace() << clr(CLR_YELLOW) << "[server_test] " << why.c_str()
                            << ", 续跑 " << m_round << "/" << m_case.maxAttempts
                            << clr(CLR_RESET);
        sendMention(hint);
        return true;
    }

    // verify 失败后的反馈: 把脚本输出的尾部一段发回群里(客户口吻), 让模型在同一上下文里接着改。
    // 只取尾部, 避免把整篇 diff/日志灌进对话。
    std::string buildVerifyFeedback(const std::string &out)
    {
        std::string detail = out;
        if (detail.size() > 1500)
            detail = detail.substr(detail.size() - 1500);
        return "页面的自动检查没有通过, 请按下面的报错改好再重新发布:\n\n"
               "```\n" + detail + "\n```\n\n"
               "要求: 还是同一个页面, 保留原设计, 只改不满足检查的地方; 改完重新发布预览页, 再说一下结果。";
    }

    void pollReply()
    {
        if (JZPlatform::getTickCountMs() > m_pollDeadline)
        {
            m_pollTimer->stop();
            std::string why = "bot 未在时限内回复(" + std::to_string(m_case.timeoutMs) + "ms)";
            if (retryWithHint(why))
                return;
            failCase(why);
            return;
        }
        std::string url = m_httpBase + "/api/messages?channelId=" + m_channelId
                          + "&after=" + std::to_string(m_replySeq);
        m_http->get(url, m_customerToken, 5000,
            [this](int st, const Json::Value &j, const std::string &) {
                if (st != 200 || !j.isObject()) return;   // 下个 tick 重试
                const Json::Value &msgs = j["messages"];
                if (!msgs.isArray()) return;
                for (Json::ArrayIndex i = 0; i < msgs.size(); ++i)
                {
                    const Json::Value &m = msgs[i];
                    if (m.get("kind", "").asString() == "bot")
                    {
                        m_pollTimer->stop();
                        m_botReplySeen = true;
                        m_replyText = m.get("text", "").asString();
                        verifyReply();
                        return;
                    }
                }
            });
    }

    void verifyReply()
    {
        m_result.replyText = m_replyText;
        m_result.llmMs += (int)(JZPlatform::getTickCountMs() - m_sendMs);   // 多轮续跑累加
        // 页面用例(带 verify 或 judge): 产物脚本检查 + 打分; 纯对话用例: expect 验证
        if (!m_case.verifyCmd.empty() || !m_case.judge.empty())
        {
            stepVerifyArtifact();
            return;
        }
        if (!m_case.expectContains.empty())
        {
            std::string hay = m_replyText, needle = m_case.expectContains;
            if (m_case.expectCaseInsensitive)
            {
                std::transform(hay.begin(), hay.end(), hay.begin(), ::tolower);
                std::transform(needle.begin(), needle.end(), needle.begin(), ::tolower);
            }
            m_result.passed = hay.find(needle) != std::string::npos;
        }
        else
            m_result.passed = !m_replyText.empty();
        m_result.lastStatus = m_result.passed ? "reply-ok" : "reply-mismatch";
        if (!m_result.passed && retryWithHint("回复不符合预期"))
            return;
        finishCase();
    }

    // ---- 页面用例: 1) verify 脚本检查产物, 2) judge 打分 ----
    void stepVerifyArtifact()
    {
        // 没有 verify 命令 = 用例不检查产物(纯对话用例, 或只靠 judge 打分): 直接算通过
        if (m_case.verifyCmd.empty())
        {
            m_verifyOk = true;
            stepJudge();
            return;
        }
        std::string cmd = expandVerifyCmd(m_case.verifyCmd, m_botDir);
        std::string out;
        if (!runVerifyScript(cmd, out))
        {
            m_verifyOutput = out;
            m_result.verifyOutput = out;
            // verify 没过不算"这一轮白跑": 把脚本反馈当成客户的新消息发回群里, 模型在同一上下文里
            // 接着改(agent_cli_test 里 verify 反馈喂回模型的同一个套路), 轮次用尽才判 FAIL。
            // noLlm 用例没有 bot 可催, 失败即终判。
            if (!m_case.noLlm && m_round < m_case.maxAttempts)
            {
                ++m_round;
                m_result.rounds = m_round;
                jzDebug().nospace() << clr(CLR_YELLOW) << "[server_test] 产物验证未通过, "
                                    << "把 verify 反馈发回群里继续: " << m_round << "/"
                                    << m_case.maxAttempts << clr(CLR_RESET);
                sendMention(buildVerifyFeedback(out));
                return;
            }
            failCase("页面产物未通过验证(共 " + std::to_string(m_round) + " 轮):\n" + out.substr(0, 500));
            return;
        }
        m_verifyOk = true;
        m_verifyOutput = out;
        // 通过也把脚本输出打出来: 冒烟脚本的判据(条数/延迟分布/广播计数)就写在这几行里,
        // 只在失败时打印等于"通过就看不见数据" —— 并发用例尤其需要这组数字。
        jzDebug().nospace() << clr(CLR_GRAY) << "[server_test] 页面产物验证通过: " << cmd
                            << clr(CLR_RESET);
        {
            std::string line;
            std::istringstream ss(out);
            while (std::getline(ss, line))
                if (!line.empty())
                    jzDebug().nospace() << clr(CLR_GRAY) << "    " << line.c_str()
                                        << clr(CLR_RESET);
        }
        stepJudge();
    }

    // judge 要打分的页面: bot 工作目录里最近修改的 html。不写死文件名 ——
    // 要卡具体产物就写用例的 verify 脚本(它比"文件存在"能查得更细)。
    std::string findPageFile()
    {
        JZDir dir(m_botDir);
        std::vector<JZFileInfo> files = dir.entryInfoList({ "*.html", "*.htm" },
            JZDir::Files | JZDir::NoDotAndDotDot, JZDir::SortTime | JZDir::SortReversed);
        if (files.empty())
            return std::string();
        return dir.absoluteFilePath(files.front().fileName());
    }

    void stepJudge()
    {
        if (m_case.judge.empty())
        {
            // 只有 verify 的用例: 产物通过即算过
            m_result.passed = true;
            m_result.lastStatus = "artifact-ok";
            finishCase();
            return;
        }
        std::string pagePath = findPageFile();
        if (pagePath.empty())
        {
            failCase("bot 目录下没有 html 产物可打分: " + m_botDir);
            return;
        }
        bool ok = false;
        std::string page = readFileText(pagePath, &ok);
        if (!ok || page.empty())
        {
            failCase("打分页面读不到或为空: " + pagePath);
            return;
        }
        std::string criteria = m_case.judge;
        if (!JZDir::isAbsolutePath(criteria))
            criteria = m_dataDir + "/" + criteria;
        if (!JZFileInfo::exists(criteria))
        {
            failCase("评分标准文件不存在: " + criteria);
            return;
        }
        JZAgentConfig cfg;
        cfg.modelUrl = m_llm.url;
        cfg.modelName = m_llm.name;
        cfg.modelToken = m_llm.token;
        m_judgeStartMs = JZPlatform::getTickCountMs();
        if (!m_judge->score(page, criteria, cfg,
                [this](bool jok, const Json::Value &r, const std::string &err) {
                    m_judgeMs = (int)(JZPlatform::getTickCountMs() - m_judgeStartMs);
                    m_result.judgeMs = m_judgeMs;
                    if (!jok)
                    {
                        failCase("打分失败: " + err);
                        return;
                    }
                    if (r.isObject() && r["score"].isNumeric())
                        m_judgeScore = r["score"].asDouble();
                    m_judgeComment = r.isObject() ? r.get("comment", "").asString() : "";
                    m_result.judgeScore = m_judgeScore;
                    m_result.judgeComment = m_judgeComment;
                    m_result.passed = m_judgeScore >= 0;
                    m_result.lastStatus = m_judgeScore >= 0 ? "judge-ok" : "judge-no-score";
                    jzDebug().nospace() << clr(CLR_GRAY) << "[server_test] 页面打分: "
                                        << (m_judgeScore >= 0 ? std::to_string(m_judgeScore) : "无分")
                                        << " (耗时 " << sec1(m_judgeMs).c_str() << "s)"
                                        << clr(CLR_RESET);
                    finishCase();
                }))
        {
            failCase("打分未发起(页面为空或模型未配置)");
            return;
        }
    }

    bool runSetupScript(const ServerCase &c, std::string &err)
    {
        std::string path = c.setup;
        if (!JZDir::isAbsolutePath(path))
            path = c.sourceDir + "/" + path;
        if (!JZFileInfo::exists(path))
        {
            err = "setup 脚本不存在: " + path;
            return false;
        }

        // m_pythonCmd 可能是 "python" 或 "py -3", 直接拆成 program + args, 不经 cmd.exe。
        std::string program;
        std::vector<std::string> args;
        {
            std::stringstream ss(m_pythonCmd);
            std::string tok;
            while (ss >> tok)
            {
                if (program.empty()) program = tok;
                else args.push_back(tok);
            }
        }
        if (program.empty())
        {
            err = "没有可用的 python 解释器";
            return false;
        }
        args.push_back(path);
        args.push_back("--server");    args.push_back(m_httpBase);
        args.push_back("--token");     args.push_back(m_adminToken);
        args.push_back("--channel");   args.push_back(m_channelId);
        args.push_back("--space");     args.push_back(m_spaceId);
        args.push_back("--bot");            args.push_back(m_botKey);
        args.push_back("--bot-name");       args.push_back(m_botName);
        args.push_back("--admin-name");     args.push_back("admin");
        args.push_back("--customer-token"); args.push_back(m_customerToken);
        args.push_back("--customer-id");    args.push_back(m_customerId);
        args.push_back("--customer-name");  args.push_back(m_customerName);
        args.push_back("--root");           args.push_back(m_botDir);
        args.push_back("--data");      args.push_back(m_dataDir);

        JZProcess proc;
        proc.setProcessChannelMode(JZProcess::MergedChannels);
        if (!proc.start(program, args))
        {
            err = "无法启动 setup 脚本: " + m_pythonCmd + " " + path;
            return false;
        }
        const int setupWaitMs = std::max(60000, m_case.timeoutMs + 30000);
        if (!proc.waitForFinished(setupWaitMs))
        {
            proc.killProcess();
            err = "setup 脚本超时(" + std::to_string(setupWaitMs / 1000) + "s): " + path;
            return false;
        }
        int rc = proc.exitCode();
        if (rc != 0)
        {
            err = "setup 脚本退出码 " + std::to_string(rc) + ": "
                  + str_fromLocal(proc.readAllStandardOutput());
            return false;
        }
        jzDebug().nospace() << clr(CLR_GRAY) << "[server_test] setup 完成: "
                            << path.c_str() << clr(CLR_RESET);
        return true;
    }

    std::string expandVerifyCmd(const std::string &tpl, const std::string &root)
    {
        std::string s = tpl;
        replaceAll(s, "${root}", root);
        replaceAll(s, "${data}", m_dataDir);
        // server 自己的 dataDir(<caseDir>/data): ctx 存档、群空间、账号库都在这里。
        // 插队用例要读 data/ctx/<ctxId>.json —— 插队不经过 recordContinue, A2A history 里
        // 看不到那条 user 消息, 只有 ctx 存档里有。
        replaceAll(s, "${serverData}", m_caseDir + "/data");
        replaceAll(s, "${build}", root);
        replaceAll(s, "${runtime}", "");
        // 让 verify 脚本能作为 HTTP 客户端继续提交/查询(环境仍由本程序构造)。
        replaceAll(s, "${server}", m_httpBase);
        replaceAll(s, "${token}", m_adminToken);
        replaceAll(s, "${channel}", m_channelId);
        replaceAll(s, "${space}", m_spaceId);
        replaceAll(s, "${bot}", m_botKey);
        replaceAll(s, "${botName}", m_botName);
        replaceAll(s, "${adminName}", "admin");
        replaceAll(s, "${customerToken}", m_customerToken);
        replaceAll(s, "${customerId}", m_customerId);
        replaceAll(s, "${customerName}", m_customerName);
        // 模板开头的 "python " 换成实际解释器(detectPython 的结果)
        if (s.compare(0, 7, "python ") == 0)
            s = m_pythonCmd + " " + s.substr(7);
        return s;
    }

    bool runVerifyScript(const std::string &cmd, std::string &out)
    {
        std::string program;
        std::vector<std::string> args;
        {
            std::stringstream ss(cmd);
            std::string tok;
            bool first = true;
            while (ss >> tok)
            {
                if (first) { program = tok; first = false; }
                else args.push_back(tok);
            }
        }
        if (program.empty())
        {
            out = "verify 命令为空";
            return false;
        }
        JZProcess proc;
        proc.setProcessChannelMode(JZProcess::MergedChannels);
        if (!proc.start(program, args))
        {
            out = "无法启动 verify 脚本: " + cmd;
            return false;
        }
        if (!proc.waitForFinished(60000))
        {
            proc.killProcess();
            out = "verify 脚本超时(60s)";
            return false;
        }
        out = str_fromLocal(proc.readAllStandardOutput());
        return proc.exitCode() == 0;
    }

    void failCase(const std::string &why)
    {
        m_result.passed = false;
        m_result.lastStatus = "flow-error";
        m_result.lastError = why;
        finishCase();
    }

    void finishCase()
    {
        m_pollTimer->stop();
        if (m_server)
        {
            m_server->killProcess();
            delete m_server;
            m_server = nullptr;
        }

        const CaseResult &r = m_result;
        jzDebug().nospace() << "---- 用例[" << r.name.c_str() << "] 结束: "
                            << clr(r.passed ? CLR_GREEN : CLR_RED)
                            << (r.passed ? "PASS" : "FAIL") << clr(CLR_RESET)
                            << " (status=" << (r.lastStatus.empty() ? "(none)" : r.lastStatus.c_str())
                            << ", 轮次=" << r.rounds << ")";
        if (r.llmMs > 0)
            jzDebug().nospace() << "     bot 回复耗时 " << sec1(r.llmMs).c_str() << "s";
        if (r.judgeScore >= 0)
            jzDebug().nospace() << "     页面打分: " << r.judgeScore
                                << " (耗时 " << sec1(r.judgeMs).c_str() << "s)";
        if (!r.judgeComment.empty())
            jzDebug().nospace() << "     评语: " << r.judgeComment.substr(0, 300);
        if (!r.verifyOutput.empty() && !r.passed)
            jzDebug().nospace() << "     verify: " << r.verifyOutput.substr(0, 300);
        if (!r.passed && !r.lastError.empty())
            jzDebug().nospace() << "    error: " << r.lastError.substr(0, 400);
        if (!r.replyText.empty())
            jzDebug().nospace() << "    bot 回复: " << r.replyText.substr(0, 300);

        m_results.push_back(r);

        size_t next = m_idx + 1;
        if (next < m_cases.size())
        {
            m_idx = next;
            JZTimer::singleShot(0, [this, next]() { startCase(next); });
        }
        else
        {
            reportAndQuit();
        }
    }

    void reportAndQuit()
    {
        int passed = 0;
        jzDebug() << "\n================ server 评测结果 ================";
        for (const auto &r : m_results)
        {
            if (r.passed) passed++;
            jzDebug().nospace() << clr(r.passed ? CLR_GREEN : CLR_RED)
                                << (r.passed ? "[PASS] " : "[FAIL] ") << clr(CLR_RESET)
                                << r.name.c_str()
                                << "  (status=" << (r.lastStatus.empty() ? "(none)" : r.lastStatus.c_str())
                                << (r.judgeScore >= 0 ? (", judge=" + std::to_string(r.judgeScore)) : std::string());
            if (!r.passed)
            {
                if (!r.lastError.empty())
                    jzDebug().nospace() << "    error: " << r.lastError.substr(0, 400);
                if (!r.replyText.empty())
                    jzDebug().nospace() << "    bot 回复: " << r.replyText.substr(0, 300);
            }
        }
        jzDebug().nospace() << "总分: " << passed << " / " << m_results.size();
        jzDebug().nospace() << "总耗时: " << sec1(m_benchTimer.elapsed()).c_str() << " s";
        jzDebug() << "=====================================================";
        m_loop->quit();
    }

    JZEventLoop *m_loop;
    JZNetworkAccessManager *m_mgr;
    HttpJson *m_http = nullptr;
    JZTimer *m_pollTimer = nullptr;
    JZJudgeAgent *m_judge = nullptr;   // 页面打分(进程内类)
    std::string m_serverExe;
    std::string m_initDbPy;
    std::string m_pythonCmd;
    std::string m_dataDir;
    TestLlm m_llm;

    std::vector<ServerCase> m_cases;
    size_t m_idx = 0;
    ServerCase m_case;
    CaseResult m_result;
    int m_round = 1;            // 当前用例第几轮(1=首轮; 失败把反馈发回群里继续 = 第 2 轮 …)
    std::vector<CaseResult> m_results;
    JZElapsedTimer m_benchTimer;

    // 单用例现场
    std::string m_caseDir;
    int m_httpPort = 0, m_hubPort = 0;
    std::string m_httpBase;
    JZProcess *m_server = nullptr;
    int m_pollPhase = 0;             // 0=启动阶段, 1=等 bot 回复
    int m_startPhase = 0;            // 启动子阶段: 0=等登录, 1=等 cli 上线
    int m_diagPrinted = 0;           // 诊断输出次数上限
    int64_t m_stepDeadline = 0;      // 启动阶段硬超时
    int64_t m_pollDeadline = 0;      // 等 bot 回复硬超时
    int64_t m_sendMs = 0;

    std::string m_adminToken, m_customerToken, m_inviteCode;
    std::string m_channelId, m_spaceId, m_botKey, m_botName, m_customerId, m_customerName;
    long long m_replySeq = 0;
    bool m_botReplySeen = false;
    std::string m_replyText;

    // 页面用例现场
    std::string m_botDir;         // bot 工作目录(cli rootDir + server 派生的 bots/<userId>), preview.html 落点
    std::string m_verifyOutput;
    bool m_verifyOk = false;
    double m_judgeScore = -1.0;
    std::string m_judgeComment;
    int64_t m_judgeMs = 0;
    int64_t m_judgeStartMs = 0;
};

} // namespace

int main(int argc, char *argv[])
{
    JZApplication app;

    std::string dataDir = JZPlatform::applicationDirPath() + "/data/agent_server_test";
    for (size_t i = 0; i < dataDir.size(); i++)
        if (dataDir[i] == '\\')
            dataDir[i] = '/';
    std::string casesFilter;
    std::string serverExe;
    bool noColor = false;
    std::string optModelUrl, optModelName, optModelToken;

    JZCommandLineParser parser;
    parser.setDescription("agent_cli server 群聊链路用例评测(benchmark/server)");
    parser.addOption("--data", &dataDir);
    parser.addOption("--cases", &casesFilter);
    parser.addOption("--server", &serverExe);
    parser.addOption("--modelUrl", &optModelUrl);
    parser.addOption("--modelName", &optModelName);
    parser.addOption("--modelToken", &optModelToken);
    parser.addOption("--no-color", &noColor);
    if (!parser.parse(argc, argv))
    {
        jzError() << parser.errorString().c_str();
        return 2;
    }

    TestLlm llm;

    g_colorEnabled = !noColor && enableConsoleColor();

    // server exe: --server 优先, 否则从 build 目录探测
    if (serverExe.empty())
        serverExe = detectProgram("agent_cli_server");
    if (serverExe.empty() || !JZFileInfo::exists(serverExe))
    {
        jzError().nospace() << "找不到 agent_cli_server 可执行文件(--server 指定或从 build 探测)";
        return 2;
    }
    std::string serverDir = parentDirOf(serverExe);
    std::string initDbPy = serverDir + "/tools/init_db.py";
    if (!JZFileInfo::exists(initDbPy))
    {
        jzError().nospace() << "找不到 init_db.py(应在 " << serverExe << " 同目录的 tools/ 下)";
        return 2;
    }
    std::string pythonCmd = detectPython();
    if (pythonCmd.empty())
    {
        jzError() << "找不到 python 解释器(python3/python/py -3), 无法初始化账号库";
        return 2;
    }

    std::vector<ServerCase> cases;
    std::string loadErr;
    if (!loadCases(dataDir, cases, loadErr))
    {
        jzError().nospace() << "加载评测集失败: " << loadErr;
        return 2;
    }

    // --cases 过滤(与 agent_cli_test 一致)
    if (!casesFilter.empty())
    {
        std::vector<std::string> want;
        std::stringstream cs(casesFilter);
        std::string item;
        while (std::getline(cs, item, ','))
        {
            size_t a = item.find_first_not_of(" \t\r\n");
            if (a == std::string::npos) continue;
            size_t b = item.find_last_not_of(" \t\r\n");
            want.push_back(item.substr(a, b - a + 1));
        }
        std::vector<ServerCase> filtered;
        for (auto &c : cases)
        {
            bool hit = false;
            for (const auto &w : want)
                // ⚠ 参数顺序是 (被匹配的字符串, 通配模式): 写反了就成了"拿命令行当串、用例名当模式",
                //   只有名字与模式逐字相等时才碰巧命中, `--cases 'smoke_*'` 会报"用例都不存在"。
                if (str_matchWildcard(c.name, w, true)) { hit = true; break; }
            if (hit) filtered.push_back(std::move(c));
        }
        cases = std::move(filtered);
        if (cases.empty())
        {
            jzError().nospace() << "指定的用例都不存在(或通配符无匹配): " << casesFilter;
            return 2;
        }
    }

    // 模型配置: 用例全都不接模型(noLlm)时不要求 test_llm.json —— 纯 HTTP 冒烟不需要模型
    bool needLlm = false;
    for (const auto &c : cases)
        if (!c.noLlm) needLlm = true;

    std::string llmErr;
    if (!loadLlmConfigFile(llm, llmErr) && needLlm)
    {
        jzError().nospace() << llmErr;
        return 2;
    }
    if (!optModelUrl.empty())   llm.url = optModelUrl;
    if (!optModelName.empty())  llm.name = optModelName;
    if (!optModelToken.empty()) llm.token = optModelToken;

    JZEventLoop loop;
    JZNetworkAccessManager mgr;
    // 会话一律走 Authorization: Bearer, 不依赖 cookie jar —— 客户注册会把同域同名
    // Set-Cookie(admin) 覆盖掉, 之后带 cookie 的请求会误判成客户身份(403 需要管理员权限)。
    mgr.setCookieJarEnabled(false);

    jzInfo().nospace() << "[agent_server_test] 模型: " << llm.name
                       << "  server: " << serverExe
                       << "  python: " << pythonCmd
                       << "  评测集: " << dataDir;

    ServerCaseRunner runner(&loop, &mgr, serverExe, initDbPy, pythonCmd, dataDir, llm);
    runner.setCases(cases);
    runner.run();
    loop.exec();
    return 0;
}
