// JZAgentModule —— 被管理 agent 的域: 实例启停、cli 接入注册表(agents.json)、档案维护
//
// 两台 agent_cli 在这里被管:
//   · **本机 inproc**: config.agents[] 声明的, 跑在 server 进程内的独立线程上(JZInprocCli),
//     可 启停/重启/看日志 —— 这是"源码引用", 不再 exec 子进程;
//   · **远端 cli**: 出站连进控制面(hub), 由 JZAgentCliServer 管连接与在线表;
//     这里只管"它有没有资格连"(注册表里的 token)与"它连过后我们记住什么"(档案)。
//
// 注册表(agents.json)为什么必须有: cli 离线后没有任何地方能报出自己的信息, 而管理台
// 恰恰在"它已经掉线了"的时候最需要知道它原本是哪台、最后一次什么时候在。
#ifndef JZ_AGENT_MODULE_H_
#define JZ_AGENT_MODULE_H_

#include <map>
#include <string>
#include <vector>

#include "JZServerModule.h"

class JZHttpRequest;
class JZHttpServerClient;

class JZAgentModule : public JZServerModule
{
public:
    explicit JZAgentModule(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent = nullptr);
    ~JZAgentModule() override;

    // ---- 本机 inproc agent 的启停(网页/API/工具调用) ----
    bool spawnAgent(const std::string &name);   // 启动(已在跑则忽略)
    bool stopAgent(const std::string &name);    // 优雅停止
    bool restartAgent(const std::string &name); // 重启
    // 这个 agentId 是否还值得打开(在线/内置/离线档案/本地子进程)
    // —— 首页按 cookie 跳转前校验
    bool agentKnown(const std::string &id) const;
    // init 时按 config.agents 登记实例(只建结构, 线程由 spawnAgent 在 hub 起来之后再起)
    void registerAgentInstances();
    // 所有 enabled 的实例都拉起来(start 末尾调)
    void startEnabledAgents();
    // 析构收尾: 逐台 stop + join + delete(线程还在跑就 delete 会踩)
    void shutdownInstances();

    // ---- cli 接入注册表(只有登记过的 cli 才被 hello 接受) ----
    std::string cliTokenFor(const std::string &agentId) const;   // 未注册/已停用 → 空
    // token 一律由调用方给(管理台页面随机生成 / 手工填), server 不自己摇
    std::string registerCli(const std::string &agentId, const std::string &name,
                            const std::string &token, std::string &error);
    std::string resetCliToken(const std::string &agentId, const std::string &token,
                              std::string &error);
    bool setCliEnabled(const std::string &agentId, bool enabled, std::string &error);
    bool removeCli(const std::string &agentId, std::string &error);
    static std::string newCliToken();        // 只给 inproc 自动注册用(页面注册由页面给 token)

    // hello 之后的档案更新: **只更新已注册的那一条**, 永不新建
    void touchKnown(const JZKnownAgent &info);
    Json::Value knownAgentsJson() const;     // 含离线 + 内置 agent
    // 本机 inproc agent 实例的运维视图(server_status 工具用): 与 /api/status 的 agents[] 同形状
    Json::Value agentInstancesJson() const;
    void loadAgentStore();                   // 开控制面前必须载盘(否则谁都被拒)
    void saveAgentStore();

    // ---- 路由处理器 ----
    void onApiStatus(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAgents(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAgentLogs(JZHttpServerClient *client, const JZHttpRequest &req);
    void onApiAgentAction(JZHttpServerClient *client, const JZHttpRequest &req,
                          const std::string &action);   // start / stop / restart
    // 单个 agent 的详情(在线 / 离线但有记录 / 内置 agent / 本地子进程)
    void onApiAgentDetail(JZHttpServerClient *client, const JZHttpRequest &req);
    // 从"曾经连过"的列表里删掉一台(默认保留它的任务记录, withTasks=1 连记录一起删)
    void onApiAgentForget(JZHttpServerClient *client, const JZHttpRequest &req);
    // 主机视图: 每个 agent + 它用过的目录(从任务记录聚合, 很轻)
    void onApiProjects(JZHttpServerClient *client, const JZHttpRequest &req);
    // 主机在线/工作目录变了: 推给页面, 不再轮询(5s 巡检兜底也调它)
    void broadcastProjectsEvent();

private:
    std::map<std::string, JZCliServerAgentInstance *> m_agents;   // name -> 实例

    // ---- 日志收集(读线程调用): 拆行入环形缓冲 ----
    void appendLog(JZCliServerAgentInstance *inst, const std::string &chunk);
    Json::Value projectsJson() const;          // /api/projects 与 SSE 共用同一份数据
};

#endif // JZ_AGENT_MODULE_H_