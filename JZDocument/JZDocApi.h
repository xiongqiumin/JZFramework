#ifndef JZ_DOC_API_H_
#define JZ_DOC_API_H_

#include <memory>
#include <string>
#include <vector>

#include "JZCore/JZGlobal.h"
#include "JZCore/JZResult.h"

#include "JZDocSnapshot.h"

// ============================================================================
// JZDocApi —— 文档读取的对外 API
//
// 一句话: 文档 = 一个有行为的对象。open() 拿文档, outline() 看骨架,
//         section(id) 取一段, search(q) 定位; 节点用**稳定 id** 寻址,
//         格式差异收在子类里, 快照(DTO)只做后端输出。
//
// 设计目标(详见 docs/jzdocument-lib-api-design.md):
//   G1 一个入口: jzdoc::Factory::open(path) —— 调用方不看格式
//   G2 三个查询: outline / section / search(另有 fullText 兜底)
//   G3 稳定可寻址: 节点是轻量句柄(id + 数字), 不是指针、不持数据
//   G4 格式特化在子类: pdf 有页、xlsx 有 sheet、docx/md 用标题层级, 接口不假设
//   G5 便宜重复访问: open 后 immutable、查询 const、索引在 open 时建好
//   G6 输出与数据分离: 渲染成 markdown 交给模型, 工具层不拼结构
//
// id 规则(open 时生成, 同一份文件同一次会话内稳定):
//   标题   1 / 1.2 / 1.2.3      段落   p12
//   表格   t3                   图片   img5
//   代码   code7                pdf   p3(页) / p3.2(页内块) / b1(书签)
//   xlsx   sheet:<名> / sheet:<名>!b12      txt: g1(每 20 段的分组)
// ============================================================================

namespace jzdoc
{

enum class Kind
{
    Document,
    Heading,
    Para,
    Code,
    Table,
    Image,
    Page,     // pdf 页
    Sheet,    // xlsx 工作表
    Group,    // txt 的伪章节(每 N 段一组, 仅用于大纲)
};

// 轻量句柄: 只有 id + 数字; 内容一律经 Document 取
struct JZFRAMEWORK_API NodeRef
{
    std::string id;
    Kind kind = Kind::Para;
    int level = 0;         // Heading / Page 层级
    int chars = 0;         // 该节点(含子树)的正文字符数
    int blocks = 0;        // 该节点(含子树)的块数
    bool hasChildren = false;
    std::string title;     // Heading / Page / Sheet 的标题
};

struct JZFRAMEWORK_API OutlineOptions
{
    int maxDepth = 9;
};

struct JZFRAMEWORK_API Outline
{
    std::string format;
    std::string title;
    int charCount = 0;
    std::vector<NodeRef> flat;   // 前序遍历(= 阅读顺序)
    std::vector<int> parent;     // 与 flat 对齐: 父下标, -1 = 顶层
};

struct JZFRAMEWORK_API SectionOptions
{
    // 单次返回的**字节**预算(UTF-8 字节, 与 read_file / web_fetch 的 max_bytes 同口径)。
    // 为什么按字节: 真正的约束是上下文/请求体的字节数(中文 1 字 3 字节), 而且是整数可验证的
    // 硬边界 —— 按"字符"计会把它藏起来。截断永远切在码点边界上(见 str_utf8_truncate)。
    int maxBytes = 20000;
};

struct JZFRAMEWORK_API Section
{
    NodeRef node;
    std::string text;                  // 渲染好的 markdown(标题带 #, 表转 md, 图占位)
    bool truncated = false;
    std::vector<std::string> nextIds;  // 截断时从这里继续读
};

struct JZFRAMEWORK_API SearchOptions
{
    bool useRegex = false;
    bool caseSensitive = false;
    int limit = 50;
    int snippetChars = 80;      // 命中片段: 前后各多少字符
};

struct JZFRAMEWORK_API Hit
{
    std::string id;      // 命中节点(可直接喂 section)
    int offset = 0;      // 节点内字符偏移
    int length = 0;
    std::string snippet;
};

struct JZFRAMEWORK_API OpenOptions
{
    // 图片字节落盘目录(空 = <cwd>/jzdoc_images/<文档名>/)。落盘后 images[].path 非空,
    // read_image 才打得开 —— 包内路径("word/media/image1.png")模型是拿不到的。
    std::string imageDir;
    // pdf 后端 exe(空 = 自动找: 环境变量 JZDOC_PDF_CLI → exe 同目录 → PATH)
    std::string pdfCliPath;
};

// ---------------------------------------------------------------------------
class JZFRAMEWORK_API Document
{
public:
    virtual ~Document();

    virtual std::string format() const = 0;
    virtual std::string title() const = 0;
    virtual int charCount() const = 0;

    virtual JZResult<Outline> outline(const OutlineOptions &opt = OutlineOptions()) const = 0;
    virtual JZResult<Section> section(const std::string &id, const SectionOptions &opt = SectionOptions()) const = 0;
    virtual JZResult<std::vector<Hit>> search(const std::string &query,
                                              const SearchOptions &opt = SearchOptions()) const = 0;

    // 整篇(受预算; 工具层 mode=full 用)
    virtual JZResult<Section> fullText(const SectionOptions &opt = SectionOptions()) const = 0;

    // 后端/DTO 出口(jzpdf JSON / 管理台预览 / 测试基线); 工具层不直接用
    virtual const JZDocSnapshot &snapshot() const = 0;
};

// ---------------------------------------------------------------------------
class JZFRAMEWORK_API Factory
{
public:
    static JZResult<std::shared_ptr<Document>> open(const std::string &path,
                                                    const OpenOptions &opt = OpenOptions());
    static std::vector<std::string> supportedFormats();   // docx/xlsx/pdf/txt/md/html/csv
};

}  // namespace jzdoc

#endif // !JZ_DOC_API_H_
