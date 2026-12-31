#ifndef JZ_WEB_SEARCH_STRATEGY_H_
#define JZ_WEB_SEARCH_STRATEGY_H_

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "JZByteArray.h"
#include "json/json.h"

// 一个搜索后端的请求描述（由策略构造，JZWebSearchTool 只管按 method 发送）
struct SearchHttpRequest
{
    std::string method = "GET";           // GET / POST
    std::string url;
    std::map<std::string, std::string> headers;   // 附加原始头
    JZByteArray body;                     // POST 请求体（GET 为空）
    int timeoutMs = 15000;
};

// ------------------------------------------------------------------
// 搜索后端策略：每种搜索引擎是一个独立策略，**自己解析自己的配置**、
// 构造请求、解析响应。JZWebSearchTool 只负责按序调度、异步发送与失败回退，
// 不认识任何具体搜索引擎；新增后端只需加一个策略类并在 makeSearchStrategy 注册。
// ------------------------------------------------------------------
class JZSearchStrategy
{
public:
    virtual ~JZSearchStrategy() {}

    virtual std::string type() const = 0;

    // 由后端自己从整份源配置 JSON 里解析所需字段；false = 配置无效(error 给出原因)
    virtual bool parseConfig(const Json::Value &cfg, std::string &error) = 0;

    // 构造本次查询；query 为原始查询词，num 为期望条数
    virtual SearchHttpRequest buildRequest(const std::string &query, int num) const = 0;

    // 解析 2xx 响应体为若干条目（每条为 "标题\n  url\n  摘要" 文本）。
    // 返回 false = 硬失败（验证页/反爬降级/解析不出条目），触发回退到下一个候选源；
    // error 给出原因。例外：明确的"关键词无匹配"（空结果且无错误标记）返回 true + 空 out。
    virtual bool parseResponse(const std::string &resp, int num,
                               std::vector<std::string> &out, std::string &error) const = 0;
};

// 按 type 创建策略："selfhosted" / "deepseek" / "bing" / "baidu"；
// type 必填，空或未知 type 返回 nullptr
std::shared_ptr<JZSearchStrategy> makeSearchStrategy(const std::string &type);

#endif // !JZ_WEB_SEARCH_STRATEGY_H_
