#include "JZDocumentTools.h"

#include "JZDocApi.h"

#include "JZCore/JZFileInfo.h"
#include "JZCore/JZStd.h"

#include <algorithm>
#include <string>
#include <vector>

using namespace std;

namespace
{

ToolDefine makeDef(const string &name, const string &desc, const vector<ParamSchema> &params,
                   const vector<string> &required)
{
    ToolDefine def;
    def.name = name;
    def.description = desc;
    def.parameters = params;
    def.required_parameters = required;
    return def;
}

const char *kindName(jzdoc::Kind kind)
{
    switch (kind)
    {
    case jzdoc::Kind::Document: return "文档";
    case jzdoc::Kind::Heading:  return "标题";
    case jzdoc::Kind::Para:     return "段落";
    case jzdoc::Kind::Code:     return "代码";
    case jzdoc::Kind::Table:    return "表格";
    case jzdoc::Kind::Image:    return "图片";
    case jzdoc::Kind::Page:     return "页";
    case jzdoc::Kind::Sheet:    return "工作表";
    case jzdoc::Kind::Group:    return "分组";
    }
    return "";
}

string numText(int n)
{
    return to_string(n);
}

string outlineText(const jzdoc::Outline &out, int maxChars)
{
    string text;
    text += "文档: ";
    text += out.title.empty() ? string("(无标题)") : out.title;
    text += "  (" + out.format + ", " + numText(out.charCount) + " 字符, " + numText((int)out.flat.size()) +
            " 个节点)\n";
    if (out.flat.empty())
        return text + "(空文档)\n";

    vector<int> depth(out.flat.size(), 0);
    for (size_t i = 0; i < out.flat.size(); ++i)
    {
        int p = i < out.parent.size() ? out.parent[i] : -1;
        depth[i] = (p >= 0 && p < (int)i) ? (depth[p] + 1) : 0;
    }

    size_t shown = 0;
    for (size_t i = 0; i < out.flat.size(); ++i)
    {
        const jzdoc::NodeRef &n = out.flat[i];
        string line(2 * (size_t)depth[i], ' ');
        line += "[" + n.id + "] ";
        line += n.title.empty() ? string("(无标题)") : n.title;
        line += "  · " + string(kindName(n.kind));
        if (n.level > 0 && (n.kind == jzdoc::Kind::Heading || n.kind == jzdoc::Kind::Page))
            line += " L" + numText(n.level);
        line += " · " + numText(n.chars) + " 字符";
        line += "\n";

        if ((int)(text.size() + line.size()) > maxChars)
        {
            text += "... 大纲已达字符上限(" + numText(maxChars) + "), 共 " + numText((int)out.flat.size()) +
                    " 项; 用 max_chars 调大或直接 section 读已知 id\n";
            return text;
        }
        text += line;
        ++shown;
    }
    if (shown > 0)
        text += "\n读取某一节: mode=section, target=<id>; 搜关键词: mode=search, query=...\n";
    return text;
}

string sectionText(const jzdoc::Section &sec)
{
    string text;
    text += "[" + sec.node.id + "] ";
    text += sec.node.title.empty() ? string("(无标题)") : sec.node.title;
    text += "  (" + numText(sec.node.chars) + " 字符)\n\n";
    text += sec.text.empty() ? string("(这一节没有正文)\n") : sec.text;
    if (sec.truncated)
    {
        text += "\n... 本节被截断";
        if (!sec.nextIds.empty())
        {
            text += ", 继续读: ";
            for (size_t i = 0; i < sec.nextIds.size() && i < 8; ++i)
                text += (i ? ", " : "") + sec.nextIds[i];
        }
        text += "\n";
    }
    return text;
}

}  // namespace

JZReadDocumentTool::JZReadDocumentTool()
{
    vector<ParamSchema> params;
    params.push_back(makeParam("path", ParamType::String, "文档路径（相对工作区或绝对路径）"));
    params.push_back(makeParam("mode", ParamType::String,
                               "outline(默认)=大纲 / section=读某一节 / search=搜关键词 / full=整篇"));
    params.push_back(makeParam("target", ParamType::String, "mode=section 时要读的节点 id（来自 outline）"));
    params.push_back(makeParam("query", ParamType::String, "mode=search 时的关键词"));
    params.push_back(makeParam("max_chars", ParamType::Number,
                               "本次返回的最大字符数（默认 20000，范围 500~200000）"));
    params.push_back(makeParam("max_depth", ParamType::Number, "outline 的最大层级（默认 9）"));
    params.push_back(makeParam("regex", ParamType::Boolean, "search 时把 query 当正则（默认 false）"));
    params.push_back(makeParam("reload", ParamType::Boolean, "忽略缓存重新解析（默认 false）"));

    setToolDefine(makeDef("read_document",
                          "结构化读取文档：支持 docx / xlsx / pdf / txt / md / html。\n"
                          "⭐ **先大纲再读节**：mode=outline 拿到每个节点的 id 与字符数，"
                          "再用 mode=section + target=<id> 只读需要的部分；"
                          "搜索用 mode=search + query（命中会回 id，可再 section 读上下文）。\n"
                          "pdf 的页是 p1..pN（页内块 p3.2）；xlsx 的工作表是 sheet:<名字>；"
                          "docx/md 的章节是 1 / 1.2 / 1.2.3 这种编号。\n"
                          "⚠ 大文件别用 mode=full：它会按 max_chars 截断；要整篇就分节读。",
                          params, {"path"}));
}

shared_ptr<jzdoc::Document> JZReadDocumentTool::acquire(const string &abs, bool reload, string &error)
{
    JZFileInfo info(abs);
    if (!info.exists() || !info.isFile())
    {
        error = "文件不存在: " + abs;
        return nullptr;
    }

    const int size = info.size();
    const long long mtime = info.lastModified();
    ++m_tick;

    auto it = m_cache.find(abs);
    if (!reload && it != m_cache.end() && it->second.lastModified == mtime && it->second.size == size)
    {
        it->second.usedAt = m_tick;
        return it->second.doc;
    }

    jzdoc::OpenOptions opt;
    JZResult<shared_ptr<jzdoc::Document>> ret = jzdoc::Factory::open(abs, opt);
    if (ret.isError())
    {
        error = ret.errorMessage();
        return nullptr;
    }

    CacheEntry entry;
    entry.doc = ret.value();
    entry.lastModified = mtime;
    entry.size = size;
    entry.usedAt = m_tick;
    m_cache[abs] = entry;

    // 简易 LRU: 只留最近用过的 4 份(文档可能很大, 别无限攒)
    while (m_cache.size() > 4)
    {
        auto oldest = m_cache.begin();
        for (auto c = m_cache.begin(); c != m_cache.end(); ++c)
            if (c->second.usedAt < oldest->second.usedAt)
                oldest = c;
        m_cache.erase(oldest);
    }
    return entry.doc;
}

void JZReadDocumentTool::release(const string &abs, const shared_ptr<jzdoc::Document> &doc)
{
    auto it = m_cache.find(abs);
    if (it != m_cache.end() && it->second.doc == doc)
        it->second.usedAt = ++m_tick;
}

void JZReadDocumentTool::call(const ToolCall &params)
{
    const string rel = params.params.get("path", "").asString();
    if (rel.empty())
    {
        finish(params, false, "参数 path 不能为空");
        return;
    }

    const string abs = fullPath(rel);
    DenyReason ret = checkPathPermission(ToolOperator::Read, abs);
    if (ret != DenyReason::None)
    {
        finish(params, false, denyReasonText(ret), DenyReason::PathOutside);
        return;
    }

    int maxChars = params.params.get("max_chars", 20000).asInt();
    if (maxChars < 500)
        maxChars = 500;
    if (maxChars > 200000)
        maxChars = 200000;
    int maxDepth = params.params.get("max_depth", 9).asInt();
    if (maxDepth < 1)
        maxDepth = 1;
    const bool reload = params.params.get("reload", false).asBool();

    string error;
    shared_ptr<jzdoc::Document> doc = acquire(abs, reload, error);
    if (!doc)
    {
        finish(params, false, error);
        return;
    }

    string mode = params.params.get("mode", "outline").asString();
    if (mode.empty())
        mode = "outline";
    mode = str_toLower(mode);

    if (mode == "outline")
    {
        jzdoc::OutlineOptions opt;
        opt.maxDepth = maxDepth;
        JZResult<jzdoc::Outline> out = doc->outline(opt);
        if (out.isError())
        {
            finish(params, false, out.errorMessage());
            return;
        }
        finish(params, true, outlineText(out.value(), maxChars));
        release(abs, doc);
        return;
    }

    if (mode == "section")
    {
        const string target = params.params.get("target", "").asString();
        if (target.empty())
        {
            finish(params, false, "mode=section 需要 target(节点 id); 先 mode=outline 看 id");
            return;
        }
        jzdoc::SectionOptions opt;
        opt.maxChars = maxChars;
        JZResult<jzdoc::Section> sec = doc->section(target, opt);
        if (sec.isError())
        {
            finish(params, false, sec.errorMessage());
            return;
        }
        finish(params, true, sectionText(sec.value()));
        release(abs, doc);
        return;
    }

    if (mode == "search")
    {
        const string query = params.params.get("query", "").asString();
        if (query.empty())
        {
            finish(params, false, "mode=search 需要 query");
            return;
        }
        jzdoc::SearchOptions opt;
        opt.useRegex = params.params.get("regex", false).asBool();
        opt.snippetChars = 60;
        JZResult<vector<jzdoc::Hit>> hits = doc->search(query, opt);
        if (hits.isError())
        {
            finish(params, false, hits.errorMessage());
            return;
        }

        const vector<jzdoc::Hit> &list = hits.value();
        string text = "搜索 \"" + query + "\": " + numText((int)list.size()) + " 处命中\n";
        if (list.empty())
        {
            text += "没找到。换个关键词，或先 mode=outline 看结构。\n";
            finish(params, true, text);
            release(abs, doc);
            return;
        }
        size_t used = text.size();
        for (size_t i = 0; i < list.size(); ++i)
        {
            string line = "[" + list[i].id + "] @" + numText(list[i].offset) + "  " + list[i].snippet + "\n";
            if ((int)(used + line.size()) > maxChars)
            {
                text += "... 命中太多, 已达本次字符上限; 缩小关键词或调大 max_chars\n";
                break;
            }
            text += line;
            used += line.size();
        }
        text += "\n读命中上下文: mode=section, target=<上面的 id>\n";
        finish(params, true, text);
        release(abs, doc);
        return;
    }

    if (mode == "full")
    {
        jzdoc::SectionOptions opt;
        opt.maxChars = maxChars;
        JZResult<jzdoc::Section> sec = doc->fullText(opt);
        if (sec.isError())
        {
            finish(params, false, sec.errorMessage());
            return;
        }
        finish(params, true, sectionText(sec.value()));
        release(abs, doc);
        return;
    }

    finish(params, false, "未知的 mode: " + mode + "(支持 outline / section / search / full)");
}
