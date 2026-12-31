#include "JZHtmlText.h"

#include <cstdlib>
#include <cstring>
#include <vector>

#include "JZXml.h"

using namespace std;

// ===========================================================================
// 内部辅助
// ===========================================================================
namespace
{

bool htmlIsSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

bool htmlIsDigit(char c) { return c >= '0' && c <= '9'; }
bool htmlIsAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool htmlIsAlnum(char c) { return htmlIsAlpha(c) || htmlIsDigit(c); }
bool htmlIsHex(char c) { return htmlIsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

char htmlLowerChar(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

string htmlLowerStr(const string &s)
{
    string r = s;
    for (char &c : r)
        c = htmlLowerChar(c);
    return r;
}

// 标签名首字符 / 后续字符: 与 JZXml 内部的 isNameStart/isNameChar 对齐(含 ':' 与 UTF-8 高位)
bool htmlTagNameStart(char c)
{
    unsigned char u = (unsigned char)c;
    return htmlIsAlpha(c) || c == '_' || c == ':' || u >= 0x80;
}

bool htmlTagNameChar(char c)
{
    unsigned char u = (unsigned char)c;
    return htmlTagNameStart(c) || htmlIsDigit(c) || c == '-' || c == '.' || u >= 0x80;
}

// HTML 里不需要闭合、XML 必须自闭合的元素
bool isHtmlVoidTag(const string &t)
{
    static const char *k[] = {
        "area", "base", "basefont", "br", "col", "embed", "frame", "hr", "img", "input",
        "isindex", "keygen", "link", "meta", "param", "source", "track", "wbr"
    };
    for (const char *v : k)
        if (t == v)
            return true;
    return false;
}

// 这些元素的内容不算正文(script/style 在清洗阶段已整块删除, 这里再挡一次)。
// nav/footer/aside/form: 导航、页脚、侧栏、搜索/订阅框 —— 纯样板, 进上下文只会挤占 token。
// ⚠ header 不在此列: 文章页的 h1/作者/日期常在 <header> 里, 那是正文的一部分。
bool isHtmlSkipTag(const string &t)
{
    return t == "script" || t == "style" || t == "head" || t == "noscript" ||
           t == "template" || t == "svg" || t == "iframe" || t == "canvas" ||
           t == "nav" || t == "footer" || t == "aside" || t == "form";
}

// 块级元素: 进入/离开时补换行, 免得整页正文被压成一行
bool isHtmlBlockTag(const string &t)
{
    static const char *k[] = {
        "address", "article", "aside", "blockquote", "br", "dd", "div", "dl", "dt",
        "fieldset", "figcaption", "figure", "footer", "form", "h1", "h2", "h3", "h4",
        "h5", "h6", "header", "hr", "li", "main", "nav", "ol", "p", "pre", "section",
        "table", "tbody", "td", "tfoot", "th", "thead", "tr", "ul"
    };
    for (const char *b : k)
        if (t == b)
            return true;
    return false;
}

// ---- 样板块识别(class / id / role) ----
// 关键词按"词"匹配, 不做子串包含: 否则 "ad" 会把 header / loading / read / shadow 全命中,
// 一片一片地误杀正文。class="ad-container" 会被切成 ad + container, 命中 ad;
// class="adsbygoogle" 靠前缀表兜。
bool isHtmlNoiseToken(const string &tok)
{
    static const char *kExact[] = {
        "ad", "ads", "adv", "adbox", "advert", "adverts", "advertisement", "advertising",
        "banner", "banners", "sponsor", "sponsors", "sponsored", "promo", "promos", "promotion",
        "sidebar", "sidebars", "cookie", "cookies", "consent", "gdpr",
        "newsletter", "subscribe", "subscription", "share", "sharing", "sharebar",
        "social", "socials", "related", "recommend", "recommended", "recommendation",
        "recommendations", "comment", "comments", "disqus",
        "footer", "nav", "navbar", "navigation", "menu", "breadcrumb", "breadcrumbs",
        "pagination", "pager", "popup", "modal", "overlay", "toolbar", "widget", "widgets",
        "tagcloud", "tags", "outbrain", "taboola", "adsbygoogle"
    };
    static const char *kPrefix[] = {
        "advert", "sponsor", "promo", "newsletter", "subscribe", "sidebar",
        "breadcrumb", "pagination", "comment", "related", "recommend", "share", "social",
        "outbrain", "taboola", "adsbygoogle"
    };
    for (const char *e : kExact)
        if (tok == e)
            return true;
    for (const char *p : kPrefix)
    {
        size_t n = strlen(p);
        if (tok.size() >= n && tok.compare(0, n, p) == 0)
            return true;
    }
    return false;
}

// class / id 可能是 "post-content ad-slot js-enabled": 按非字母数字切开逐词判
bool isHtmlNoiseName(const string &v)
{
    if (v.empty())
        return false;
    string tok;
    for (size_t i = 0; i <= v.size(); i++)
    {
        char c = (i < v.size()) ? v[i] : ' ';
        if (htmlIsAlnum(c))
        {
            tok.push_back(htmlLowerChar(c));
            continue;
        }
        if (!tok.empty())
        {
            if (isHtmlNoiseToken(tok))
                return true;
            tok.clear();
        }
    }
    return false;
}

bool isHtmlNoiseElement(const JZDomElement &el)
{
    if (isHtmlNoiseName(el.attribute("class")))
        return true;
    if (isHtmlNoiseName(el.attribute("id")))
        return true;
    // 语义化标签的同类信号(比 class 更可靠, 命中率也高)
    string role = htmlLowerStr(el.attribute("role"));
    if (role == "navigation" || role == "complementary" || role == "banner" ||
        role == "contentinfo" || role == "search")
        return true;
    if (htmlLowerStr(el.attribute("aria-hidden")) == "true")
        return true;
    return false;
}

// 按 UTF-8 码点计长度(阈值用"字"而不是字节, 中文页面才不会因为 3 字节/字而误判)
int htmlUtf8Len(const string &s)
{
    int n = 0;
    for (size_t i = 0; i < s.size(); i++)
        if (((unsigned char)s[i] & 0xC0) != 0x80)
            n++;
    return n;
}

// 块内文本量 / 其中链接文本量: 链接占比高 = 导航 / 推荐位 / 标签云
struct HtmlTextStat
{
    int total = 0;
    int link = 0;

    // 非链接文本量。
    // ⚠ 只用"链接占比"判定会把**整页容器**一并杀掉: div.main / div#app / div#root /
    //   div#js_single_page_container 这类容器里装着"全站导航 + 正文", 链接占比天然
    //   60%~90%(实测 www.gov.cn 0.74 / csdn 0.62 / qq 0.75 / open.work.weixin 0.82),
    //   用它判定 ⇒ 整块 continue ⇒ 正文全丢 ⇒ web_fetch 只能报"未解析出可读文本"。
    //   所以要再要求"几乎没有非链接文本"(就是纯链接堆), 才认定它是样板块。
    int prose() const { return total - link; }
};

// 判定要保留多少"非链接文本"才算有正文。取 40: 低于这个数的链接密集块基本就是
// 导航 / 标签云 / 目录页, 丢掉不影响正文; 一旦超过, 说明里面夹着真句子, 必须保留。
const int kLinkDenseMinProse = 40;

// 严格结果短于这么多字时, 怀疑是链接密度规则误杀了整页, 放宽重跑一次(见 toText)
const int kLooseRetryTextLen = 500;

bool htmlIsLinkDenseBlock(const HtmlTextStat &st)
{
    if (st.prose() >= kLinkDenseMinProse)
        return false;
    // 两档: 长块看 50%, 短块要求 80%(短导航常常只有几十个字, 用 50% 兜不住;
    // 但短块阈值放松又会误杀"一句话里带两个链接"的正文段落)
    return (st.total >= 100 && st.link * 2 >= st.total) ||
           (st.total >= 40 && st.link * 5 >= st.total * 4);
}

void htmlStatText(const JZDomNode &node, HtmlTextStat &st, bool inLink, int depth, int maxDepth)
{
    if (depth > maxDepth)
        return;
    for (JZDomNode c = node.firstChild(); !c.isNull(); c = c.nextSibling())
    {
        if (c.isText() || c.isCDATASection())
        {
            int n = htmlUtf8Len(c.nodeValue());
            st.total += n;
            if (inLink)
                st.link += n;
            continue;
        }
        if (!c.isElement())
            continue;
        string tag = htmlLowerStr(c.toElement().tagName());
        if (isHtmlSkipTag(tag))
            continue;
        htmlStatText(c, st, inLink || tag == "a", depth + 1, maxDepth);
    }
}

// 大小写不敏感地找 needle(needle 必须已是小写)
size_t htmlFindCI(const string &s, size_t from, const string &needle)
{
    const size_t n = s.size(), m = needle.size();
    if (m == 0 || m > n)
        return string::npos;
    for (size_t i = from; i + m <= n; i++)
    {
        size_t k = 0;
        while (k < m && htmlLowerChar(s[i + k]) == needle[k])
            k++;
        if (k == m)
            return i;
    }
    return string::npos;
}

// pos 处的 '&' 是否已经是合法实体引用(&amp; / &#123; / &#x1F; / 乃至不认识的 &nbsp;)。
// 只对"裸 &"转义: 全转会把已经转义好的网页写成 &amp;amp;, 正文直接坏掉。
bool htmlAtEntity(const string &s, size_t pos)
{
    size_t i = pos + 1, n = s.size();
    if (i >= n)
        return false;
    if (s[i] == '#')
    {
        i++;
        bool hex = (i < n && (s[i] == 'x' || s[i] == 'X'));
        if (hex)
            i++;
        size_t st = i;
        while (i < n && (hex ? htmlIsHex(s[i]) : htmlIsDigit(s[i])))
            i++;
        return i > st && i < n && s[i] == ';';
    }
    size_t st = i;
    while (i < n && htmlIsAlnum(s[i]))
        i++;
    return i > st && i < n && s[i] == ';';
}

// 文本节点 / 属性值转义(XML 里文本不能有裸 '<', 属性值还不能有裸 '"')
void htmlEscapedAppend(string &out, const string &s, bool attr)
{
    for (size_t i = 0; i < s.size(); i++)
    {
        char c = s[i];
        if (c == '&')
            out += htmlAtEntity(s, i) ? "&" : "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (attr && c == '"')
            out += "&quot;";
        else
        {
            // 保留原始字节(UTF-8 多字节字符会按 char 逐个 append, 语义不变)
            out.push_back(c);
        }
    }
}

void htmlReplaceAll(string &t, const string &from, const string &to)
{
    if (from.empty())
        return;
    size_t p = 0;
    for (;;)
    {
        size_t i = t.find(from, p);
        if (i == string::npos)
            break;
        t.replace(i, from.size(), to);
        p = i + to.size();
    }
}

// 压空白: 连续换行压成最多两个, 其它连续空白压成单空格, 去首尾空白
string htmlSqueeze(const string &s)
{
    string out;
    int nlrun = 0;
    for (char c : s)
    {
        if (c == '\n' || c == '\r')
        {
            nlrun++;
            if (nlrun <= 2)
                out.push_back('\n');
        }
        else if (c == ' ' || c == '\t')
        {
            nlrun = 0;
            if (!out.empty() && out.back() != ' ' && out.back() != '\n')
                out.push_back(' ');
        }
        else
        {
            nlrun = 0;
            out.push_back(c);
        }
    }
    size_t a = out.find_first_not_of(" \t\r\n");
    if (a == string::npos)
        return string();
    size_t b = out.find_last_not_of(" \t\r\n");
    return out.substr(a, b - a + 1);
}

// 只取文本节点: 注释 / 处理指令 / DOCTYPE 本来就不算正文, 块级元素进出补换行。
// 两道样板过滤(只作用于块级元素):
//   ① class / id / role 命中噪声词表 -> 整块丢(广告位、侧栏、订阅框、评论区、页脚导航)
//   ② 链接密度 >= 0.5 且文本 >= 100 字 **且几乎没有非链接文本** -> 整块丢(导航/推荐位/标签云)
//      skipLinkDensity=true 时关掉 ②(宽松重跑用, 见 toText 的兜底分支); ① 始终生效。
void htmlCollectText(const JZDomNode &node, string &out, int depth, int maxDepth, bool skipLinkDensity)
{
    if (depth > maxDepth)
        return;
    for (JZDomNode c = node.firstChild(); !c.isNull(); c = c.nextSibling())
    {
        if (c.isText() || c.isCDATASection())
        {
            out += c.nodeValue();
            continue;
        }
        if (!c.isElement())
            continue;
        JZDomElement el = c.toElement();
        string tag = htmlLowerStr(el.tagName());
        if (isHtmlSkipTag(tag))
            continue;
        bool blk = isHtmlBlockTag(tag);
        if (blk)
        {
            if (isHtmlNoiseElement(el))
                continue;
            if (!skipLinkDensity)
            {
                HtmlTextStat st;
                htmlStatText(c, st, false, 0, maxDepth);
                if (htmlIsLinkDenseBlock(st))
                    continue;
            }
        }
        if (blk)
            out += '\n';
        htmlCollectText(c, out, depth + 1, maxDepth, skipLinkDensity);
        if (blk)
            out += '\n';
    }
}

} // namespace

// ===========================================================================
// JZHtmlText
// ===========================================================================

// 极简 HTML -> 纯文本：去 script/style、块级标签换换行、去其余标签、解实体、压空白。
// ⚠ 只作**兜底**用: 纯字符流处理、没有树结构, 注释里一旦出现 '>' 就会提前结束、
//   把余下部分漏成正文(网页藏指令最顺手的入口)。正常路径见 normalize + JZXml。
string JZHtmlText::fallback(const string &html)
{
    string s = html;

    // 1. 去掉 <script>...</script> 与 <style>...</style>（大小写不敏感）
    auto dropBlock = [&](const char *tag)
    {
        string open = string("<") + tag;
        string close = string("</") + tag + ">";
        string low = s;
        for (char &c : low) c = (char)::tolower((unsigned char)c);
        size_t pos = 0;
        for (;;)
        {
            size_t i = low.find(open, pos);
            if (i == string::npos) break;
            size_t j = low.find(close, i);
            if (j == string::npos) break;
            size_t end = j + close.size();
            s.erase(i, end - i);
            low.erase(i, end - i);
            pos = i;
        }
    };
    dropBlock("script");
    dropBlock("style");

    // 2. 块级标签后补换行，便于阅读
    static const char *brk[] = {
        "<br", "<p", "</p", "<div", "</div", "<li", "</li",
        "<tr", "</tr", "<h1", "<h2", "<h3", "<h4", "<h5", "<h6",
        "</h", "<table", "</table", "<ul", "</ul", "<ol", "</ol",
        "<section", "<article", "<header", "<footer", "<nav"
    };
    for (const char *b : brk)
    {
        string low = s;
        for (char &c : low) c = (char)::tolower((unsigned char)c);
        size_t p = 0;
        for (;;)
        {
            size_t i = low.find(b, p);
            if (i == string::npos) break;
            s.insert(i, "\n");
            low.insert(i, "\n");
            p = i + (int)strlen(b) + 1;
        }
    }

    // 3. 去所有剩余标签 <...>
    {
        string out;
        bool inTag = false;
        for (char c : s)
        {
            if (c == '<') inTag = true;
            else if (c == '>') inTag = false;
            else if (!inTag) out.push_back(c);
        }
        s = out;
    }

    // 4. 解常用实体
    auto replaceAll = [](string &t, const string &from, const string &to)
    {
        size_t p = 0;
        for (;;)
        {
            size_t i = t.find(from, p);
            if (i == string::npos) break;
            t.replace(i, from.size(), to);
            p = i + to.size();
        }
    };
    replaceAll(s, "&nbsp;", " ");
    replaceAll(s, "&amp;", "&");
    replaceAll(s, "&lt;", "<");
    replaceAll(s, "&gt;", ">");
    replaceAll(s, "&quot;", "\"");
    replaceAll(s, "&#39;", "'");
    replaceAll(s, "&apos;", "'");

    // 数字实体 &#NN; / &#xHH;
    for (;;)
    {
        size_t i = s.find("&#");
        if (i == string::npos) break;
        size_t j = s.find(';', i);
        if (j == string::npos) break;
        string num = s.substr(i + 2, j - i - 2);
        int code = 0;
        if (!num.empty() && (num[0] == 'x' || num[0] == 'X'))
            code = (int)strtol(num.c_str() + 1, nullptr, 16);
        else
            code = (int)strtol(num.c_str(), nullptr, 10);
        if (code > 0 && code < 0x110000)
        {
            char buf[5] = {0, 0, 0, 0, 0};
            if (code < 0x80)
                buf[0] = (char)code;
            else if (code < 0x800)
            {
                buf[0] = (char)(0xC0 | (code >> 6));
                buf[1] = (char)(0x80 | (code & 0x3F));
            }
            else if (code < 0x10000)
            {
                buf[0] = (char)(0xE0 | (code >> 12));
                buf[1] = (char)(0x80 | ((code >> 6) & 0x3F));
                buf[2] = (char)(0x80 | (code & 0x3F));
            }
            else
            {
                buf[0] = (char)(0xF0 | (code >> 18));
                buf[1] = (char)(0x80 | ((code >> 12) & 0x3F));
                buf[2] = (char)(0x80 | ((code >> 6) & 0x3F));
                buf[3] = (char)(0x80 | (code & 0x3F));
            }
            s.replace(i, j - i + 1, buf);
        }
        else
            s.replace(i, j - i + 1, "?");
    }

    // 5. 压空白
    return htmlSqueeze(s);
}

// HTML -> 良构 XML 的最小清洗。只做"取正文"需要的几件事, 不做完整 HTML5 树构建
// (隐式闭合/隐式插入是浏览器解析器的活, 这里做不了, 失败由 fallback 兜)。
string JZHtmlText::normalize(const string &html, int maxDepth)
{
    if (maxDepth <= 0)
        maxDepth = 256;   // 防恶意深嵌套把 JZXml 的递归解析打爆栈

    string out;
    out.reserve(html.size() + 256);
    // 合成根: 允许 HTML 片段(多个顶层元素), 也避免 "文档存在多个根元素" 直接失败
    out += "<jzroot>";

    const size_t n = html.size();
    size_t i = 0;
    // 已开未关的标签栈: 借它做 HTML 那种"隐式闭合" —— 真实网页里 <p> / <li> / <div> 漏写
    // 结束标签太常见, 一个漏闭合就让整页退回 fallback 的话, 这个解析路径基本等于没用
    vector<string> stack;

    auto closeTo = [&](size_t keep)
    {
        while (stack.size() > keep)
        {
            out += "</" + stack.back() + ">";
            stack.pop_back();
        }
    };
    // 按名字往上找并关到它; 栈里没有 = 多写的结束标签(</br> 之外的脏数据), 直接丢
    auto closeByName = [&](const string &name)
    {
        for (size_t k = stack.size(); k > 0; k--)
        {
            if (stack[k - 1] == name)
            {
                closeTo(k - 1);
                return;
            }
        }
    };

    while (i < n)
    {
        if (html[i] != '<')
        {
            size_t j = html.find('<', i);
            if (j == string::npos)
                j = n;
            // JZXml 的 parseContent 在**每个子节点前**会 skipSpace, 紧跟在标签后的空白因此
            // 会被吃掉: "Hello <b>world</b> today" 会粘成 "worldtoday"。把段首空白编码成
            // 数字实体(&#32;) 就能活过 skipSpace, 解码后仍是一个空格, 压空白时归并。
            size_t k = i;
            while (k < j && htmlIsSpace(html[k]))
                k++;
            if (k > i)
                out += "&#32;";
            htmlEscapedAppend(out, html.substr(k, j - k), false);
            i = j;
            continue;
        }

        // 注释: 整块丢弃
        if (html.compare(i, 4, "<!--") == 0)
        {
            size_t j = html.find("-->", i + 4);
            i = (j == string::npos) ? n : j + 3;
            continue;
        }

        // <!DOCTYPE ...> / <![CDATA[ ... ]]>
        if (html.compare(i, 2, "<!") == 0)
        {
            if (html.compare(i, 9, "<![CDATA[") == 0)
            {
                size_t j = html.find("]]>", i + 9);
                htmlEscapedAppend(out, (j == string::npos) ? html.substr(i + 9)
                                                          : html.substr(i + 9, j - i - 9), false);
                i = (j == string::npos) ? n : j + 3;
                continue;
            }
            size_t j = html.find('>', i);
            i = (j == string::npos) ? n : j + 1;
            continue;
        }

        // 处理指令
        if (html.compare(i, 2, "<?") == 0)
        {
            size_t j = html.find("?>", i + 2);
            if (j == string::npos)
            {
                j = html.find('>', i + 2);
                i = (j == string::npos) ? n : j + 1;
            }
            else
                i = j + 2;
            continue;
        }

        // 结束标签
        if (html.compare(i, 2, "</") == 0)
        {
            size_t p = i + 2;
            while (p < n && htmlIsSpace(html[p]))
                p++;
            size_t st = p;
            while (p < n && htmlTagNameChar(html[p]))
                p++;
            string name = htmlLowerStr(html.substr(st, p - st));
            size_t j = html.find('>', p);
            i = (j == string::npos) ? n : j + 1;
            // </br> / </img> 这种孤立结束标签: XML 里没有对应开始标签, 会直接判失败
            if (name.empty() || isHtmlVoidTag(name))
                continue;
            closeByName(name);
            continue;
        }

        // 开始标签
        {
            size_t p = i + 1;
            if (p >= n || !htmlTagNameStart(html[p]))
            {
                out += "&lt;";   // 裸 '<'(正文里的 "a < b"): 当文本处理
                i++;
                continue;
            }
            size_t st = p;
            while (p < n && htmlTagNameChar(html[p]))
                p++;
            string name = htmlLowerStr(html.substr(st, p - st));

            // script / style / noscript / template 整块丢: 内容里的 '<'、'&&' 是合法 HTML
            // 但对 XML 是毒药, 而且这些块本来就不算正文(顺带省掉大量解析)
            if (name == "script" || name == "style" || name == "noscript" || name == "template")
            {
                size_t e = htmlFindCI(html, p, "</" + name);
                if (e == string::npos)
                {
                    i = n;
                    continue;
                }
                size_t j = html.find('>', e);
                i = (j == string::npos) ? n : j + 1;
                continue;
            }

            // <body> 隐含结束 <head>(HTML5 允许省略 </head>): 不补这一下, 正文会整段
            // 被当成 head 的内容跳过(取正文时 head 是整棵丢的)
            if (name == "body")
                closeByName("head");

            // 层级过深: 不再开新标签(否则 JZXml 的递归解析可能爆栈); 文字仍按文本保留
            const bool tooDeep = ((int)stack.size() >= maxDepth);

            string attrs;
            bool selfClose = false;
            while (p < n)
            {
                while (p < n && htmlIsSpace(html[p]))
                    p++;
                if (p >= n)
                    break;
                if (html[p] == '>')
                {
                    p++;
                    break;
                }
                if (html[p] == '/')
                {
                    p++;
                    if (p < n && html[p] == '>')
                    {
                        p++;
                        selfClose = true;
                        break;
                    }
                    continue;
                }

                size_t ast = p;
                while (p < n && !htmlIsSpace(html[p]) && html[p] != '=' && html[p] != '>' && html[p] != '/')
                    p++;
                string aname = htmlLowerStr(html.substr(ast, p - ast));
                if (aname.empty())
                {
                    p++;   // 防御: 保证每轮至少前进一个字符, 不会死循环
                    continue;
                }

                while (p < n && htmlIsSpace(html[p]))
                    p++;
                string aval;
                if (p < n && html[p] == '=')
                {
                    p++;
                    while (p < n && htmlIsSpace(html[p]))
                        p++;
                    if (p < n && (html[p] == '"' || html[p] == '\''))
                    {
                        char q = html[p++];
                        size_t vst = p;
                        while (p < n && html[p] != q)
                            p++;
                        aval = html.substr(vst, p - vst);
                        if (p < n)
                            p++;   // 闭引号
                    }
                    else
                    {
                        // 无引号属性值(HTML 允许, XML 不允许): 读到空白/'>' 为止
                        size_t vst = p;
                        while (p < n && !htmlIsSpace(html[p]) && html[p] != '>')
                            p++;
                        aval = html.substr(vst, p - vst);
                        while (!aval.empty() && aval.back() == '/')   // <img src=x/>
                            aval.pop_back();
                    }
                }
                // 没写 '=' 的是布尔属性(HTML 允许): 落成 name=""
                attrs += " " + aname + "=\"";
                htmlEscapedAppend(attrs, aval, true);
                attrs += "\"";
            }

            if (isHtmlVoidTag(name) || selfClose)
                out += "<" + name + attrs + "/>";
            else if (!tooDeep)
            {
                out += "<" + name + attrs + ">";
                stack.push_back(name);
            }
            i = p;
        }
    }

    // 文末仍未闭合的标签: 按栈逆序补上, 否则 JZXml 会报"元素未闭合"整页退回 fallback
    closeTo(0);
    out += "</jzroot>";
    return out;
}

string JZHtmlText::toText(const string &html, const Options &opt)
{
    if (!html.empty() && (opt.maxDomBytes <= 0 || (int)html.size() <= opt.maxDomBytes))
    {
        const string xml = normalize(html, opt.maxDepth);
        JZDomDocument doc;
        string err;
        if (doc.setContent(xml, &err) && !doc.isEmpty())
        {
            const int maxDepth = opt.maxDepth > 0 ? opt.maxDepth : 256;

            string text;
            htmlCollectText(doc.documentElement(), text, 0, maxDepth, /*skipLinkDensity*/ false);
            // JZXml 只解标准实体; 网页里满地都是的 &nbsp; 会原样留下, 这里补最常见的一个
            htmlReplaceAll(text, "&nbsp;", " ");
            string strict = htmlSqueeze(text);
            if (htmlUtf8Len(strict) >= kLooseRetryTextLen)
                return strict;

            // 严格结果过短 ⇒ 怀疑链接密度规则把整页当导航杀空了(门户首页、把内容写在
            //   <a> 里的目录页/帮助中心: 整页容器 + 每个子块都是链接密集, 逐层 continue
            //   ⇒ 只剩几个字 ⇒ web_fetch 直接报"未解析出可读文本")。
            // 宽松重跑: 关掉 ②, class/id/role 噪声过滤仍然生效, 只保留"更长的那个"结果 ——
            //   短的 strict 本来就没有信息量, 用宽松结果不会比空手更差。
            string loose;
            htmlCollectText(doc.documentElement(), loose, 0, maxDepth, /*skipLinkDensity*/ true);
            htmlReplaceAll(loose, "&nbsp;", " ");
            string looseText = htmlSqueeze(loose);
            if (htmlUtf8Len(looseText) > htmlUtf8Len(strict))
                return looseText;
            return strict;
        }
    }
    return fallback(html);
}

// ===========================================================================
// JZHtmlText::toBlocks —— 结构化(标题 + 段落), 给 read_document 用
// ===========================================================================
namespace
{

int htmlHeadingLevel(const string &tag)
{
    if (tag.size() != 2 || tag[0] != 'h' || tag[1] < '1' || tag[1] > '6')
        return 0;
    return tag[1] - '0';
}

// 本身就该单独成段的元素(叶子块); 容器(section/div/article/...)不在此列
bool isHtmlParaTag(const string &t)
{
    return t == "p" || t == "li" || t == "pre" || t == "blockquote" || t == "td" || t == "th" ||
           t == "figcaption" || t == "dd" || t == "dt" || t == "caption" || t == "summary";
}

void htmlPushBlock(vector<JZHtmlText::Block> &out, int level, const string &raw)
{
    string text = htmlSqueeze(raw);
    if (text.empty())
        return;
    JZHtmlText::Block b;
    b.level = level;
    b.text = text;
    out.push_back(b);
}

void htmlWalkBlocks(const JZDomNode &node, vector<JZHtmlText::Block> &out, int depth, int maxDepth, bool skipLinkDensity)
{
    if (depth > maxDepth)
        return;

    string pending;   // 容器里的裸文本(直接写在 <div> 里那种)
    for (JZDomNode c = node.firstChild(); !c.isNull(); c = c.nextSibling())
    {
        if (c.isText() || c.isCDATASection())
        {
            pending += c.nodeValue();
            continue;
        }
        if (!c.isElement())
            continue;

        JZDomElement el = c.toElement();
        const string tag = htmlLowerStr(el.tagName());
        if (isHtmlSkipTag(tag))
            continue;
        if (isHtmlNoiseElement(el))
            continue;

        if (!pending.empty())
        {
            htmlPushBlock(out, 0, pending);
            pending.clear();
        }

        const int level = htmlHeadingLevel(tag);
        if (level > 0 || isHtmlParaTag(tag))
        {
            string text;
            htmlCollectText(c, text, depth + 1, maxDepth, skipLinkDensity);
            htmlPushBlock(out, level, text);
            continue;
        }

        // 容器: 继续向下(section / article / div / main / header / table / ul ...)
        htmlWalkBlocks(c, out, depth + 1, maxDepth, skipLinkDensity);
    }

    if (!pending.empty())
        htmlPushBlock(out, 0, pending);
}

}  // namespace

vector<JZHtmlText::Block> JZHtmlText::toBlocks(const string &html, const Options &opt)
{
    vector<Block> blocks;
    const int maxDepth = opt.maxDepth > 0 ? opt.maxDepth : 256;

    if (!html.empty() && (opt.maxDomBytes <= 0 || (int)html.size() <= opt.maxDomBytes))
    {
        const string xml = normalize(html, maxDepth);
        JZDomDocument doc;
        string err;
        if (doc.setContent(xml, &err) && !doc.isEmpty())
        {
            htmlWalkBlocks(doc.documentElement(), blocks, 0, maxDepth, /*skipLinkDensity*/ false);
            // 与 toText 同口径: 严格结果过短 ⇒ 链接密度规则可能把整页杀空, 宽松重跑一次
            int strictChars = 0;
            for (const Block &b : blocks)
                strictChars += htmlUtf8Len(b.text);
            if (strictChars < kLooseRetryTextLen)
            {
                vector<Block> loose;
                htmlWalkBlocks(doc.documentElement(), loose, 0, maxDepth, /*skipLinkDensity*/ true);
                int looseChars = 0;
                for (const Block &b : loose)
                    looseChars += htmlUtf8Len(b.text);
                if (looseChars > strictChars)
                    blocks.swap(loose);
            }
            if (!blocks.empty())
            {
                for (size_t i = 0; i < blocks.size(); ++i)
                    htmlReplaceAll(blocks[i].text, "&nbsp;", " ");
                return blocks;
            }
        }
    }

    // 退化路径: 洗不成 DOM / 没有块 -> 纯文本按空行分段(level 全 0)
    const string text = toText(html, opt);
    string cur;
    for (size_t i = 0; i <= text.size(); ++i)
    {
        const bool end = (i == text.size());
        if (!end && text[i] != '\n')
        {
            cur += text[i];
            continue;
        }
        const string t = htmlSqueeze(cur);
        if (!t.empty())
            htmlPushBlock(blocks, 0, t);
        cur.clear();
    }
    return blocks;
}

vector<JZHtmlText::Block> JZHtmlText::toBlocks(const string &html)
{
    return toBlocks(html, Options());
}
