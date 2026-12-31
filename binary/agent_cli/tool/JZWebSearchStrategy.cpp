#include "JZWebSearchStrategy.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include "JZStd.h"
#include "json/json.h"

using namespace std;

namespace {

// ---------- 公共解析辅助（各策略共用） ----------

string cfgStr(const Json::Value &cfg, const char *key, const string &def = string())
{
    return cfg.isMember(key) && cfg[key].isString() ? cfg[key].asString() : def;
}

int cfgInt(const Json::Value &cfg, const char *key, int def)
{
    return cfg.isMember(key) && (cfg[key].isInt() || cfg[key].isUInt()) ? cfg[key].asInt() : def;
}

// 在 JSON 对象里按多个候选 key 取第一个非空字符串
string searchField(const Json::Value &obj, const vector<string> &keys)
{
    for (const auto &k : keys)
    {
        if (obj.isMember(k) && obj[k].isString())
        {
            string v = obj[k].asString();
            if (!v.empty())
                return v;
        }
    }
    return string();
}

// 接近浏览器的 UA，提高无 key 网页搜索接口的放行率
const char *kSearchUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/126.0 Safari/537.36";

void fillBrowserHeaders(SearchHttpRequest &req)
{
    req.headers["User-Agent"] = kSearchUserAgent;
    req.headers["Accept-Language"] = "zh-CN,zh;q=0.9,en;q=0.8";
    req.headers["Accept"] = "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8";
    req.headers["Accept-Encoding"] = "gzip, deflate";
    req.headers["Upgrade-Insecure-Requests"] = "1";
    req.headers["Sec-Fetch-Dest"] = "document";
    req.headers["Sec-Fetch-Mode"] = "navigate";
    req.headers["Sec-Fetch-Site"] = "none";
    req.headers["Sec-Fetch-User"] = "?1";
}

string urlEncodeQueryRaw(const string &query)
{
    // 展开 {q}：**传原始文本，不预编码**。JZUrl 会对 query 值统一做一次 urlEncode,
    // 若这里先编码成 %E6%B7%B1 会被二次编码成字面 "%E6%B7%B1..." ⇒ 查询完全失效
    // (2026-11-12 实测是"搜索结果与查询无关"的真正原因)。
    // 只清掉会破坏 query 结构的字符(搜索场景下它们等价于空白)。
    string enc;
    enc.reserve(query.size());
    for (char c : query)
    {
        if (c == '&' || c == '=' || c == '#' || c == '?' || c == '%' || c == '+')
            enc.push_back(' ');
        else
            enc.push_back(c);
    }
    return str_trimmed(enc);
}

string expandUrlTemplate(string url, const string &query, int num)
{
    const string enc = urlEncodeQueryRaw(query);
    for (;;)
    {
        size_t pos = url.find("{q}");
        if (pos == string::npos)
            break;
        url.replace(pos, 3, enc);
    }
    for (;;)
    {
        size_t pos = url.find("{n}");
        if (pos == string::npos)
            break;
        url.replace(pos, 3, to_string(num));
    }
    return url;
}

// 全量替换子串（from 为空时原样返回）
void replaceAllStr(string &s, const string &from, const string &to)
{
    if (from.empty())
        return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != string::npos)
    {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

// HTML 实体反转义（注意 &amp; 最后替换，避免二次转义）
string htmlUnescapeStr(const string &s)
{
    string out = s;
    replaceAllStr(out, "&lt;", "<");
    replaceAllStr(out, "&gt;", ">");
    replaceAllStr(out, "&quot;", "\"");
    replaceAllStr(out, "&apos;", "'");
    replaceAllStr(out, "&#39;", "'");
    replaceAllStr(out, "&#x27;", "'");
    replaceAllStr(out, "&nbsp;", " ");
    replaceAllStr(out, "&amp;", "&");
    return out;
}

// 去掉 HTML 标签并按空白折叠（description 片段用）
string stripHtmlTags(const string &s)
{
    string out;
    out.reserve(s.size());
    bool inTag = false;
    for (unsigned char c : s)
    {
        if (c == '<')
            inTag = true;
        else if (c == '>')
            inTag = false;
        else if (!inTag)
            out.push_back((char)c);
    }
    string folded;
    folded.reserve(out.size());
    bool prevSpace = false;
    for (unsigned char c : out)
    {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        {
            if (!prevSpace)
                folded.push_back(' ');
            prevSpace = true;
        }
        else
        {
            folded.push_back((char)c);
            prevSpace = false;
        }
    }
    return str_trimmed(folded);
}

// 取 <tag>..</tag> 的内容（无属性元素；支持 <![CDATA[ .. ]]>）
string rssTagContent(const string &xml, const string &tag)
{
    string open = "<" + tag + ">";
    string close = "</" + tag + ">";
    size_t b = xml.find(open);
    if (b == string::npos)
        return string();
    b += open.size();
    size_t e = xml.find(close, b);
    if (e == string::npos)
        return string();
    string v = xml.substr(b, e - b);
    const string CD = "<![CDATA[";
    if (v.find(CD) == 0 && v.size() >= CD.size() + 3 && v.rfind("]]>") == v.size() - 3)
        v = v.substr(CD.size(), v.size() - CD.size() - 3);
    return v;
}

bool looksRssFeed(const string &body)
{
    return body.find("<rss") != string::npos || body.find("<feed") != string::npos;
}

// 从 RSS/Atom body 里收集 <item>/<entry> 结果（与 JSON 源共用输出格式）
void collectRssResults(const string &body, vector<string> &out)
{
    size_t pos = 0;
    while (pos < body.size())
    {
        size_t itemBeg = body.find("<item", pos);
        if (itemBeg == string::npos)
            break;
        size_t itemEnd = body.find("</item>", itemBeg);
        if (itemEnd == string::npos)
            break;
        string block = body.substr(itemBeg, itemEnd - itemBeg);
        pos = itemEnd + 7;

        string title = htmlUnescapeStr(rssTagContent(block, "title"));
        string link  = htmlUnescapeStr(rssTagContent(block, "link"));
        string desc  = stripHtmlTags(htmlUnescapeStr(rssTagContent(block, "description")));
        if (title.empty() && link.empty() && desc.empty())
            continue;

        string line;
        if (!title.empty())
            line += title + "\n";
        if (!link.empty())
            line += "  " + link + "\n";
        if (!desc.empty())
            line += "  " + desc + "\n";
        if (!line.empty())
            out.push_back(line);
    }
}

// 从 {"error": "..."} 或 {"error": {"message": "..."}} 提取错误原因（DeepSeek 用嵌套对象）
string searchErrorText(const string &body)
{
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(body, root) || !root.isObject() || !root.isMember("error"))
        return string();
    const Json::Value &e = root["error"];
    if (e.isString())
        return e.asString();
    if (e.isObject() && e.isMember("message") && e["message"].isString())
        return e["message"].asString();
    return string();
}

// 从 JSON 数组里收集条目（兼容数组 / results / RelatedTopics 结构，DuckDuckGo 特判 Topics 嵌套）
// preferSummary=true 时优先取 summary（DeepSeek 的长摘要 600~800 字，明确面向模型阅读）
void collectJsonResults(const Json::Value &arr, vector<string> &out, bool preferSummary = false)
{
    for (int i = 0; i < (int)arr.size(); i++)
    {
        const Json::Value &it = arr[i];
        if (!it.isObject())
            continue;

        // DuckDuckGo 的 RelatedTopics 里还嵌套了 Topics，跳过只有子列表的项
        if (it.isMember("Topics") && it["Topics"].isArray() && !it.isMember("FirstURL") && !it.isMember("Text"))
            continue;

        string title   = searchField(it, {"title", "Title", "heading", "result"});
        string url     = searchField(it, {"url", "URL", "href", "link", "FirstURL"});
        string snippet = preferSummary
            ? searchField(it, {"summary", "snippet", "content", "description", "body", "Text"})
            : searchField(it, {"content", "snippet", "summary", "description", "body", "Text"});
        if (title.empty() && !snippet.empty())
        {
            // DuckDuckGo RelatedTopics.Text 形如 "标题 - 摘要"
            size_t dash = snippet.find(" - ");
            if (dash != string::npos)
            {
                title = snippet.substr(0, dash);
                snippet = snippet.substr(dash + 3);
            }
            else
                title = "(无标题)";
        }
        if (url.empty() && title.empty())
            continue;

        string line;
        if (!title.empty())
            line += title + "\n";
        if (!url.empty())
            line += "  " + url + "\n";
        if (!snippet.empty())
            line += "  " + snippet + "\n";
        if (!line.empty())
            out.push_back(line);
    }
}

// 通用 JSON/RSS 解析（GET 模板后端用）
bool parseGenericBody(const string &body, vector<string> &out, string &error, bool preferSummary)
{
    out.clear();
    error.clear();
    string trimmed = str_trimmed(body);
    if (!trimmed.empty() && (trimmed[0] == '{' || trimmed[0] == '['))
    {
        Json::Value root;
        Json::Reader reader;
        if (reader.parse(body, root))
        {
            const Json::Value *arr = nullptr;
            if (root.isArray())
                arr = &root;
            else if (root.isObject())
            {
                if (root.isMember("results") && root["results"].isArray())
                    arr = &root["results"];
                else if (root.isMember("RelatedTopics") && root["RelatedTopics"].isArray())
                    arr = &root["RelatedTopics"];
            }
            if (arr)
            {
                collectJsonResults(*arr, out, preferSummary);
                // 源显式回 error 且无结果（如 200 + {"error": "...", "results": []}）：按失败处理
                if (out.empty())
                {
                    const string errText = searchErrorText(body);
                    if (!errText.empty())
                    {
                        error = errText;
                        return false;
                    }
                }
                return true;
            }
        }
    }
    if (looksRssFeed(body))
    {
        collectRssResults(body, out);
        return true;
    }
    string snippet = body.size() > 300 ? body.substr(0, 300) : body;
    error = "返回内容无法识别（非 JSON/RSS，前 300 字符: " + snippet + "）";
    return false;
}

// ---------- 策略 1: 自建服务（GET 模板 + 通用 JSON·RSS） ----------
class SelfHostedStrategy : public JZSearchStrategy
{
public:
    string type() const override { return "selfhosted"; }

    bool parseConfig(const Json::Value &cfg, string &error) override
    {
        m_url = cfgStr(cfg, "url");
        m_user = cfgStr(cfg, "user");
        m_password = cfgStr(cfg, "password");
        if (m_url.empty())
        {
            error = "selfhosted 后端必须配 url（含 {q}）";
            return false;
        }
        return true;
    }

    SearchHttpRequest buildRequest(const string &query, int num) const override
    {
        SearchHttpRequest req;
        req.url = expandUrlTemplate(m_url, query, num);
        fillBrowserHeaders(req);
        if (!m_user.empty() || !m_password.empty())
        {
            const string cred = m_user + ":" + m_password;
            const JZByteArray b64 = JZByteArray(cred.data(), (int64_t)cred.size()).toBase64();
            req.headers["Authorization"] = "Basic " + string(b64.constData(), (size_t)b64.size());
        }
        req.timeoutMs = 15000;
        return req;
    }

    bool parseResponse(const string &body, int, vector<string> &out, string &error) const override
    {
        return parseGenericBody(body, out, error, false);
    }

private:
    string m_url, m_user, m_password;
};

// ---------- 策略 2: DeepSeek Search API (POST JSON + Bearer) ----------
class DeepSeekStrategy : public JZSearchStrategy
{
public:
    string type() const override { return "deepseek"; }

    bool parseConfig(const Json::Value &cfg, string &error) override
    {
        m_url = cfgStr(cfg, "url", "https://api.deepseek.com/v1/tools/search");
        m_token = cfgStr(cfg, "token");
        if (m_token.empty())
        {
            error = "deepseek 后端必须配 token";
            return false;
        }
        return true;
    }

    SearchHttpRequest buildRequest(const string &query, int num) const override
    {
        // https://api-docs.deepseek.com/zh-cn/api/search/:
        // POST /v1/tools/search + Bearer + JSON body。query 由 Json 序列化自动转义；
        // count 对应 num_results(已夹到 1~20, 接口允许 1~50)。
        Json::Value body(Json::objectValue);
        body["type"] = "text";
        body["query"] = query;
        body["count"] = num;
        body["need_content"] = false;   // 不取网页正文, 减小响应、省 token
        const string payload = Json::FastWriter().write(body);

        SearchHttpRequest req;
        req.method = "POST";
        req.url = m_url;
        req.body = JZByteArray(payload.data(), (int64_t)payload.size());
        req.headers["Content-Type"] = "application/json";
        req.headers["Authorization"] = "Bearer " + m_token;
        req.headers["Accept"] = "application/json";
        req.timeoutMs = 30000;   // 官方文档示例即 30s
        return req;
    }

    bool parseResponse(const string &body, int, vector<string> &out, string &error) const override
    {
        return parseGenericBody(body, out, error, true);   // 优先 summary(面向模型阅读)
    }

private:
    string m_url, m_token;
};

// ---------- 策略 3: Bing (RSS，国内直连；带影子结果识别) ----------
// 见 docs/web-search-design.md §2.1: 必应被判 bot 时会返回 200 + 完整 RSS 结构，
// 但内容降级为"按首字命中"的低质结果，识别判据只有 item 数（正常 9~10，重度降级 2~3）。
class BingStrategy : public JZSearchStrategy
{
public:
    string type() const override { return "bing"; }

    bool parseConfig(const Json::Value &cfg, string &error) override
    {
        m_url = cfgStr(cfg, "url",
                       "https://www.bing.com/search?format=rss&count=15&setlang=zh-CN&cc=CN&q={q}");
        if (m_url.find("{q}") == string::npos)
        {
            error = "bing 后端 url 必须含 {q}";
            return false;
        }
        return true;
    }

    SearchHttpRequest buildRequest(const string &query, int) const override
    {
        SearchHttpRequest req;
        req.url = expandUrlTemplate(m_url, query, 0);
        fillBrowserHeaders(req);
        req.timeoutMs = 15000;
        return req;
    }

    bool parseResponse(const string &body, int, vector<string> &out, string &error) const override
    {
        out.clear();
        error.clear();
        if (!looksRssFeed(body))
        {
            error = "bing 返回非 RSS（可能是限流/验证页）";
            return false;
        }
        collectRssResults(body, out);
        // 重度降级（item < 5）判失败以便回退到下一个源；正常查询恒为 9~10 条，误判代价仅一次请求。
        // 中度降级（10 条但按首字命中）无机械特征，交给模型看标题判断。
        if (out.size() < 5)
        {
            error = "bing 疑似降级/影子结果（仅 " + to_string(out.size()) + " 条）";
            return false;
        }
        return true;
    }

private:
    string m_url;
};

// ---------- 策略 4: Baidu (HTML 结果页 + 验证码/反爬识别) ----------
// 见 docs/web-search-design.md §2: 百度无 cookie 直接 302；带 cookie 第一次 200、
// 第二次即 302 到 wappass 图形验证码，适合作为靠后的兜底候选源。
class BaiduStrategy : public JZSearchStrategy
{
public:
    string type() const override { return "baidu"; }

    bool parseConfig(const Json::Value &cfg, string &error) override
    {
        m_url = cfgStr(cfg, "url", "https://www.baidu.com/s?wd={q}&rn={n}");
        if (m_url.find("{q}") == string::npos)
        {
            error = "baidu 后端 url 必须含 {q}";
            return false;
        }
        return true;
    }

    SearchHttpRequest buildRequest(const string &query, int num) const override
    {
        SearchHttpRequest req;
        req.url = expandUrlTemplate(m_url, query, std::max(num, 10));
        fillBrowserHeaders(req);
        req.timeoutMs = 15000;
        return req;
    }

    bool parseResponse(const string &body, int, vector<string> &out, string &error) const override
    {
        out.clear();
        error.clear();
        // 验证码 / 反爬页 → 硬失败，触发回退
        if (body.find("wappass.baidu.com") != string::npos ||
            body.find("百度安全验证") != string::npos ||
            body.find("验证码") != string::npos)
        {
            error = "baidu 触发验证码/安全验证";
            return false;
        }
        collectBaiduResults(body, out);
        if (out.empty())
        {
            error = "baidu 未解析出结果（可能是登录页/反爬页）";
            return false;
        }
        return true;
    }

private:
    // 从百度 HTML 结果页收集 <h3 class="t"><a href="...">标题</a></h3> 与相邻摘要
    static void collectBaiduResults(const string &body, vector<string> &out)
    {
        size_t pos = 0;
        while (pos < body.size())
        {
            size_t h3 = body.find("<h3", pos);
            if (h3 == string::npos)
                break;
            size_t h3End = body.find("</h3>", h3);
            if (h3End == string::npos)
                break;
            string titleBlock = body.substr(h3, h3End - h3 + 5);
            pos = h3End + 5;

            string url;
            size_t href = titleBlock.find("href=");
            if (href != string::npos)
            {
                size_t q = href + 5;
                char quote = q < titleBlock.size() ? titleBlock[q] : '\0';
                if (quote == '"' || quote == '\'')
                {
                    q++;
                    size_t end = titleBlock.find(quote, q);
                    if (end != string::npos)
                        url = htmlUnescapeStr(titleBlock.substr(q, end - q));
                }
            }
            // 标题 = <a ...>...</a> 内的纯文本
            string title;
            size_t aBeg = titleBlock.find('>');
            if (aBeg != string::npos)
            {
                size_t aEnd = titleBlock.find("</a>", aBeg);
                if (aEnd != string::npos)
                    title = stripHtmlTags(htmlUnescapeStr(titleBlock.substr(aBeg + 1, aEnd - aBeg - 1)));
            }
            if (title.empty() && url.empty())
                continue;

            // 摘要：紧跟 h3 之后的 c-abstract / c-span-last / content-right 文本块
            string desc;
            size_t abs = body.find("c-abstract", pos);
            size_t span = body.find("c-span-last", pos);
            size_t start = string::npos;
            if (abs != string::npos && (span == string::npos || abs < span))
                start = abs;
            else if (span != string::npos)
                start = span;
            if (start != string::npos && start < pos + 4000)
            {
                size_t gt = body.find('>', start);
                size_t close = body.find("</", gt == string::npos ? start : gt + 1);
                if (gt != string::npos && close != string::npos)
                    desc = stripHtmlTags(htmlUnescapeStr(body.substr(gt + 1, close - gt - 1)));
            }

            string line;
            if (!title.empty())
                line += title + "\n";
            if (!url.empty())
                line += "  " + url + "\n";
            if (!desc.empty())
                line += "  " + desc + "\n";
            if (!line.empty())
                out.push_back(line);
        }
    }

    string m_url;
};

}   // namespace

std::shared_ptr<JZSearchStrategy> makeSearchStrategy(const string &type)
{
    // type 必填：空 type 不再默认落到某个后端，配置漏写 type 会明确报错/跳过
    if (type == "selfhosted")
        return std::make_shared<SelfHostedStrategy>();
    if (type == "deepseek")
        return std::make_shared<DeepSeekStrategy>();
    if (type == "bing")
        return std::make_shared<BingStrategy>();
    if (type == "baidu")
        return std::make_shared<BaiduStrategy>();
    return nullptr;
}
