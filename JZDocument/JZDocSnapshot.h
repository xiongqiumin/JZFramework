#ifndef JZ_DOC_SNAPSHOT_H_
#define JZ_DOC_SNAPSHOT_H_

#include <string>
#include <vector>

#include "JZCore/JZByteArray.h"
#include "JZCore/JZResult.h"
#include "JZJson/JZJson.h"

// ============================================================================
// JZDocSnapshot —— 文档解析结果的结构快照(DTO)
//
// ⚠ 这一层**不是**对外 API:
//   · 后端(docx/xlsx/pdf/txt/md reader)把文件解析成它;
//   · jzpdf 的进程间 JSON 契约就是它的同构 JSON;
//   · 测试拿它做回归基线。
//   对外的读文档能力在 JZDocApi.h(jzdoc::Document: outline / section / search)。
//
// 结构:
//     format   —— "docx" / "xlsx" / "pdf" / "txt" / "md"
//     sections —— 逻辑分段: docx/md/txt=正文(单段), xlsx=每个 sheet 一段, pdf=每页一段
//     blocks   —— 段内的块, 有序: Text(段落/标题留 level) / Image(指向 images) / Table(rows+markdown)
//     images   —— 内嵌图片原始字节
//
// 依赖: JZXml(OOXML) + JZCompress(zip) + JZJson(DTO 出口)。
// ============================================================================

// 块类型
enum class JZFRAMEWORK_API JZDocBlockType
{
    Text,    // 文本 / 标题
    Image,   // 内嵌图片
    Table,   // 表格
};

// 页面 / 画布坐标(PDF 用; docx/xlsx 无布局信息, 恒为 0)
struct JZFRAMEWORK_API JZDocRect
{
    double x = 0;
    double y = 0;
    double w = 0;
    double h = 0;
};

// 提取出的内嵌图片(原始字节, 不解码)
struct JZFRAMEWORK_API JZDocImage
{
    std::string name;    // 包内路径, 如 "word/media/image1.png"
    std::string ext;     // 后缀(小写, 不含点): png / jpeg / emf ...
    JZByteArray data;    // 原始字节
    std::string path;    // 落盘后的磁盘路径(read_image 用); 空 = 没落盘, 只有内存字节
};

// 结构化表格
struct JZFRAMEWORK_API JZDocTable
{
    std::vector<std::vector<std::string>> rows;

    bool isEmpty() const;
    int rowCount() const;
    // 首行当表头, 生成 markdown 表格
    std::string toMarkdown() const;
};

// 一个内容块
struct JZFRAMEWORK_API JZDocBlock
{
    JZDocBlockType type = JZDocBlockType::Text;

    std::string text;    // Text: 文本; Table: markdown 表格(同 table.toMarkdown())
    std::string style;   // 样式名(docx 的 pStyle; xlsx 为 "sheet"; md 的 "h1"/"code"/"code:cpp"/"table")
    int level = 0;       // 标题级别 1..9; 0 = 正文
    JZDocRect bbox;      // PDF 页面坐标; docx/xlsx 恒 0

    int image = -1;      // type == Image 时, 指向所属 JZDocSnapshot::images 的下标
    JZDocTable table;    // type == Table 时的结构化单元格
};

// 一个逻辑分段(sheet / 页 / 正文)
struct JZFRAMEWORK_API JZDocSection
{
    std::string name;    // sheet 名 / "page 1" / "document"
    std::vector<JZDocBlock> blocks;
};

// 解析结果(结构快照)
struct JZFRAMEWORK_API JZDocSnapshot
{
    std::string format;                 // "docx" / "xlsx" / "pdf" / "txt" / "md"
    std::string title;                  // 标题: docx=首个标题, xlsx=首个 sheet 名, pdf=元数据 title, md=首个 H1
    std::vector<JZDocSection> sections;
    std::vector<JZDocImage> images;

    bool isEmpty() const;
    int blockCount() const;

    // 纯文本(标题带 # 层级, 图片占位, 表转 markdown)。
    std::string text() const;
    // markdown(图片用 ![]())
    std::string markdown() const;
    // 结构化 JSON。withImageData=true 时图片带 base64(体积会变大, 默认只给元信息)。
    Json::Value toJson(bool withImageData = false) const;

    // 反向: 从同构 JSON 还原(toJson 的逆, 也是外部 CLI 后端的接入点)。
    static JZResult<JZDocSnapshot> fromJson(const Json::Value &root);
};

// ============================================================================
// 后端读取函数(由 jzdoc::Factory 调用, 不对外承诺稳定)
// ============================================================================
JZFRAMEWORK_API JZResult<JZDocSnapshot> jzReadDocx(const std::string &path);
JZFRAMEWORK_API JZResult<JZDocSnapshot> jzReadXlsx(const std::string &path);
JZFRAMEWORK_API JZResult<JZDocSnapshot> jzReadPdf(const std::string &path);
JZFRAMEWORK_API JZResult<JZDocSnapshot> jzReadTextFile(const std::string &path);
JZFRAMEWORK_API JZResult<JZDocSnapshot> jzReadMarkdown(const std::string &path);
// HTML: 先经 JZHtmlText 洗正文, 再按空行分段(与 txt 同口径)
JZFRAMEWORK_API JZResult<JZDocSnapshot> jzReadHtmlFile(const std::string &path);
// CSV: 声明在 JZCsv.h(严格 RFC 4180), JZDocApi.cpp 直接 include 它用。

#endif // !JZ_DOC_SNAPSHOT_H_
