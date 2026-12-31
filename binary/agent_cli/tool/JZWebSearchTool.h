#ifndef JZ_WEB_SEARCH_TOOL_H_
#define JZ_WEB_SEARCH_TOOL_H_

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "JZCodeTools.h"      // JZCodeTool / ToolCall
#include "JZWebSearchStrategy.h"
#include "json/json.h"

class JZNetworkAccessManager;
class JZNetworkReply;

// ------------------------------------------------------------------
// web_search: 联网搜索（按序多源回退的异步调度器）
//   每种搜索引擎是一个独立的 JZSearchStrategy 策略，自己解析配置、构造请求、解析响应；
//   本工具只负责按配置顺序逐个尝试、异步发送与失败回退，不认识任何具体搜索引擎。
//   支持策略(type 必填): selfhosted(自建 GET 模板/JSON·RSS) / deepseek / bing / baidu。
//   单源便捷接口: setSearchUrlTemplate / setBasicAuth / setDeepSeekBackend；
//   多源按序回退: setConfigs（server 下发的 search.sources[] 配置 JSON 按此顺序注入）。
//   网络访问管理器由调用方通过 setNetworkAccessManager 注入（所有网络工具共享同一个，
//   代理由调用方在该管理器上统一设置一次，http/https 均生效），工具本身不持有所有权。
// ------------------------------------------------------------------
class JZWebSearchTool : public JZCodeTool
{
public:
    // maxUses: **一次用户请求(runTask)** 最多允许多少次 web_search, 建工具时定死、之后不可改
    //   (额度是配置项, 运行期没有调节场景 —— 留 setter 只会让人以为能中途改)。<=0 = 不限流。
    explicit JZWebSearchTool(int maxUses = 0);

    // 按序注入多个候选源配置（每份为完整源 JSON，由各自策略解析；前面的失败才回退到后面）
    void setConfigs(const std::vector<Json::Value> &configs);
    // 单源便捷接口（设置后只保留一个候选源）
    void setSearchUrlTemplate(const std::string &urlTemplate);
    // HTTP Basic Auth（user/password 都空 = 不加 Authorization 头）
    void setBasicAuth(const std::string &user, const std::string &password);
    // DeepSeek Search API 后端: url 为完整端点, token 为 Bearer API Key
    void setDeepSeekBackend(const std::string &url, const std::string &token);
    // 注入共享的网络访问管理器（非拥有）；代理由调用方在管理器上统一设置
    void setNetworkAccessManager(JZNetworkAccessManager *net);

    // ---- 额度计数 ----
    //   计数单位 = 一次工具调用(一个 query), **不是**底层 HTTP 请求数: 多源回退时一个
    //   query 可能连打 N 个源, 按 HTTP 计数会让"模型换词重搜"这种正常行为白吃额度。
    int maxUses() const { return m_maxUses; }
    int usedCount() const { return m_used; }
    // ⚠ 调用方必须在每次 runTask 开头复位 —— 任务对象是池化复用的, 不复位就会把
    //   上一个任务用掉的额度带过来(表现是"第二个任务一次都搜不了"), 与 enableToolCall()
    //   复位同一条教训。
    void resetUsed() { m_used = 0; }

    virtual void call(const ToolCall &params) override;
    // 取消某次调用：只关掉**它自己**在途的请求，不碰别的调用
    virtual void cancel(const std::string &id) override;

private:
    // ⭐ 每次调用一份上下文 —— 本工具必须支持被并行调用。
    //   "多源回退"天生是异步多步链（一个查询可能连试几个源）。以前把状态放在成员变量里，
    //   并且"新调用会 close 掉上一次在途的请求"：模型一轮里同时发两个 web_search 时互相踩，
    //   旧调用的回调因"reply 已被替换"直接 return ⇒ 那个调用的结果**永远不回**，
    //   而 agent 会一直等它那一格(m_pendingTools) ⇒ 整轮静默停住（2026-10-15 实测）。
    //   现在每调用一份 ctx，各自持有自己的候选队列与在途 reply，互不干扰。
    struct SearchCall
    {
        int ctxId = 0;                     // 本工具内的自增号（不依赖 call.id —— 它可能为空）
        ToolCall call;                     // 原样带着：回包必须用同一个 id
        std::string query;                 // 本轮查询词（回退链多次请求共用）
        int num = 5;                       // 本轮结果条数上限
        std::vector<std::shared_ptr<JZSearchStrategy>> queue;   // 待尝试的候选策略（按序）
        std::shared_ptr<JZSearchStrategy> current;              // 当前在请求的策略
        std::string currentLabel;          // 当前源错误定位用（name/type/url）
        std::string errors;                // 各候选源失败原因累积
        JZNetworkReply *reply = nullptr;   // 本调用在途的请求（由本 ctx 独占）
    };

    void runNextSearch(const std::shared_ptr<SearchCall> &ctx);       // 从候选队列取下一个策略并请求
    void failOverSearch(const std::shared_ptr<SearchCall> &ctx, const std::string &reason); // 切下一个候选源
    void handleReply(const std::shared_ptr<SearchCall> &ctx, JZNetworkReply *reply);
    void parseSearch(const std::shared_ptr<SearchCall> &ctx, const std::string &body);
    void finishSearch(const std::shared_ptr<SearchCall> &ctx, bool ok, const std::string &text);

    JZNetworkAccessManager *m_net = nullptr;   // 非拥有，来自外部注入
    std::vector<std::shared_ptr<JZSearchStrategy>> m_strategies;   // 候选策略队列（按序），空 = 未配置搜索源
    Json::Value m_singleCfg;                   // 单源便捷接口累计的配置（见 setSearchUrlTemplate/setBasicAuth）

    int m_maxUses = 0;                         // 本次用户请求的搜索额度上限; <=0 = 不限流
    int m_used = 0;                            // 已用掉的额度(每次 call 计 1, resetUsed 归零)

    std::map<int, std::shared_ptr<SearchCall>> m_calls;   // 在途调用：ctxId -> ctx
    int m_ctxIdGen = 0;                                   // ctxId 自增（并行调用靠它区分）
};

#endif // !JZ_WEB_SEARCH_TOOL_H_
