#include "JZServerExtraTools.h"

#include "JZAgentHttpServer.h"
#include "JZCliExtraTool.h"
#include "JZCodeTools.h"
#include "JZThread.h"

#include <cstdlib>
#include <functional>
#include <string>

namespace {

static ParamSchema makeProxyParam(const std::string &name, ParamType type,
                                  const std::string &description)
{
    ParamSchema p;
    p.name = name;
    p.type = type;
    p.description = description;
    return p;
}

// 参数取值: 模型给的可能是数字/字符串(甚至类型不对的东西); jsoncpp 对非标量调
// asInt/asBool 会抛异常, 而这段跑在 server 线程上 —— 抛出去就是整个进程没接住。
// 统一走这两个"只可能返回默认值"的读取器。
static int jzParamInt(const Json::Value &params, const char *key, int defVal)
{
    if (!params.isObject() || !params.isMember(key))
        return defVal;
    const Json::Value &v = params[key];
    if (v.isNumeric())
        return v.asInt();
    if (v.isBool())
        return v.asBool() ? 1 : 0;
    if (v.isString())
    {
        const std::string s = v.asString();
        char *end = nullptr;
        const long n = strtol(s.c_str(), &end, 10);
        return (end && end != s.c_str()) ? (int)n : defVal;
    }
    return defVal;
}

static double jzParamDouble(const Json::Value &params, const char *key, double defVal)
{
    if (!params.isObject() || !params.isMember(key))
        return defVal;
    const Json::Value &v = params[key];
    if (v.isNumeric())
        return v.asDouble();
    if (v.isBool())
        return v.asBool() ? 1.0 : 0.0;
    if (v.isString())
    {
        const std::string s = v.asString();
        char *end = nullptr;
        const double d = strtod(s.c_str(), &end);
        return (end && end != s.c_str()) ? d : defVal;
    }
    return defVal;
}

static bool jzParamBool(const Json::Value &params, const char *key, bool defVal)
{
    if (!params.isObject() || !params.isMember(key))
        return defVal;
    const Json::Value &v = params[key];
    if (v.isBool())
        return v.asBool();
    if (v.isNumeric())
        return v.asDouble() != 0.0;
    if (v.isString())
    {
        const std::string s = v.asString();
        return (s == "1" || s == "true" || s == "TRUE" || s == "True" || s == "yes");
    }
    return defVal;
}

static std::string jzParamStr(const Json::Value &params, const char *key,
                              const std::string &defVal)
{
    if (!params.isObject() || !params.isMember(key))
        return defVal;
    const Json::Value &v = params[key];
    return v.isString() ? v.asString() : defVal;   // 非字符串当没给, 不抛异常
}

// 工具实例归 cli 线程; server 状态归 server 线程。call() 只投递请求, 不阻塞等待。
class JZServerToolProxy : public JZAgentTool
{
public:
    JZServerToolProxy(JZAgentHttpServer *server, JZObject *)
        : JZAgentTool()
        , m_server(server)
    {
    }

    void cancel(const std::string &) override { m_cancelled = true; }

    // 这些工具都是"只读快照"类: 反复用同参数查(status / running_tasks)本身就是正常运维用法,
    // 不该被循环检测当成原地打转(与 terminal_query 同类)。
    bool isPollTool() const override { return true; }

protected:
    JZAgentHttpServer *m_server = nullptr;

    void dispatch(const ToolCall &params,
                  const std::function<void(bool &, std::string &)> &work)
    {
        if (!m_server) {
            finish(params, false, "server 不可用");
            return;
        }

        m_activeId = params.id;
        m_cancelled = false;

        JZObjectPointer selfGuard = guardPointer();
        JZObjectPointer serverGuard = m_server->guardPointer();
        ToolCall call = params;

        runOnObject(m_server, [selfGuard, serverGuard, call, work]() {
            if (!selfGuard || !serverGuard)
                return;

            bool ok = false;
            std::string result;
            work(ok, result);

            runOnObject(selfGuard, [selfGuard, call, ok, result]() {
                if (!selfGuard)
                    return;
                JZServerToolProxy *self =
                    static_cast<JZServerToolProxy *>(selfGuard.object());
                if (!self || self->m_cancelled || self->m_activeId != call.id)
                    return;

                ToolCallResult r;
                r.id = call.id;
                r.isOk = ok;
                r.result = result;
                self->sigResult.emit(r);
            });
        });
    }

    void finish(const ToolCall &params, bool ok, const std::string &result)
    {
        ToolCallResult r;
        r.id = params.id;
        r.isOk = ok;
        r.result = result;
        sigResult.emit(r);
    }

private:
    std::string m_activeId;
    bool m_cancelled = false;
};

class JZServerAgentsProxyTool : public JZServerToolProxy
{
public:
    explicit JZServerAgentsProxyTool(JZAgentHttpServer *server, JZObject *parent)
        : JZServerToolProxy(server, parent)
    {
        ToolDefine def;
        def.name = "server_agents";
        def.description =
            "列出这个集群里的所有 agent(在线/忙闲/节点/当前任务/工作区)与任务计数。"
            "给某台派任务前先用它确认 agentId。";
        setToolDefine(def);
    }

    void call(const ToolCall &params) override
    {
        JZAgentHttpServer *server = m_server;
        dispatch(params, [server](bool &ok, std::string &result) {
            if (!server) {
                ok = false;
                result = "server 不可用";
                return;
            }
            ok = true;
            result = server->snapshotAgents().toStyledString();
        });
    }
};

class JZServerTaskQueryProxyTool : public JZServerToolProxy
{
public:
    explicit JZServerTaskQueryProxyTool(JZAgentHttpServer *server, JZObject *parent)
        : JZServerToolProxy(server, parent)
    {
        ToolDefine def;
        def.name = "server_task_query";
        def.description =
            "查 A2A Task。不给 task_id 时按时间倒序列出最近若干条(可按 agent_id / state 过滤);"
            "给 task_id 时返回那一条的详情。";
        def.parameters.push_back(makeProxyParam("task_id", ParamType::String, "Task id(留空 = 列表)"));
        def.parameters.push_back(makeProxyParam("agent_id", ParamType::String, "只看某个 agent(可选)"));
        def.parameters.push_back(makeProxyParam("state", ParamType::String, "只看某个 A2A TaskState(可选)"));
        def.parameters.push_back(makeProxyParam("limit", ParamType::Number, "最多返回多少条, 默认 20"));
        setToolDefine(def);
    }

    void call(const ToolCall &params) override
    {
        JZAgentHttpServer *server = m_server;
        dispatch(params, [server, params](bool &ok, std::string &result) {
            if (!server) {
                ok = false;
                result = "server 不可用";
                return;
            }

            const std::string taskId = params.params.get("task_id", "").asString();
            if (!taskId.empty()) {
                Json::Value one = server->snapshotTask(taskId);
                if (one.isNull()) {
                    ok = false;
                    result = "没有这个任务: " + taskId;
                    return;
                }
                ok = true;
                result = one.toStyledString();
                return;
            }

            int limit = params.params.get("limit", 20).asInt();
            if (limit <= 0 || limit > 100)
                limit = 20;
            Json::Value list = server->snapshotTasks(
                params.params.get("agent_id", "").asString(),
                params.params.get("state", "").asString(), limit);
            ok = true;
            result = list.toStyledString();
        });
    }
};

// ---------------------------------------------------------------------------
// 运维视图(给内部 worker 自己排障用):
//   server_status        进程整体健康(端口/在线数/任务分布/号池/常连)
//   server_running_tasks 现在在跑哪些任务 + 已跑多久 + 多久没动静
//   server_task_stats    任务耗时/成本统计(按 state/agent/origin 分组 + 最慢 N 条)
//   server_api_stats     各 /api/* 的耗时统计(定位瓶颈在哪一步)
// 共同点: 只读快照、不写业务状态; 全部走 JZServerToolProxy 的异步投递
// (工具跑在 cli 线程, server 状态只能在 server 线程读)。
// ---------------------------------------------------------------------------

class JZServerStatusProxyTool : public JZServerToolProxy
{
public:
    explicit JZServerStatusProxyTool(JZAgentHttpServer *server, JZObject *parent)
        : JZServerToolProxy(server, parent)
    {
        ToolDefine def;
        def.name = "server_status";
        def.description =
            "server 进程整体健康快照: uptime、http/hub 监听状态、本机 inproc agent 与在线/档案数、"
            "任务总数与非终态数(按 state/agent 分布)、号池(在途/额度/冷却/失败数)、"
            "网页常连数与同步等待方数。排障第一步先看它。";
        setToolDefine(def);
    }

    void call(const ToolCall &params) override
    {
        JZAgentHttpServer *server = m_server;
        dispatch(params, [server](bool &ok, std::string &result) {
            if (!server) {
                ok = false;
                result = "server 不可用";
                return;
            }
            ok = true;
            result = server->snapshotStatus().toStyledString();
        });
    }
};

class JZServerRunningTasksProxyTool : public JZServerToolProxy
{
public:
    explicit JZServerRunningTasksProxyTool(JZAgentHttpServer *server, JZObject *parent)
        : JZServerToolProxy(server, parent)
    {
        ToolDefine def;
        def.name = "server_running_tasks";
        def.description =
            "列出当前正在执行(非终态)的任务, 按已跑时长倒序: taskId / agentId / state / 轮次 / "
            "elapsedMs(已跑多久) / idleMs(距上一次活动多久, 大 = 可能卡住) / lastEventType / prompt 摘要。"
            "想知道\"现在在做什么、卡没卡\"就查它; 要看某条详情用 server_task_query。";
        def.parameters.push_back(makeProxyParam("limit", ParamType::Number, "最多返回多少条, 默认 50(上限 200)"));
        setToolDefine(def);
    }

    void call(const ToolCall &params) override
    {
        JZAgentHttpServer *server = m_server;
        dispatch(params, [server, params](bool &ok, std::string &result) {
            if (!server) {
                ok = false;
                result = "server 不可用";
                return;
            }
            int limit = jzParamInt(params.params, "limit", 50);
            if (limit <= 0 || limit > 200)
                limit = 50;
            ok = true;
            result = server->snapshotRunningTasks(limit).toStyledString();
        });
    }
};

class JZServerTaskStatsProxyTool : public JZServerToolProxy
{
public:
    explicit JZServerTaskStatsProxyTool(JZAgentHttpServer *server, JZObject *parent)
        : JZServerToolProxy(server, parent)
    {
        ToolDefine def;
        def.name = "server_task_stats";
        def.description =
            "任务耗时与成本统计(只看已终态的任务): 窗口内的 count/failed/avgMs/maxMs/p50Ms/p90Ms/"
            "token/cost, 按 state、按 agent、按 origin 三种分组, 外加最慢的 N 条明细。"
            "回答\"这类任务一般跑多久、谁慢、花了多少钱\"。在跑的任务不进来(用 server_running_tasks)。";
        def.parameters.push_back(makeProxyParam("agent_id", ParamType::String, "只看某个 agent(可选)"));
        def.parameters.push_back(makeProxyParam("window_hours", ParamType::Number,
                                                "统计窗口(小时, 按任务开始时间算), 默认 24"));
        def.parameters.push_back(makeProxyParam("top_n", ParamType::Number, "最慢多少条, 默认 10(上限 50)"));
        setToolDefine(def);
    }

    void call(const ToolCall &params) override
    {
        JZAgentHttpServer *server = m_server;
        dispatch(params, [server, params](bool &ok, std::string &result) {
            if (!server) {
                ok = false;
                result = "server 不可用";
                return;
            }
            double hours = jzParamDouble(params.params, "window_hours", 24.0);
            if (hours <= 0)
                hours = 24.0;
            if (hours > 24.0 * 365)
                hours = 24.0 * 365;          // 别让一个离谱的窗口把窗口算成天文数字
            const int64_t windowMs = (int64_t)(hours * 3600.0 * 1000.0);
            ok = true;
            result = server->snapshotTaskStats(
                jzParamStr(params.params, "agent_id", std::string()), windowMs,
                jzParamInt(params.params, "top_n", 10)).toStyledString();
        });
    }
};

class JZServerApiStatsProxyTool : public JZServerToolProxy
{
public:
    explicit JZServerApiStatsProxyTool(JZAgentHttpServer *server, JZObject *parent)
        : JZServerToolProxy(server, parent)
    {
        ToolDefine def;
        def.name = "server_api_stats";
        def.description =
            "server 自身各 /api/* 的耗时统计(统计跨天清零): 每个接口的 count/avgMs/maxMs/lastMs "
            "与分步耗时(handler / 序列化 / 等 cli 等)。定位\"哪个接口慢、慢在哪一步\"。";
        def.parameters.push_back(makeProxyParam("details", ParamType::Boolean,
                                                "true = 附最近请求明细, 默认 false"));
        def.parameters.push_back(makeProxyParam("limit", ParamType::Number,
                                                "明细最多多少条, 默认 50(上限 1000)"));
        setToolDefine(def);
    }

    void call(const ToolCall &params) override
    {
        JZAgentHttpServer *server = m_server;
        dispatch(params, [server, params](bool &ok, std::string &result) {
            if (!server) {
                ok = false;
                result = "server 不可用";
                return;
            }
            const bool details = jzParamBool(params.params, "details", false);
            int limit = jzParamInt(params.params, "limit", 50);
            if (limit <= 0 || limit > 1000)
                limit = 50;
            ok = true;
            result = server->snapshotApiStats(details, limit).toStyledString();
        });
    }
};

} // namespace

void jzRegisterServerExtraTools(JZAgentHttpServer *server)
{
    jzRegisterCliExtraTool("server_agents", [server](JZObject *parent) -> JZAgentTool * {
        return new JZServerAgentsProxyTool(server, parent);
    });
    jzRegisterCliExtraTool("server_task_query", [server](JZObject *parent) -> JZAgentTool * {
        return new JZServerTaskQueryProxyTool(server, parent);
    });
    jzRegisterCliExtraTool("server_status", [server](JZObject *parent) -> JZAgentTool * {
        return new JZServerStatusProxyTool(server, parent);
    });
    jzRegisterCliExtraTool("server_running_tasks", [server](JZObject *parent) -> JZAgentTool * {
        return new JZServerRunningTasksProxyTool(server, parent);
    });
    jzRegisterCliExtraTool("server_task_stats", [server](JZObject *parent) -> JZAgentTool * {
        return new JZServerTaskStatsProxyTool(server, parent);
    });
    jzRegisterCliExtraTool("server_api_stats", [server](JZObject *parent) -> JZAgentTool * {
        return new JZServerApiStatsProxyTool(server, parent);
    });
}

void jzUnregisterServerExtraTools()
{
    jzUnregisterCliExtraTool("server_agents");
    jzUnregisterCliExtraTool("server_task_query");
    jzUnregisterCliExtraTool("server_status");
    jzUnregisterCliExtraTool("server_running_tasks");
    jzUnregisterCliExtraTool("server_task_stats");
    jzUnregisterCliExtraTool("server_api_stats");
}
