# JZDocument 库 API 设计（类化：大纲 / 章节 / 搜索）

> 状态：P0 已实现（`JZDocApi.h/.cpp` + 测试；旧门面已下线）；P1 `read_document` 已接入（docx/xlsx/pdf/txt/md/html）
> 范围：`JZDocument/`（docx / xlsx / pdf / txt / md）
> 关联：`docs/web-search-design.md`（web_fetch 的 HTML→文本在 P2 接进来）、`docs/code-agent-design.md`（`read_document` 工具）

---

## 0. 一句话

文档 = **一个有行为的对象**：`open()` 拿文档，`outline()` 看骨架，`section(id)` 取一段，`search(q)` 定位；
节点用稳定 id 寻址，格式差异收在子类里，结构快照只做后端 DTO。

---

## 1. 设计目标

**G1 一个入口。** `jzdoc::Factory::open(path)` 按后缀分派，返回 `shared_ptr<Document>`；调用方不关心是哪种格式、也不做 `if (format == ...)`。

**G2 三个查询覆盖"读文档"的全部动作。**
- `outline()` —— 先看骨架（层级 + 每节字符数），让调用方决定读哪；
- `section(id)` —— 按 id 取一段（含子树），带预算截断与续读入口；
- `search(query)` —— 关键词定位，命中直接回一个可喂给 `section` 的 id。

**G3 稳定可寻址的节点。** 每个可读单元有 open 时生成、会话内不变的 id（`1.2` / `p12` / `p3` / `sheet:人员!r12`）；节点是**轻量句柄**（id + 数字），不是指针、不持数据，因此可安全地出现在工具结果与多轮对话里。

**G4 格式特化藏在子类里。** 新增格式 = 加一个 `Document` 实现 + 注册，不动调用方；"pdf 有页、md 无页"这类差异由实现决定，接口不假设。

**G5 便宜地重复访问。** open 后对象 immutable、查询方法 `const` ⇒ 可缓存 `shared_ptr`、可并发共享；大纲/搜索走 open 时建好的索引，不是每次现扫。

**G6 输出与数据分离。** 结构快照（`JZDocResult`）退化成后端 DTO 与 JSON 契约；对外只有"文档对象 + 渲染好的 markdown 文本"，工具层不拼结构。

非目标：排版/渲染、写回、OCR、全文索引服务、跨文档检索。

---

## 2. 概念与"页"的界定

三层：`JZDocFactory`（开文档）→ `JZDocDocument`（一份文档）→ `JZDocNodeRef`（节点句柄）。

**"页"只在格式天然具备页边界时存在**：

| 格式 | 容器（section） | 节点 id | 大纲来源 |
|---|---|---|---|
| **pdf** | **页**（`p1`…`pN`） | `p3`；页内块 `p3.2` | 有书签 → 书签树（`b1`/`b1.2`）；无书签 → 每页首个文本块当标题（`pN` + 首行预览），层级恒为 1 |
| pptx（P2） | 幻灯片（`s1`…） | `s1`；文本框 `s1.3` | 每页标题占位符（无则首行） |
| xlsx | 工作表（`sheet:<name>`） | `sheet:人员`；行 `sheet:人员!r12` | sheet 名一层；表头行当叶子 |
| docx | 单段 `document` | 标题 `1` / `1.2`；段落 `p12`；表 `t3`；图 `img5` | 标题层级（`outlineLvl`） |
| **md** | 单段 `document` | 标题 `1` / `1.2`；段落 `p12`；代码 `code7`；表 `t3` | `#`…`######` 层级 |
| txt | 单段 `document` | 段落 `p1`…（空行分段） | 无标题：按"每 N 段"合成伪章节（N=20，仅用于大纲展示） |
| html | 单段 `document` | 标题 `1`/`1.1`（h1–h6）；段落 `pN` | 有 h1–h6 就用真标题树；没有（div/CSS 布局的页面）才按 20 段合成伪章节 |

**md 要不要"页"？不要。**
- 页是**排版产物**（纸张/打印），md 本身没有页边界；硬造伪页会让 id 随字号/渲染器变化，破坏稳定性；
- md 的天然导航单位是**标题层级**；文本定位用"字符偏移 + 段落 id"足够；
- 真需要"按长度切块"，那是 `max_bytes` 截断 + `nextIds` 的职责，不是文档结构。

**docx 同理没有页**：OOXML 不保存分页（那是 Word 打开时的排版结果），只有"分节符"（`w:sectPr`），语义是版面（纸张/页边距），不是内容分页；解析它没有意义。若以后真要"按纸页看"，只能用 Word 的渲染引擎，不做。

---

## 3. 头文件草案

```cpp
// JZDocument/JZDocApi.h
namespace jzdoc
{

enum class Kind
{
    Document, Heading, Para, Code, List, Table, Image, Page, Sheet, Row,
};

// 轻量句柄：只有 id + 数字，不持有数据；内容一律经 doc 取
struct JZDocNodeRef
{
    std::string id;      // 见 §2 的 id 规则（open 时生成，会话内稳定）
    Kind kind = Kind::Para;
    int level = 0;       // Heading / 书签层级
    int chars = 0;       // 子树正文字符数（outline 用来给模型挑）
    int blocks = 0;      // 子树块数
    bool hasChildren = false;
    std::string title;   // Heading / Page / Sheet 的标题（其余为空）
};

struct OutlineOptions
{
    int maxDepth = 9;
    bool withPreview = false;   // 每个节点带首行预览（+token，按需开）
    int previewChars = 60;
};

struct Outline
{
    std::string format;   // "pdf" / "docx" / ...
    std::string title;
    int charCount = 0;
    std::vector<JZDocNodeRef> flat;      // 前序遍历（id 顺序 = 阅读顺序）
    std::vector<int> parent;             // 与 flat 对齐：父下标，-1 = 根
};

struct SectionOptions
{
    int maxBytes = 20000;     // 字节预算（UTF-8 字节，与 read_file / web_fetch 的 max_bytes 同口径）
    bool includeChildren = true;
};

struct Section
{
    JZDocNodeRef node;
    std::string text;               // 已渲染（markdown 口径：标题带 #，表转 md，图占位）
    bool truncated = false;
    std::vector<std::string> nextIds;   // 截断时从这里继续
};

struct SearchOptions
{
    bool useRegex = false;
    bool caseSensitive = false;
    int limit = 50;
    int snippetChars = 80;      // 命中片段前后各多少字
};

struct Hit
{
    std::string id;         // 命中节点（可直接喂 section）
    int offset = 0;         // 节点内字符偏移
    int length = 0;
    std::string snippet;
};

struct OpenOptions
{
    int maxPages = 0;                 // pdf: 只解析前 N 页（0 = 全部）
    bool loadImages = false;          // 默认不读图片字节，只留元信息
    std::string pdfCliPath;           // 空 = 自动找 jzpdf
};

class JZFRAMEWORK_API Document
{
public:
    virtual ~Document();

    virtual std::string format() const = 0;
    virtual std::string title() const = 0;
    virtual int charCount() const = 0;

    virtual JZResult<Outline> outline(const OutlineOptions &opt = {}) const = 0;
    virtual JZResult<Section> section(const std::string &id, const SectionOptions &opt = {}) const = 0;
    virtual JZResult<std::vector<Hit>> search(const std::string &query,
                                              const SearchOptions &opt = {}) const = 0;

    // 整篇（受预算；工具层 mode=full 用）
    virtual JZResult<Section> fullText(const SectionOptions &opt = {}) const = 0;

    // 后端/DTO 出口（jzpdf JSON、管理台预览、测试基线）；工具层不直接用
    virtual const JZDocSnapshot &snapshot() const = 0;
};

class JZFRAMEWORK_API Factory
{
public:
    static JZResult<std::shared_ptr<Document>> open(const std::string &path,
                                                    const OpenOptions &opt = {});
    static std::vector<std::string> supportedFormats();   // docx/xlsx/pdf/txt/md/html
};

} // namespace jzdoc
```

结构快照已改名为 `JZDocSnapshot`（`JZDocSnapshot.h`），只作为后端 reader 的输出与 `jzpdf` 的 JSON 契约；对外 API 见 `JZDocApi.h`。

---

## 4. 行为约定

### 4.1 id 生成（open 时一次，之后不变）

- 标题编号：同级自增，`1` / `1.2` / `1.2.3`；跳过层级按父节点续号；
- 段落：`p<N>`（N = 文档内块序号，从 1 起）；
- 表格 / 图片 / 代码：`t<N>` / `img<N>` / `code<N>`；
- pdf：页 `p<N>`，页内块 `p<N>.<M>`；书签 `b<N>` / `b<N>.<M>`；
- xlsx：`sheet:<名字>` / `sheet:<名字>!r<N>`；
- **无标题文档**（txt）：`p1`…；outline 里按每 20 段合成 `p1-p20` 这样的伪章节（kind=Heading，level=1），仅用于展示。

id 的稳定性：同一份文件、同一次 open 内恒定；文件变更后允许变化（缓存 key 用 path+mtime+size）。

### 4.2 截断

- `section(id)` 渲染该节点及其子树，超过 `maxBytes`（字节）时**按块边界**截断（不切半句），
  `truncated=true`，`nextIds` 给出下一批可读的 id（兄弟或子节点）；
- 单块本身超预算（一行几 MB 的压缩 HTML）→ 按字节切（落点退回码点边界，不留半个汉字），
  尾部注明"本块被截断，offset 续读"。

### 4.3 搜索

- 默认**子串、大小写不敏感**；`useRegex` 才编译正则（失败即报错，不静默返回空）；
- 命中单位 = 节点（段落/单元格/页），返回节点 id + 节点内偏移 + 片段；
- 跨节点的短语不匹配（P2 可加"整篇滑动窗口"，第一版不做）；
- `limit` 命中数上限，结果里带 `total` 提示被截断。

---

## 5. 生命周期 / 线程 / 缓存

- `open()` 返回 `shared_ptr<Document>`；**open 后 immutable**，所有查询方法 `const` ⇒ 可跨工具调用共享、无需加锁；
- 工具层（`read_document`）按 `path + mtime + size` 做 LRU（2~4 条），同一轮里"先 outline 再 section"不重复解析；
- 节点句柄不持有文档指针，**只能在所属 doc 生命周期内使用**（句柄里放 `docId` 做校验，误用返回错误而不是崩）；
- 大文档：P0 整篇解析；P2 在 pdf/xlsx 上覆盖 `section()` 做页/表级懒加载，接口不变。

---

## 6. 落地口径：只保留新 API

| 旧接口 | 处理 |
|---|---|
| `JZDocument` 门面（`Format/formatOfFile/supportedFormats/open`） | **下线**，由 `jzdoc::Factory` 取代 |
| 旧结构体 `JZDocResult`（现 `JZDocSnapshot`）的 `text/markdown/toJson/fromJson` | 留在快照层（DTO），不再是读文档的入口；`jzpdf` 的 JSON schema **不变**（仍是 format/sections/blocks/images） |
| `jzReadDocx/jzReadXlsx/jzReadPdf/jzReadTextFile/jzReadMarkdown` | 变成内部后端函数，只被 `Factory` 调用 |
| `test/document/test_document.cpp` | 改为对新 API 断言（outline/section/search + 各格式）；DTO 断言保留一处做回归 |

`jzpdf` 进程契约不动：它输出 `JZDocSnapshot` 同构 JSON，父进程反序列化后包装成 `PdfDocument`。

---

## 7. 工具层映射（后续 `read_document`）

```
read_document(path, mode=outline|section|search|full, target, query, max_bytes, regex)
outline -> doc->outline()      渲染成缩进树（每项带 id/chars/level）
section -> doc->section(id)    渲染 + 截断提示（nextIds）
search  -> doc->search(query)  每行：id + 片段；命中后可再 section(id)
full    -> doc->fullText()
```
工具描述里必须写明：**先 outline 再 section**；大文件不要 full。

---

## 8. 分期与验收

| 阶段 | 内容 | 验收 |
|---|---|---|
| **P0** | `JZDocApi.h` + `SnapshotDocument`（docx/xlsx/txt/md）+ outline/section/search；删旧门面；测试迁移 | `test_document` 全绿；四种格式 outline 的 id 稳定；section 截断能续读；search 命中可喂回 section |
| **P1**（已接） | `read_document` 工具（薄壳 + LRU）+ html 支持 | 控制台里模型能"看目录 → 读第 2 章 → 搜关键词"（已用 3.2MB HTML 实测） |
| **P2** | pdf 页级 / xlsx sheet 级懒加载；pdf 书签大纲；pptx | 200 页 PDF 打开到大纲 < 1s，内存不随页数线性涨 |

---

## 9. 未决

1. pdf 无书签时，大纲用"每页首行"还是"每 5 页合并"？（前者稳、后者短；建议前者 + 上限 200 项）
2. `search` 是否需要返回上下文 2~3 行（现在只给一段片段）？
3. `JZDocSnapshot` 改名是否值得（会牵动 `jzpdf` 注释与测试；建议 P0 不动名字）。
4. md 的代码块/表格要不要参与 outline（默认不，只做 section 内内容）。
