#include "JZDocApi.h"

#include "JZCsv.h"
#include "JZCore/JZDir.h"
#include "JZCore/JZFile.h"
#include "JZCore/JZFileInfo.h"
#include "JZCore/JZStd.h"
#include "JZCore/JZUtf8Iterator.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <regex>
#include <string>
#include <vector>

// ============================================================================
// jzdoc::Document 的默认实现: SnapshotDocument
//
// open 时把后端给出的结构快照(JZDocSnapshot)整理成"节点索引":
//   · nodes      —— 前序排列的节点(标题/段落/表/图/页/sheet), 带 id、父子、块区间
//   · blockNode  —— 每个块归属哪个节点(搜索命中回 id、截断续读用)
//   · chars      —— 每个节点的字符数(大纲里给模型挑)
// 之后 outline/section/search 都只查索引, 不再扫文件。
// ============================================================================

namespace jzdoc
{
namespace
{

std::string lowerAscii(const std::string &s)
{
    std::string out = s;
    for (size_t i = 0; i < out.size(); ++i)
    {
        const unsigned char c = (unsigned char)out[i];
        if (c < 128)
            out[i] = (char)std::tolower(c);
    }
    return out;
}

std::string rightTrimmed(const std::string &s)
{
    size_t n = s.size();
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r'))
        --n;
    return s.substr(0, n);
}

std::string headingMarks(int level)
{
    if (level <= 0)
        return std::string();
    if (level > 6)
        level = 6;
    return std::string((size_t)level, '#') + " ";
}

// Image 块的 style 形如 "image@B2:D6"(xlsx: 图锚在哪个单元格区域)。
// 没有 '@' 时返回空串 = docx/pdf 那种无锚点的图。
std::string anchorOfStyle(const std::string &style)
{
    const size_t at = style.find('@');
    return (at == std::string::npos) ? std::string() : style.substr(at + 1);
}

bool isDigits(const std::string &s)
{
    if (s.empty())
        return false;
    for (size_t i = 0; i < s.size(); ++i)
        if (s[i] < '0' || s[i] > '9')
            return false;
    return true;
}

struct IndexedNode
{
    std::string id;
    Kind kind = Kind::Para;
    int level = 0;
    int parent = -1;
    int section = 0;
    int first = 0;      // 块区间 [first, last)
    int last = 0;
    int chars = 0;      // 含子树
    int blocks = 0;     // 含子树
    std::string title;
};

// ---------------------------------------------------------------------------
// 字符数一律按**码点**算, 不按字节 —— 中文一个字 3 字节, 用 .size() 当"字符数"会:
//   ① 大纲里把中文文档的规模报大 3 倍(模型据此判断要不要分节读);
//   ② maxChars 预算虚高(20000 名义字符实际只给 6600 字);
//   ③ substr(0, maxChars) 从中间切断一个汉字。
// JZUtf8Iterator 是框架里现成的码点迭代器, 这里只包一层。
// ---------------------------------------------------------------------------

// UTF-8 字符串的码点数(= 人眼看到的字符数)
int charCountOf(const std::string &s)
{
    return JZUtf8Iterator::countCodepoints(s);
}

// 按码点数截断, 落点必在码点边界上(不会留半个字)
std::string cutAtChars(const std::string &s, int chars)
{
    if (chars <= 0)
        return std::string();
    JZUtf8Iterator it(s);
    int n = 0;
    while (it.isValid() && n < chars)
    {
        ++it;
        ++n;
    }
    return s.substr(0, (size_t)it.byteIndex());
}

size_t blockCharCount(const JZDocBlock &b)
{
    if (b.type == JZDocBlockType::Image)
        return 0;
    return (size_t)charCountOf(b.text);
}

// ---------------------------------------------------------------------------
// 图片落盘: 后端把图片字节读进内存(JZDocImage::data), 但 read_image 要的是**磁盘路径**。
// open 时顺手写出去, images[].path 才有值 —— 模型才能真的看图。
//
// 目录: opt.imageDir 或 <cwd>/jzdoc_images/<文档名>/; 文件名用包内路径的 basename
// ("word/media/image1.png" → image1.png), 同名不同目录的图靠包内目录前缀区分。
// 写失败只留空 path(退回包内路径), 不让整篇文档失败 —— 图看不到比读不了整篇好。
// ---------------------------------------------------------------------------
void materializeImages(JZDocSnapshot &snap, const std::string &docPath, const std::string &imageDirOpt)
{
    if (snap.images.empty())
        return;

    std::string dir = imageDirOpt;
    if (dir.empty())
        dir = JZDir::currentPath() + "/jzdoc_images/" + JZFileInfo(docPath).baseName();

    JZDir d;
    if (!d.mkpath(dir))
        return;

    std::map<std::string, std::string> written;   // 磁盘路径 → 已写(同名图只写一次)
    for (size_t i = 0; i < snap.images.size(); i++)
    {
        JZDocImage &image = snap.images[i];
        if (image.data.isEmpty())
            continue;

        std::string name = image.name;
        const size_t slash = name.find_last_of('/');
        if (slash != std::string::npos)
            name = name.substr(slash + 1);
        if (name.empty())
            name = str_asprintf("image%zu.%s", i, image.ext.empty() ? "bin" : image.ext.c_str());

        const std::string path = dir + "/" + name;
        std::map<std::string, std::string>::const_iterator seen = written.find(path);
        if (seen != written.end())
        {
            image.path = seen->second;   // 同一路径已被前一张图写出, 复用
            continue;
        }

        JZFile file;
        if (!file.open(path, "wb"))
            continue;
        file.write(image.data);
        file.close();
        written[path] = path;
        image.path = path;
    }
}

class SnapshotDocument final : public Document
{
public:
    SnapshotDocument(const JZDocSnapshot &snap, const std::string &format)
        : m_doc(snap), m_format(format)
    {
        buildIndex();
    }

    std::string format() const override { return m_format; }
    std::string title() const override { return m_doc.title; }
    int charCount() const override { return m_charCount; }
    const JZDocSnapshot &snapshot() const override { return m_doc; }

    JZResult<Outline> outline(const OutlineOptions &opt) const override;
    JZResult<Section> section(const std::string &id, const SectionOptions &opt) const override;
    JZResult<std::vector<Hit>> search(const std::string &query, const SearchOptions &opt) const override;
    JZResult<Section> fullText(const SectionOptions &opt) const override;

private:
    int pushNode(const IndexedNode &n);
    void buildIndex();
    int findNode(const std::string &id) const;
    std::string nodeIdOfBlock(int sec, int block) const;
    std::string renderBlock(const JZDocBlock &b) const;
    // 渲染 [first,last) 的块, 受 maxChars 约束; 返回 true = 被截断
    bool renderRange(int sec, int first, int last, int maxChars, std::string &out,
                     std::vector<std::string> &nextIds) const;
    Section sectionOfNode(int nodeIdx, const SectionOptions &opt) const;
    // txt 的伪章节: 第 g 组 = 根下第 (g-1)*kGroup 段开始的 kGroup 个段落节点
    bool groupRange(int g, int &firstNode, int &lastNode) const;

    JZDocSnapshot m_doc;
    std::string m_format;
    std::vector<IndexedNode> m_nodes;
    std::vector<std::vector<int>> m_blockNode;   // [section][block] -> node index
    std::map<std::string, int> m_byId;
    int m_charCount = 0;
    bool m_hasHeadings = false;   // 有标题 = 大纲用它, 没有才按段落分组(txt/html)

    static const int kTxtGroup = 20;
};

int SnapshotDocument::pushNode(const IndexedNode &n)
{
    const int idx = (int)m_nodes.size();
    m_nodes.push_back(n);
    m_byId[n.id] = idx;
    return idx;
}

void SnapshotDocument::buildIndex()
{
    m_nodes.clear();
    m_byId.clear();
    m_blockNode.clear();
    m_charCount = 0;
    m_hasHeadings = false;

    IndexedNode root;
    root.id = "doc";
    root.kind = Kind::Document;
    pushNode(root);

    m_blockNode.resize(m_doc.sections.size());

    const bool multiSection = m_doc.sections.size() > 1;
    for (size_t s = 0; s < m_doc.sections.size(); ++s)
    {
        const JZDocSection &sec = m_doc.sections[s];
        const int nblocks = (int)sec.blocks.size();
        m_blockNode[s].assign(sec.blocks.size(), 0);

        // 每节前缀和(算节点字符数 / 块数)
        std::vector<int> prefixChars(sec.blocks.size() + 1, 0);
        for (int b = 0; b < nblocks; ++b)
            prefixChars[b + 1] = prefixChars[b] + (int)blockCharCount(sec.blocks[b]);

        int container = 0;   // 这一节的父节点(多节 = Page/Sheet, 单节 = 根)
        if (multiSection)
        {
            IndexedNode sn;
            sn.kind = (m_format == "xlsx") ? Kind::Sheet : Kind::Page;
            sn.id = (sn.kind == Kind::Sheet) ? ("sheet:" + sec.name) : ("p" + std::to_string(s + 1));
            sn.title = sec.name;
            sn.parent = 0;
            sn.section = (int)s;
            sn.first = 0;
            sn.last = nblocks;
            sn.level = (sn.kind == Kind::Page) ? 1 : 0;
            container = pushNode(sn);
        }

        int countP = 0, countT = 0, countImg = 0, countCode = 0;
        std::vector<int> open;   // 单节: 标题栈(根在底)
        open.push_back(0);
        std::map<int, int> childSeq;

        for (int b = 0; b < nblocks; ++b)
        {
            const JZDocBlock &block = sec.blocks[b];
            const bool isHeading = (!multiSection && block.type == JZDocBlockType::Text && block.level > 0);

            if (isHeading)
            {
                const int lvl = block.level;
                while (open.size() > 1)
                {
                    const int top = open.back();
                    if (m_nodes[top].level >= lvl)
                    {
                        m_nodes[top].last = b;
                        open.pop_back();
                    }
                    else
                        break;
                }
                const int parent = open.back();
                const std::string prefix = (parent == 0) ? std::string() : (m_nodes[parent].id + ".");
                IndexedNode hn;
                hn.id = prefix + std::to_string(++childSeq[parent]);
                hn.kind = Kind::Heading;
                hn.level = lvl;
                hn.parent = parent;
                hn.section = (int)s;
                hn.first = b;
                hn.last = b + 1;
                hn.title = rightTrimmed(block.text);
                const int idx = pushNode(hn);
                open.push_back(idx);
                m_blockNode[s][b] = idx;
                m_hasHeadings = true;
                continue;
            }

            IndexedNode leaf;
            leaf.parent = multiSection ? container : open.back();
            leaf.section = (int)s;
            leaf.first = b;
            leaf.last = b + 1;

            if (block.type == JZDocBlockType::Table)
            {
                leaf.kind = Kind::Table;
                leaf.id = "t" + std::to_string(++countT);
                leaf.title = "表格 " + std::to_string(countT);
            }
            else if (block.type == JZDocBlockType::Image)
            {
                leaf.kind = Kind::Image;
                leaf.id = "img" + std::to_string(++countImg);
                leaf.title = block.text;
            }
            else if (block.style.compare(0, 4, "code") == 0)
            {
                leaf.kind = Kind::Code;
                leaf.id = "code" + std::to_string(++countCode);
                leaf.title = "代码块";
            }
            else
            {
                leaf.kind = Kind::Para;
                leaf.id = "p" + std::to_string(++countP);
                leaf.title = rightTrimmed(block.text).substr(0, 40);
            }

            // 多节时子节点 id 带上容器前缀, 保证全局唯一(如 p3.2 / sheet:人员!b12)
            if (multiSection)
            {
                if (leaf.kind == Kind::Page || leaf.kind == Kind::Sheet)
                {
                    /* unreachable */
                }
                const std::string &cid = m_nodes[container].id;
                if (m_nodes[container].kind == Kind::Page)
                {
                    leaf.id = cid + "." + std::to_string(b + 1);
                    leaf.title = "页内块 " + std::to_string(b + 1);
                }
                else
                {
                    leaf.id = cid + "!b" + std::to_string(b + 1);
                }
            }

            const int idx = pushNode(leaf);
            m_blockNode[s][b] = idx;
        }

        while (open.size() > 1)
        {
            m_nodes[open.back()].last = nblocks;
            open.pop_back();
        }
        m_nodes[container].first = 0;
        m_nodes[container].last = nblocks;
        m_nodes[container].chars = prefixChars[nblocks];
        m_nodes[container].blocks = nblocks;
        m_charCount += prefixChars[nblocks];
    }
    m_nodes[0].first = 0;
    m_nodes[0].last = m_doc.sections.empty() ? 0 : (int)m_doc.sections[0].blocks.size();
    m_nodes[0].chars = m_charCount;

    // 字符数 / 块数: 从后往前累(子节点一定在父之后创建)
    for (size_t i = 0; i < m_nodes.size(); ++i)
    {
        if (m_nodes[i].kind == Kind::Page || m_nodes[i].kind == Kind::Sheet || m_nodes[i].kind == Kind::Document)
            continue;
        const JZDocSection &sec = m_doc.sections[m_nodes[i].section];
        int chars = 0;
        for (int b = m_nodes[i].first; b < m_nodes[i].last && b < (int)sec.blocks.size(); ++b)
            chars += (int)blockCharCount(sec.blocks[b]);
        m_nodes[i].chars = chars;
        m_nodes[i].blocks = m_nodes[i].last - m_nodes[i].first;
    }
}

int SnapshotDocument::findNode(const std::string &id) const
{
    std::map<std::string, int>::const_iterator it = m_byId.find(id);
    return it == m_byId.end() ? -1 : it->second;
}

std::string SnapshotDocument::nodeIdOfBlock(int sec, int block) const
{
    if (sec < 0 || sec >= (int)m_blockNode.size())
        return std::string();
    const std::vector<int> &map = m_blockNode[sec];
    if (block < 0 || block >= (int)map.size())
        return std::string();
    return m_nodes[map[block]].id;
}

std::string SnapshotDocument::renderBlock(const JZDocBlock &b) const
{
    if (b.type == JZDocBlockType::Table)
        return b.text.empty() ? std::string() : (b.text + "\n\n");
    if (b.type == JZDocBlockType::Image)
    {
        // 落盘过就用磁盘路径(read_image 打得开), 否则退回包内路径
        std::string name = b.text;
        if (b.image >= 0 && b.image < (int)m_doc.images.size() && !m_doc.images[b.image].path.empty())
            name = m_doc.images[b.image].path;
        // xlsx 的图还带单元格锚点(style = "image@B2:D6"): 一并给出来,
        // 模型才知道这张图讲的是表里哪块内容。
        const std::string anchor = anchorOfStyle(b.style);
        if (anchor.empty())
            return "[图片: " + name + "]\n\n";
        return "[图片: " + name + " @ " + anchor + "]\n\n";
    }
    return headingMarks(b.level) + rightTrimmed(b.text) + "\n\n";
}

bool SnapshotDocument::renderRange(int sec, int first, int last, int maxChars, std::string &out,
                                   std::vector<std::string> &nextIds) const
{
    out.clear();
    nextIds.clear();
    if (sec < 0 || sec >= (int)m_doc.sections.size())
        return false;

    const std::vector<JZDocBlock> &blocks = m_doc.sections[sec].blocks;
    last = std::min(last, (int)blocks.size());
    int used = 0;

    for (int b = std::max(0, first); b < last; ++b)
    {
        const std::string piece = renderBlock(blocks[b]);
        const int pieceChars = charCountOf(piece);
        if (used + pieceChars <= maxChars)
        {
            out += piece;
            used += pieceChars;
            continue;
        }

        if (out.empty())
        {
            // 第一个块就超预算(压缩单行 HTML 那种): 按**码点**切, 并明确告诉调用方
            std::string body = (pieceChars > maxChars) ? cutAtChars(piece, maxChars) : piece;
            out = body;
            out += "\n... 本块超过单次上限(" + std::to_string(maxChars) + " 字符), 已截断\n";
        }
        else
        {
            const std::string id = nodeIdOfBlock(sec, b);
            if (!id.empty())
                nextIds.push_back(id);
            out += "... 已达字符上限 " + std::to_string(maxChars) + ", 从 " +
                   (id.empty() ? std::string("下一块") : id) + " 继续\n";
        }
        return true;
    }
    return false;
}

Section SnapshotDocument::sectionOfNode(int nodeIdx, const SectionOptions &opt) const
{
    Section out;
    const IndexedNode &n = m_nodes[nodeIdx];
    out.node.id = n.id;
    out.node.kind = n.kind;
    out.node.level = n.level;
    out.node.chars = n.chars;
    out.node.blocks = n.blocks;
    out.node.hasChildren = false;
    out.node.title = n.title;
    for (size_t i = 0; i < m_nodes.size(); ++i)
        if (m_nodes[i].parent == nodeIdx)
        {
            out.node.hasChildren = true;
            break;
        }

    if (n.kind == Kind::Document)
    {
        // 整篇: 跨节累计
        int used = 0;
        for (size_t s = 0; s < m_doc.sections.size(); ++s)
        {
            std::string part;
            std::vector<std::string> next;
            const int budget = opt.maxChars - used;
            if (budget <= 0)
            {
                out.truncated = true;
                break;
            }
            SectionOptions sub = opt;
            sub.maxChars = budget;
            const bool cut = renderRange((int)s, 0, (int)m_doc.sections[s].blocks.size(), budget, part, next);
            out.text += part;
            used += (int)part.size();
            if (cut)
            {
                out.truncated = true;
                out.nextIds.insert(out.nextIds.end(), next.begin(), next.end());
                break;
            }
        }
        return out;
    }

    out.truncated = renderRange(n.section, n.first, n.last, opt.maxChars, out.text, out.nextIds);
    return out;
}

bool SnapshotDocument::groupRange(int g, int &firstNode, int &lastNode) const
{
    // 只对根下的"段落叶子"分组(txt)
    std::vector<int> paras;
    for (size_t i = 0; i < m_nodes.size(); ++i)
        if (m_nodes[i].parent == 0 && m_nodes[i].kind == Kind::Para)
            paras.push_back((int)i);
    const int begin = (g - 1) * kTxtGroup;
    if (begin < 0 || begin >= (int)paras.size())
        return false;
    firstNode = paras[begin];
    lastNode = paras[std::min((int)paras.size(), begin + kTxtGroup) - 1];
    return true;
}

JZResult<Outline> SnapshotDocument::outline(const OutlineOptions &opt) const
{
    Outline out;
    out.format = m_format;
    out.title = m_doc.title;
    out.charCount = m_charCount;

    // txt: 没有标题, 按每 kTxtGroup 段合成伪章节(仅展示用)
    if ((m_format == "txt" || m_format == "html") && m_doc.sections.size() == 1 && !m_hasHeadings)
    {
        std::vector<int> paras;
        for (size_t i = 0; i < m_nodes.size(); ++i)
            if (m_nodes[i].parent == 0 && m_nodes[i].kind == Kind::Para)
                paras.push_back((int)i);
        if (paras.empty())
            return JZResult<Outline>::Ok(out);
        int g = 1;
        for (size_t begin = 0; begin < paras.size(); begin += kTxtGroup, ++g)
        {
            const size_t end = std::min(paras.size(), begin + kTxtGroup);
            NodeRef ref;
            ref.kind = Kind::Group;
            ref.id = "g" + std::to_string(g);
            ref.level = 1;
            ref.chars = 0;
            for (size_t k = begin; k < end; ++k)
                ref.chars += m_nodes[paras[k]].chars;
            ref.blocks = (int)(end - begin);
            ref.hasChildren = false;
            ref.title = "第 " + std::to_string(begin + 1) + "-" + std::to_string(end) + " 段";
            out.flat.push_back(ref);
            out.parent.push_back(-1);
        }
        return JZResult<Outline>::Ok(out);
    }

    // 其余: 按节点前序输出; 深度靠 parent 链算
    std::vector<int> depth(m_nodes.size(), 0);
    for (size_t i = 0; i < m_nodes.size(); ++i)
        if (m_nodes[i].parent >= 0)
            depth[i] = depth[m_nodes[i].parent] + 1;

    std::vector<int> outIndex(m_nodes.size(), -1);   // 节点 -> 输出下标
    for (size_t i = 0; i < m_nodes.size(); ++i)
    {
        const IndexedNode &n = m_nodes[i];
        if (n.kind == Kind::Document)
            continue;
        if (depth[i] > std::max(1, opt.maxDepth))
            continue;

        NodeRef ref;
        ref.id = n.id;
        ref.kind = n.kind;
        ref.level = n.level > 0 ? n.level : depth[i];
        ref.chars = n.chars;
        ref.blocks = n.blocks;
        ref.title = n.title;
        for (size_t k = 0; k < m_nodes.size(); ++k)
            if (m_nodes[k].parent == (int)i)
            {
                ref.hasChildren = true;
                break;
            }

        outIndex[i] = (int)out.flat.size();
        out.flat.push_back(ref);

        // 父节点被 maxDepth 截掉时挂到 -1
        out.parent.push_back(n.parent >= 0 ? outIndex[n.parent] : -1);
    }
    return JZResult<Outline>::Ok(out);
}

JZResult<Section> SnapshotDocument::section(const std::string &id, const SectionOptions &opt) const
{
    if (id.empty() || id == "doc")
        return fullText(opt);

    // txt / html 伪章节 gN
    if ((m_format == "txt" || m_format == "html") && !m_hasHeadings && id.size() > 1 && id[0] == 'g' &&
        isDigits(id.substr(1)))
    {
        int firstNode = 0, lastNode = 0;
        if (!groupRange(std::atoi(id.c_str() + 1), firstNode, lastNode))
            return JZResult<Section>::Error("没有这个分组: " + id);

        const IndexedNode &a = m_nodes[firstNode];
        Section out;
        out.node.kind = Kind::Group;
        out.node.id = id;
        out.node.level = 1;
        out.node.title = "第 " + id.substr(1) + " 组";
        out.node.hasChildren = false;
        out.node.chars = 0;
        for (int i = firstNode; i <= lastNode; ++i)
            out.node.chars += m_nodes[i].chars;
        out.node.blocks = lastNode - firstNode + 1;
        // 分组内每段都是独立节点: 从第一段到最后一行的范围(a.section 相同)
        const int lastIdx = lastNode;
        const IndexedNode &z = m_nodes[lastIdx];
        out.truncated = renderRange(a.section, a.first, z.last, opt.maxChars, out.text, out.nextIds);
        return JZResult<Section>::Ok(out);
    }

    const int idx = findNode(id);
    if (idx < 0)
        return JZResult<Section>::Error("没有这个节点: " + id + " (先 outline 拿 id)");
    return JZResult<Section>::Ok(sectionOfNode(idx, opt));
}

JZResult<std::vector<Hit>> SnapshotDocument::search(const std::string &query, const SearchOptions &opt) const
{
    if (query.empty())
        return JZResult<std::vector<Hit>>::Error("query 不能为空");

    std::vector<Hit> hits;
    std::string needle;
    std::regex re;
    const bool useRegex = opt.useRegex;
    if (useRegex)
    {
        try
        {
            re = std::regex(query, opt.caseSensitive ? std::regex::ECMAScript
                                                     : (std::regex::ECMAScript | std::regex::icase));
        }
        catch (const std::regex_error &e)
        {
            return JZResult<std::vector<Hit>>::Error(std::string("正则不合法: ") + e.what());
        }
    }
    else
        needle = opt.caseSensitive ? query : lowerAscii(query);

    const int limit = opt.limit > 0 ? opt.limit : 50;
    const int snip = std::max(0, opt.snippetChars);
    const std::string ellipsis = "…";

    for (size_t s = 0; s < m_doc.sections.size() && (int)hits.size() < limit; ++s)
    {
        const JZDocSection &sec = m_doc.sections[s];
        for (int b = 0; b < (int)sec.blocks.size() && (int)hits.size() < limit; ++b)
        {
            const JZDocBlock &block = sec.blocks[b];
            std::string text = block.text;
            if (block.type == JZDocBlockType::Image && text.empty() && block.image >= 0 &&
                block.image < (int)m_doc.images.size())
                text = m_doc.images[block.image].name;   // 图片按文件名参与搜索
            if (text.empty())
                continue;

            const std::string id = nodeIdOfBlock((int)s, b);
            if (id.empty())
                continue;

            auto addHit = [&](int offset, int len)
            {
                Hit h;
                h.id = id;
                h.offset = offset;
                h.length = len;
                const int from = std::max(0, offset - snip);
                const int to = std::min((int)text.size(), offset + len + snip);
                h.snippet = text.substr((size_t)from, (size_t)(to - from));
                if (from > 0)
                    h.snippet = ellipsis + h.snippet;
                if (to < (int)text.size())
                    h.snippet += ellipsis;
                hits.push_back(h);
            };

            if (useRegex)
            {
                for (std::sregex_iterator it(text.begin(), text.end(), re), end; it != end; ++it)
                {
                    if ((int)hits.size() >= limit)
                        break;
                    addHit((int)it->position(), (int)it->length());
                }
            }
            else
            {
                const std::string hay = opt.caseSensitive ? text : lowerAscii(text);
                size_t pos = hay.find(needle);
                while (pos != std::string::npos)
                {
                    if ((int)hits.size() >= limit)
                        break;
                    addHit((int)pos, (int)needle.size());
                    pos = hay.find(needle, pos + needle.size());
                }
            }
        }
    }
    return JZResult<std::vector<Hit>>::Ok(hits);
}

JZResult<Section> SnapshotDocument::fullText(const SectionOptions &opt) const
{
    Section out;
    out.node.kind = Kind::Document;
    out.node.id = "doc";
    out.node.chars = m_charCount;
    out.node.blocks = m_doc.blockCount();
    out.node.hasChildren = true;
    out.node.title = m_doc.title;

    int used = 0;
    const int maxChars = opt.maxChars > 0 ? opt.maxChars : 20000;
    for (size_t s = 0; s < m_doc.sections.size(); ++s)
    {
        const std::vector<JZDocBlock> &blocks = m_doc.sections[s].blocks;
        for (int b = 0; b < (int)blocks.size(); ++b)
        {
            const std::string piece = renderBlock(blocks[b]);
            const int pieceChars = charCountOf(piece);
            if (used + pieceChars > maxChars)
            {
                const std::string id = nodeIdOfBlock((int)s, b);
                if (!id.empty())
                    out.nextIds.push_back(id);
                out.truncated = true;
                out.text += "... 已达字符上限 " + std::to_string(maxChars) +
                            ", 从 " + (id.empty() ? std::string("下一块") : id) + " 继续\n";
                return JZResult<Section>::Ok(out);
            }
            out.text += piece;
            used += pieceChars;
        }
    }
    return JZResult<Section>::Ok(out);
}

}  // namespace

Document::~Document()
{
}

std::vector<std::string> Factory::supportedFormats()
{
    std::vector<std::string> formats;
    formats.push_back("docx");
    formats.push_back("xlsx");
    formats.push_back("pdf");
    formats.push_back("txt");
    formats.push_back("md");
    formats.push_back("html");
    formats.push_back("csv");
    return formats;
}

JZResult<std::shared_ptr<Document>> Factory::open(const std::string &path, const OpenOptions &opt)
{
    if (!JZFileInfo::exists(path))
        return JZResult<std::shared_ptr<Document>>::Error("document not found: " + path);

    const std::string ext = str_toLower(JZFileInfo(path).suffix());
    JZResult<JZDocSnapshot> ret = JZResult<JZDocSnapshot>::Error("unsupported document format: " + path);
    std::string format;
    if (ext == "docx")
    {
        ret = jzReadDocx(path);
        format = "docx";
    }
    else if (ext == "xlsx")
    {
        ret = jzReadXlsx(path);
        format = "xlsx";
    }
    else if (ext == "pdf")
    {
        ret = jzReadPdf(path);
        format = "pdf";
    }
    else if (ext == "html" || ext == "htm")
    {
        ret = jzReadHtmlFile(path);
        format = "html";
    }
    else if (ext == "md" || ext == "markdown")
    {
        ret = jzReadMarkdown(path);
        format = "md";
    }
    else if (ext == "txt" || ext == "text" || ext == "log")
    {
        ret = jzReadTextFile(path);
        format = "txt";
    }
    else if (ext == "csv")
    {
        // CSV 没有"文档结构"(无标题/无节): 整份文件当成**一张表**, 首行是表头。
        // 走 JZCsv 的严格 RFC 4180 解析, 错误(列数不一致/引号未闭合)原样上抛。
        JZResult<std::vector<std::vector<std::string>>> rows = jzReadCsv(path);
        if (rows.isError())
            return JZResult<std::shared_ptr<Document>>::Error(rows.errorMessage());

        ret = JZResult<JZDocSnapshot>::Ok(JZDocSnapshot());
        JZDocSnapshot &snap = ret.value();
        snap.format = "csv";
        snap.title = JZFileInfo(path).baseName();
        JZDocSection sec;
        sec.name = "table";
        JZDocBlock block;
        block.type = JZDocBlockType::Table;
        block.style = "csv";
        block.table.rows = rows.value();
        block.text = block.table.toMarkdown();
        sec.blocks.push_back(block);
        snap.sections.push_back(sec);
        format = "csv";
    }
    else
        return JZResult<std::shared_ptr<Document>>::Error("unsupported document format: " + path);

    if (ret.isError())
        return JZResult<std::shared_ptr<Document>>::Error(ret.errorMessage());

    JZDocSnapshot snap = ret.value();
    if (snap.format.empty())
        snap.format = format;
    materializeImages(snap, path, opt.imageDir);
    std::shared_ptr<Document> doc(new SnapshotDocument(snap, format));
    return JZResult<std::shared_ptr<Document>>::Ok(doc);
}

}  // namespace jzdoc
