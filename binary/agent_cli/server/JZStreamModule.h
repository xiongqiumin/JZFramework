// JZStreamModule —— 网页常连(SSE)域: 一条连接推所有东西 + 各域事件的过滤推送
//
// 为什么单独一个模块: "谁在听"是跨域状态 —— 任务事件(Task)、agent 快照(Agent)、
// 工作区变动(Agent)、群聊帧(Chat)、成员在线表(Chat)都要往同一批连接上写,
// 但每个域的**可见性规则不同**:
//   · 管理面事件(task/deleted/agents)只推 admin;
//   · 工作区文件变动只推本人(不能串给别人);
//   · 群聊帧按 space_members 过滤, 且 admin 不越权(私聊不可旁观)。
// 所以"往哪写"收在这一处, "写什么"留在各域。
//
// 连接语义: 每个页面**一条**, 从打开到关闭都不主动断 —— 每跑完一个任务浏览器就重连一次,
// 看着就是"连接中断"。上行(提交/取消/删除)仍是普通 POST —— SSE 单向。
#ifndef JZ_STREAM_MODULE_H_
#define JZ_STREAM_MODULE_H_

#include <map>
#include <set>
#include <string>
#include <vector>

#include "JZServerModule.h"

class JZHttpRequest;
class JZHttpServerClient;
class JZTimer;

class JZStreamModule : public JZServerModule
{
public:
    explicit JZStreamModule(JZServerContext *ctx, JZAgentHttpServer *srv,
                            JZObject *parent = nullptr);
    ~JZStreamModule() override;

    // ---- 路由处理器 ----
    // GET /api/events: 建一条常连(握手帧 + 之后由各大域往里推)
    void onApiEvents(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- 推送(各域调) ----
    // 管理面事件(task/deleted/agents/projects): 只推 admin
    void broadcastPageEvent(const std::string &name, const Json::Value &v);
    // 只推给指定用户的页面(不受 admin 限制): 工作区文件变动属于本人, 不能串给别人
    void broadcastPageEventToUser(const std::string &userId, const std::string &name,
                                  const Json::Value &v);
    // agent 快照(上线/下线/15s 兜底)
    void broadcastAgentEvent();
    // 会话失效(顶号/改密/删号): 推一帧 session_revoked 并关流。
    // onlyUserId 非空时只踢这个人(改密用, 避免把别人的过期连接也标成"密码已修改")。
    void kickStalePageStreams(const std::string &reason = std::string(),
                              const std::string &onlyUserId = std::string());
    // 15s 一个注释帧: 代理/浏览器不会把空闲连接掐掉
    void sendKeepalive();
    // 在场信号只有一个, 但足够可靠: 页面开着 /api/events 常连(聊天页/控制台/手机页都会开)。
    // 只开管理台(/manage 不开常连)不算"在群聊里在线"; 会话 token 存在也不等于人还在。
    std::set<std::string> onlineUserIds() const;
    // 宽限期到点的"真离线"名单: 由 5s 巡检调用。返回这批 userId, 调用方据此推离线
    // (Chat 域推成员在线表 + 收工作区监视)。放在这里是因为宽限期记账归 Stream 所有。
    std::vector<std::string> takeConfirmedOfflineUsers();

private:
    void openPageStream(JZHttpServerClient *client, const JZHttpRequest &req);
    void removePageStream(JZHttpServerClient *client);

public:
    // 当前常连表(拷贝): 群聊帧要按"这条消息所在空间的成员"过滤, 只有 Chat 需要看它。
    // 返回拷贝而不是引用 —— 写失败可能触发回收, 迭代中容器会变。
    std::vector<JZPageStream> pageStreams() const { return m_streams; }

private:
    std::vector<JZPageStream> m_streams;   // GET /api/events
    JZTimer *m_keepaliveTimer = nullptr;

    // ---- 关连不立即判离线 ----
    // 同一标签页"群聊 → 控制台"是旧连先断、新连后建, 中间有几百毫秒空档。
    // 先记一笔(宽限期起点), 重新连上就撤销; 由 5s 巡检确认并补推离线。
    std::map<std::string, int64_t> m_userGoneMs;   // userId -> 失去最后一条常连的 tick(ms)
    void noteUserGone(const std::string &userId, bool gone);
};

#endif // JZ_STREAM_MODULE_H_