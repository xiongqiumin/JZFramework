// JZFsModule —— 文件域: 目录浏览/读写/改名/删除 + 远端转发 + 群文件空间
//
// 两套入口, 同一套实现(JZFileOps):
//   · 管理台 /api/fs*: root 由前端给(任意目录), 只有 admin 能进 —— 这是"运维视角";
//   · 群文件 /api/space/files*: root 固定在 <dataDir>/spaces/<channelId>, 群成员可用,
//     前端只传相对路径 —— 这是"群成员视角", 不能借它读写空间外的文件。
//
// 远端 cli(agent 跑在别的机器上)时 op 要转过去: 发 fsReq → 挂起 HTTP 请求 →
// 等 fsRes 回包再回(所以是异步的, 见 m_pendingFs)。目标在本机时直接读盘。
#ifndef JZ_FS_MODULE_H_
#define JZ_FS_MODULE_H_

#include <map>
#include <string>

#include "JZServerModule.h"

class JZHttpRequest;
class JZHttpServerClient;
#include "JZAgentHubPacket.h"   // JZHubPackFsRes(回包参数; ⚠ 必须完整类型 ——
                                  //   前向声明成 struct 而定义处是 class 时, MSVC 的
                                  //   mangling 不同(AEBU vs AEBV), 链接器会当成两个函数)

class JZFsModule : public JZServerModule
{
public:
    explicit JZFsModule(JZServerContext *ctx, JZAgentHttpServer *srv, JZObject *parent = nullptr);
    ~JZFsModule() override;

    // ---- 管理台文件树(仅 admin) ----
    void onApiFs(JZHttpServerClient *client, const JZHttpRequest &req);        // 目录浏览
    void onApiFsRaw(JZHttpServerClient *client, const JZHttpRequest &req);     // 文件内容(原始字节, 下载)
    void onApiFsUpload(JZHttpServerClient *client, const JZHttpRequest &req);  // 文件内容(原始字节, 上传)
    void onApiFsCreate(JZHttpServerClient *client, const JZHttpRequest &req);  // 新建目录/空文件
    void onApiFsRename(JZHttpServerClient *client, const JZHttpRequest &req);  // 改名
    void onApiFsDelete(JZHttpServerClient *client, const JZHttpRequest &req);  // 删除(递归)
    void onApiFsOp(JZHttpServerClient *client, const JZHttpRequest &req);      // rename/delete/copy/move
    // 控制台切换工作区: 通知在线 cli 启停文件监视(与任务 rootDir 无关)
    void onApiWorkspace(JZHttpServerClient *client, const JZHttpRequest &req);

    // ---- 群文件空间(群成员可用, 与下载同一套可见性判定) ----
    void onApiSpaceFiles(JZHttpServerClient *client, const JZHttpRequest &req);       // 列目录
    void onApiSpaceFileUpload(JZHttpServerClient *client, const JZHttpRequest &req);  // 上传
    void onApiSpaceFileMkdir(JZHttpServerClient *client, const JZHttpRequest &req);   // 新建目录
    void onApiSpaceFileRename(JZHttpServerClient *client, const JZHttpRequest &req);  // 重命名
    void onApiSpaceFileDelete(JZHttpServerClient *client, const JZHttpRequest &req);  // 删除

    // ---- cli 回包(远端文件操作) ----
    void onHubFsRes(const JZHubPackFsRes &res);
    // 5s 巡检: 远端 cli 卡住/掉线时把挂起的 HTTP 请求回 504, 不能把页面挂死
    void reapStuckFs();
    // 群信息查询(cli 的 group_info 工具): 查聊天库组 JSON 回 ack。
    void onCliGroupInfoReq(uint64_t conn, const std::string &reqId, const std::string &channelId);
    // 群文件空间下载: /space/<channelId>/<space>/<name>(仅群成员/admin)
    void onSpaceFile(JZHttpServerClient *client, const JZHttpRequest &req);

    // 本站对外基址 "scheme://host": 按本次请求的 Host 现拼(反代一般保留 Host,
    // 成员用什么域名访问它就是什么)。只有显式 trustProxy 才采信 X-Forwarded-Proto。
    std::string chatPublicBase(const JZHttpRequest &req) const;
    // 群文件空间: file_sync 的 remote 前缀("default/")
    std::string chatSpaceRemoteBase() const;
    // 群成员下载前缀: <publicBase>/space/<channelId>/(publicBase 空 = 退回站内相对路径)
    std::string chatSpaceDownloadBase(const std::string &channelId,
                                      const std::string &publicBase) const;
    // 群空间根/相对路径 -> 绝对路径(越界返回空)。只给 /api/space/files* 用。
    std::string chatSpaceRoot(const std::string &channelId) const;
    std::string chatSpaceAbs(const std::string &channelId, const std::string &rel) const;

private:
    // Range/下载的分块拉取状态(仅 kind=="raw"): 经 fsReq read offset 续传, 不落中转文件
    struct RawState
    {
        std::string path;
        std::string name;
        bool download = false;         // true = 强制 attachment, false = 能预览就 inline
        int phase = 0;                 // 0=首段探总长, 1=按区间拉数据块
        int rangeMode = 0;             // 0=无 Range, 1=a-b/a-, 2=后缀 -N
        int64_t a = 0, b = -1;         // Range 原始解析值
        int64_t start = 0, end = -1;   // 结合总长算出的绝对区间(含)
        int64_t total = 0;
        std::string acc;               // 从 start 起已连续拉取的字节
        int64_t next() const { return start + (int64_t)acc.size(); }
    };
    struct PendingFs
    {
        std::string agentId;
        std::string op;                // list / read / create / rename / delete(回包按它解结构)
        JZHttpServerClient *client = nullptr;
        std::string kind;              // "json" = 结构化结果; "raw" = 文件原始字节
        int64_t deadline = 0;          // tick 计数, 超时回 504
        std::string acceptEncoding;    // 异步回包按提交方的 Accept-Encoding 压缩
        RawState raw;
    };
    std::map<std::string, PendingFs> m_pendingFs;   // reqId -> 等待中的 HTTP 请求
    int m_fsSeq = 0;

    bool fsForward(const std::string &agentId, const std::string &op, const Json::Value &body,
                   JZHttpServerClient *client, const std::string &kind, std::string &error,
                   const std::string &acceptEncoding = std::string(),
                   const PendingFs *pending = nullptr,
                   const std::string &data = std::string());
    // 拉一块工作区文件: 经 fsRoute(指定 agent 走网络, 否则本机直读), 结果进 onRawChunk
    void fsRawFetch(PendingFs &p, int64_t offset, int64_t maxBytes, const JZHttpRequest *req);
    // raw 分块续传: 收到一段后决定继续拉下一段还是回最终 HTTP 响应
    void onRawChunk(PendingFs &p, bool ok, const std::string &data,
                    int64_t total, int64_t mtime, const std::string &error);
    // 决定这次文件操作在哪台机器上执行:
    //   0 = 本机(没指定 agentId) —— 调用方继续本地执行
    //   1 = 已转给 cli, 等 fsRes 回包(调用方直接 return)
    //   2 = 已经回过错误(agent 不在线 / cli 太旧), 调用方直接 return
    // req 可空(raw 续传时原请求已销毁), 为空时报错走 respondJsonAsync、acceptEncoding 取 pending。
    int fsRoute(JZHttpServerClient *client, const JZHttpRequest *req, const std::string &agentId,
                const std::string &op, const Json::Value &body, const std::string &kind,
                const PendingFs *pending = nullptr);

    bool chatAgentInChannel(const std::string &channelId, const std::string &agentId) const;
    bool buildGroupInfo(const std::string &channelId, Json::Value &info, std::string &error) const;
    // 群文件空间可见性: "public" 是公共空间(登录即可), 其余等价于 chatCanSeeChannel。
    bool chatCanSeeSpace(const JZChatSession &s, const std::string &channelId,
                         std::string &spaceId) const;
};

#endif // JZ_FS_MODULE_H_