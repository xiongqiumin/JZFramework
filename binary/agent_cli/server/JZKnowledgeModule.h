// JZKnowledgeModule —— 知识库域: 检索/取全文(cli 工具) + 入库/列表/删除(管理 API)
//
// 两类入口, 同一份落盘(JZKnowledgeStore, <dataDir>/knowledge.db):
//   · cli 侧 `knowledge_search` / `knowledge_fetch` 工具 —— 走控制面(knowledgeReq),
//     本模块查完回 knowledgeAck。模型只能**读**, 不能往里写(入库是人的决定)。
//   · 管理台 /api/knowledge*: 列表 / 检索 / 取全文 / 入库 / 删除。
//
// 为什么入库只给管理 API、不给工具: 知识库是"人放进去的文档", 是权威来源。
// 让模型自己往里 write 等于把检索质量交给它当下的判断, 而且会把误判固化成知识。
//
// 检索口径(详见 JZKnowledgeStore.h): 第一版全量扫 + 关键词打分, 不建索引。
// ⚠ 检索结果**不能进 system prompt**: contextHash = sha256(messages + tools) 会让
//   在聊会话下一轮直接"上下文校验失败"; 知识只能由模型按需调工具取(与 group_info 同一条路)。
#ifndef JZ_KNOWLEDGE_MODULE_H_
#define JZ_KNOWLEDGE_MODULE_H_

#include <map>
#include <string>
#include <vector>

#include "JZAgentHubPacket.h"   // JZHubPackKnowledgeAck(回包参数; ⚠ 必须完整类型,
                                //   前向声明成 struct 而定义处是 class 时 MSVC mangling 不同)
#include "JZKnowledgeStore.h"
#include "JZObject.h"           // JZObjectPointer(网页抓取回调里守 client 是否已析构)
#include "JZServerModule.h"

class JZHttpRequest;
class JZHttpServerClient;
class JZNetworkAccessManager;
class JZNetworkReply;

class JZKnowledgeModule : public JZServerModule
{
public:
    explicit JZKnowledgeModule(JZServerContext *ctx, JZAgentHttpServer *srv,
                               JZObject *parent = nullptr);
    ~JZKnowledgeModule() override;

    // 打开 <dataDir>/knowledge.db(建表幂等)。失败**不**让 server 起不来:
    // 知识库是可选的(群聊/任务都不依赖它), 不该因为它所在的盘出问题就整台服务器停摆 ——
    // 打一条 warning, 之后查询一律回"知识库未打开"。
    bool openStore(std::string &error);
    JZKnowledgeStore *store() const { return m_store; }

    // ---- cli 工具(控制面 knowledgeReq -> knowledgeAck) ----
    // action=search / fetch; 查完按 reqId 回包(恰好一次由调用方保证)。
    void onCliKnowledgeReq(uint64_t conn, const std::string &reqId,
                           const jz_hub::KnowledgeReq &req);

    // ---- 管理 API ----
    void onApiKnowledge(JZHttpServerClient *client, const JZHttpRequest &req);        // GET 列表
    void onApiKnowledgeSearch(JZHttpServerClient *client, const JZHttpRequest &req);  // GET/POST 检索
    void onApiKnowledgeFetch(JZHttpServerClient *client, const JZHttpRequest &req);   // GET/POST 取全文
    void onApiKnowledgeAdd(JZHttpServerClient *client, const JZHttpRequest &req);     // POST 入库(admin)
    void onApiKnowledgeDelete(JZHttpServerClient *client, const JZHttpRequest &req);  // POST 删除(admin)

    // 5s 巡检: 异步抓网页的上下文不能一直挂着(客户端早已断开 / reply 没回调)
    void reapStuckWebFetches();

private:
    // 一次检索/取全文的共用实现: 填 result 结构。
    // cli 回包与 HTTP 回包共用同一份取值口径, 免得"网页上搜到的"和"模型搜到的"两处各写一套字段。
    void fillSearchResult(const std::string &query, int limit,
                          jz_hub::KnowledgeResult &out) const;
    void fillFetchResult(int docId, int seq, int maxBytes,
                         jz_hub::KnowledgeResult &out) const;

    // 网页入库: 没给正文时由 server 自己抓一次再存(存的是"入库那一刻的正文")。
    // **回包全在里面负责**: 参数不对/起请求失败当场回, 抓到之后由 onWebFetched 回。
    void fetchWebThenStore(JZHttpServerClient *client, const JZHttpRequest &req,
                           const std::string &url, const std::string &title);
    void onWebFetched(int ctxId, JZNetworkReply *reply);
    void dropWebFetch(int ctxId, int httpCode, const std::string &error);

    // 一次"抓网页入库"的上下文(按 ctxId 存, 并行安全: 管理员连点两次不会互相取消)
    struct WebFetchCtx
    {
        JZHttpServerClient *client = nullptr;
        JZObjectPointer guard;         // 页面中途关掉 -> 不再回包(与 respondJsonPooled 同一条约定)
        std::string acceptEncoding;
        std::string url;
        std::string title;
        JZNetworkReply *reply = nullptr;
        int64_t deadline = 0;          // tick 计数; 兜底巡检用
    };
    std::map<int, WebFetchCtx> m_webFetches;
    int m_webSeq = 0;
    JZNetworkAccessManager *m_net = nullptr;   // 懒创建; 只用于"抓网页入库"

    JZKnowledgeStore *m_store = nullptr;   // 所有权在本模块
};

#endif // !JZ_KNOWLEDGE_MODULE_H_
