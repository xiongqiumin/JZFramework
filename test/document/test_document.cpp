// JZDocument 测试: 用 JZZip 现造最小 docx / xlsx(都是 zip + OOXML), 再交给 JZDocument 提取。
// 这样测试不依赖外部二进制素材, 改 XML 就能覆盖新场景。
#include "JZTest.h"
#include "JZApplication.h"
#include "JZDebug.h"

#include "JZDocApi.h"
#include "JZCsv.h"
#include "JZCompress.h"
#include "JZDir.h"
#include "JZFile.h"
#include "JZFileInfo.h"
#include "JZHtmlText.h"

#include <stdlib.h>
#include <string.h>

#include <string>
#include <utility>
#include <vector>

static const std::string kDocxPath = "jzdoc_test.docx";
static const std::string kXlsxPath = "jzdoc_test.xlsx";

// 老的断言按"结构快照"写, 这里把新 API 打开的文档还原成快照(同时覆盖 Factory::open)
static JZResult<JZDocSnapshot> openDocSnapshot(const std::string &path)
{
    JZResult<std::shared_ptr<jzdoc::Document>> ret = jzdoc::Factory::open(path);
    if (ret.isError())
        return JZResult<JZDocSnapshot>::Error(ret.errorMessage());
    return JZResult<JZDocSnapshot>::Ok(ret.value()->snapshot());
}

// ---------------------------------------------------------------- 素材

static const char *kDocxDocument = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"
            xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"
            xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main">
  <w:body>
    <w:p><w:pPr><w:pStyle w:val="Heading1"/></w:pPr><w:r><w:t>测试标题</w:t></w:r></w:p>
    <w:p><w:r><w:t>第一段</w:t><w:tab/><w:t>制表符后</w:t><w:br/><w:t>换行后</w:t></w:r></w:p>
    <w:p><w:r><w:t>图片段落</w:t></w:r><w:r><w:drawing><a:blip r:embed="rId4"/></w:drawing></w:r></w:p>
    <w:p><w:r><w:t>同一张图再次引用</w:t></w:r><w:r><w:drawing><a:blip r:embed="rId4"/></w:drawing></w:r></w:p>
    <w:tbl>
      <w:tr>
        <w:tc><w:p><w:r><w:t>A1</w:t></w:r></w:p></w:tc>
        <w:tc><w:p><w:r><w:t>B1</w:t></w:r></w:p></w:tc>
      </w:tr>
      <w:tr>
        <w:tc><w:p><w:r><w:t>A2</w:t></w:r></w:p></w:tc>
        <w:tc><w:p><w:r><w:t>B2</w:t></w:r></w:p></w:tc>
      </w:tr>
    </w:tbl>
    <w:p><w:pPr><w:pStyle w:val="2"/></w:pPr><w:r><w:t>二级标题</w:t></w:r></w:p>
  </w:body>
</w:document>)";

static const char *kDocxStyles = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<w:styles xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">
  <w:style w:styleId="Heading1"><w:name w:val="heading 1"/><w:pPr><w:outlineLvl w:val="0"/></w:pPr></w:style>
  <w:style w:styleId="Heading2"><w:name w:val="heading 2"/><w:pPr><w:outlineLvl w:val="1"/></w:pPr></w:style>
  <w:style w:styleId="Normal"><w:name w:val="Normal"/></w:style>
  <!-- 中文 Word 常见写法: styleId 是数字, 只靠 outlineLvl 判层级 -->
  <w:style w:styleId="2"><w:name w:val="heading 2"/><w:pPr><w:outlineLvl w:val="1"/></w:pPr></w:style>
</w:styles>)";

static const char *kDocxRels = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
  <Relationship Id="rId4" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/image"
                Target="media/image1.png"/>
</Relationships>)";

static const char *kXlsxWorkbook = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"
          xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
  <sheets><sheet name="人员" sheetId="1" r:id="rId1"/></sheets>
</workbook>)";

static const char *kXlsxRels = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
  <Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
                Target="worksheets/sheet1.xml"/>
</Relationships>)";

static const char *kXlsxShared = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<sst xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main">
  <si><t>姓名</t></si>
  <si><r><t>张</t></r><r><t>三</t></r></si>
</sst>)";

static const char *kXlsxStyles = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<styleSheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main">
  <numFmts count="1"><numFmt numFmtId="164" formatCode="yyyy-mm-dd"/></numFmts>
  <cellXfs count="2"><xf numFmtId="0"/><xf numFmtId="164"/></cellXfs>
</styleSheet>)";

// 列: A=共享串, B=数字/布尔/错误, C=内联串/小数
static const char *kXlsxSheet = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main">
  <sheetData>
    <row r="1"><c r="A1" t="s"><v>0</v></c><c r="B1" t="s"><v>1</v></c><c r="C1" t="inlineStr"><is><t>年龄</t></is></c></row>
    <row r="2"><c r="A2" t="s"><v>1</v></c><c r="B2"><v>18</v></c><c r="C2"><v>3.5</v></c></row>
    <row r="3"><c r="A3" s="1"><v>45000</v></c><c r="B3" t="b"><v>1</v></c><c r="C3" t="e"><v>#DIV/0!</v></c></row>
    <row r="4"/>
  </sheetData>
</worksheet>)";

// ---- 带图片的 xlsx: 链路 sheet →(rels)→ drawing →(rels)→ media ----
// sheet 引用 drawing: <drawing r:id="rIdDr"/>
static const char *kXlsxSheetImg = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"
          xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
  <sheetData>
    <row r="1"><c r="A1" t="inlineStr"><is><t>趋势</t></is></c></row>
  </sheetData>
  <drawing r:id="rIdDr"/>
</worksheet>)";

static const char *kXlsxSheetRels = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
  <Relationship Id="rIdDr" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/drawing"
                Target="../drawings/drawing1.xml"/>
</Relationships>)";

// twoCellAnchor 的 from=(col 1, row 1) → B2; 同一张图(rIdP)被两个锚点引用 → images 只该有 1 项
static const char *kXlsxDrawing = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<xdr:wsDr xmlns:xdr="http://schemas.openxmlformats.org/drawingml/2006/spreadsheetDrawing"
         xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main"
         xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
  <xdr:twoCellAnchor>
    <xdr:from><xdr:col>1</xdr:col><xdr:colOff>0</xdr:colOff><xdr:row>1</xdr:row><xdr:rowOff>0</xdr:rowOff></xdr:from>
    <xdr:to><xdr:col>3</xdr:col><xdr:colOff>0</xdr:colOff><xdr:row>5</xdr:row><xdr:rowOff>0</xdr:rowOff></xdr:to>
    <xdr:pic><xdr:blipFill><a:blip r:embed="rIdP"/></xdr:blipFill></xdr:pic>
  </xdr:twoCellAnchor>
  <xdr:twoCellAnchor>
    <xdr:from><xdr:col>0</xdr:col><xdr:colOff>0</xdr:colOff><xdr:row>6</xdr:row><xdr:rowOff>0</xdr:rowOff></xdr:from>
    <xdr:pic><xdr:blipFill><a:blip r:embed="rIdP"/></xdr:blipFill></xdr:pic>
  </xdr:twoCellAnchor>
</xdr:wsDr>)";

static const char *kXlsxDrawingRels = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
  <Relationship Id="rIdP" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/image"
                Target="../media/image1.png"/>
</Relationships>)";

// ---------------------------------------------------------------- 工具

static bool writeZip(const std::string &path, const std::vector<std::pair<std::string, std::string>> &files)
{
    JZZip zip;
    for (size_t i = 0; i < files.size(); i++)
        zip.addFile(files[i].first, JZByteArray(files[i].second.c_str(), (int)files[i].second.size()));

    JZResult<void> ret = zip.zip(path, 0);
    if (ret.isError())
        jzInfo() << "zip failed:" << ret.errorMessage();
    return ret.isOk();
}

static bool makeDocx(const std::string &path)
{
    std::vector<std::pair<std::string, std::string>> files;
    files.push_back(std::make_pair(std::string("[Content_Types].xml"),
                                   std::string("<?xml version=\"1.0\"?><Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\"/>")));
    files.push_back(std::make_pair(std::string("word/document.xml"), std::string(kDocxDocument)));
    files.push_back(std::make_pair(std::string("word/styles.xml"), std::string(kDocxStyles)));
    files.push_back(std::make_pair(std::string("word/_rels/document.xml.rels"), std::string(kDocxRels)));
    files.push_back(std::make_pair(std::string("word/media/image1.png"), std::string("PNG-TEST-BYTES")));
    return writeZip(path, files);
}

static bool makeXlsx(const std::string &path)
{
    std::vector<std::pair<std::string, std::string>> files;
    files.push_back(std::make_pair(std::string("[Content_Types].xml"),
                                   std::string("<?xml version=\"1.0\"?><Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\"/>")));
    files.push_back(std::make_pair(std::string("xl/workbook.xml"), std::string(kXlsxWorkbook)));
    files.push_back(std::make_pair(std::string("xl/_rels/workbook.xml.rels"), std::string(kXlsxRels)));
    files.push_back(std::make_pair(std::string("xl/sharedStrings.xml"), std::string(kXlsxShared)));
    files.push_back(std::make_pair(std::string("xl/styles.xml"), std::string(kXlsxStyles)));
    files.push_back(std::make_pair(std::string("xl/worksheets/sheet1.xml"), std::string(kXlsxSheet)));
    return writeZip(path, files);
}

// 带图片的 xlsx: sheet 里的 <drawing> → drawing1.xml 的两个锚点 → 同一张 image1.png
static bool makeXlsxWithImage(const std::string &path)
{
    std::vector<std::pair<std::string, std::string>> files;
    files.push_back(std::make_pair(std::string("[Content_Types].xml"),
                                   std::string("<?xml version=\"1.0\"?><Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\"/>")));
    files.push_back(std::make_pair(std::string("xl/workbook.xml"), std::string(kXlsxWorkbook)));
    files.push_back(std::make_pair(std::string("xl/_rels/workbook.xml.rels"), std::string(kXlsxRels)));
    files.push_back(std::make_pair(std::string("xl/worksheets/sheet1.xml"), std::string(kXlsxSheetImg)));
    files.push_back(std::make_pair(std::string("xl/worksheets/_rels/sheet1.xml.rels"), std::string(kXlsxSheetRels)));
    files.push_back(std::make_pair(std::string("xl/drawings/drawing1.xml"), std::string(kXlsxDrawing)));
    files.push_back(std::make_pair(std::string("xl/drawings/_rels/drawing1.xml.rels"), std::string(kXlsxDrawingRels)));
    files.push_back(std::make_pair(std::string("xl/media/image1.png"), std::string("PNG-TEST-BYTES")));
    return writeZip(path, files);
}

// ---------------------------------------------------------------- 用例

// docx: 段落/标题层级/表格/内嵌图片(含 tab、br、同一图重复引用)
bool jzdoc_docx_extract()
{
    JZ_TEST_TRUE(makeDocx(kDocxPath));

    JZResult<JZDocSnapshot> ret = openDocSnapshot(kDocxPath);
    JZ_TEST_TRUE(ret.isOk());
    if (ret.isError())
        return false;
    JZDocSnapshot doc = ret.value();

    JZ_TEST_EQ(std::string("docx"), doc.format);
    JZ_TEST_EQ(std::string("测试标题"), doc.title);
    JZ_TEST_EQ(1, (int)doc.sections.size());

    const std::vector<JZDocBlock> &blocks = doc.sections[0].blocks;
    JZ_TEST_EQ(8, (int)blocks.size());   // 标题 + 正文 + (文字,图片)x2 + 表格 + 二级标题

    // 标题
    JZ_TEST_TRUE(blocks[0].type == JZDocBlockType::Text);
    JZ_TEST_EQ(1, blocks[0].level);
    JZ_TEST_EQ(std::string("Heading1"), blocks[0].style);
    JZ_TEST_EQ(std::string("测试标题"), blocks[0].text);

    // 正文: tab / br 要保留成 \t / \n
    JZ_TEST_TRUE(blocks[1].type == JZDocBlockType::Text);
    JZ_TEST_EQ(0, blocks[1].level);
    JZ_TEST_EQ(std::string("第一段\t制表符后\n换行后"), blocks[1].text);

    // 图片(后面那个段落重复引用同一张图, 应复用同一个 images 下标)
    JZ_TEST_EQ(std::string("图片段落"), blocks[2].text);
    JZ_TEST_TRUE(blocks[3].type == JZDocBlockType::Image);
    JZ_TEST_EQ(std::string("同一张图再次引用"), blocks[4].text);
    JZ_TEST_TRUE(blocks[5].type == JZDocBlockType::Image);
    JZ_TEST_EQ(0, blocks[3].image);
    JZ_TEST_EQ(0, blocks[5].image);
    JZ_TEST_EQ(1, (int)doc.images.size());
    JZ_TEST_EQ(std::string("word/media/image1.png"), doc.images[0].name);
    JZ_TEST_EQ(std::string("png"), doc.images[0].ext);
    JZ_TEST_EQ(std::string("PNG-TEST-BYTES"), std::string(doc.images[0].data.constData(), doc.images[0].data.size()));

    // 表格
    JZ_TEST_TRUE(blocks[6].type == JZDocBlockType::Table);
    JZ_TEST_EQ(2, (int)blocks[6].table.rows.size());
    JZ_TEST_EQ(std::string("A1"), blocks[6].table.rows[0][0]);
    JZ_TEST_EQ(std::string("B1"), blocks[6].table.rows[0][1]);
    JZ_TEST_EQ(std::string("A2"), blocks[6].table.rows[1][0]);
    JZ_TEST_EQ(std::string("B2"), blocks[6].table.rows[1][1]);

    // 中文 Word 的数字 styleId(只靠 outlineLvl 判层级)
    JZ_TEST_TRUE(blocks[7].type == JZDocBlockType::Text);
    JZ_TEST_EQ(2, blocks[7].level);
    JZ_TEST_EQ(std::string("二级标题"), blocks[7].text);

    JZFile::remove(kDocxPath);
    return true;
}

// docx: text()/markdown()/toJson() 三种输出
bool jzdoc_docx_output()
{
    JZ_TEST_TRUE(makeDocx(kDocxPath));
    JZResult<JZDocSnapshot> ret = openDocSnapshot(kDocxPath);
    JZ_TEST_TRUE(ret.isOk());
    JZDocSnapshot doc = ret.value();

    std::string text = doc.text();
    JZ_TEST_TRUE(text.find("# 测试标题") != std::string::npos);
    JZ_TEST_TRUE(text.find("第一段") != std::string::npos);
    // 这条走 openDocSnapshot → Factory::open, 图片已落盘 → 占位用**磁盘路径**
    JZ_TEST_TRUE(text.find("[图片: ") != std::string::npos);
    JZ_TEST_TRUE(text.find("image1.png]") != std::string::npos);
    JZ_TEST_TRUE(text.find("| A1 | B1 |") != std::string::npos);

    // markdown(): 图片链接指向落盘后的真实文件(不是包内路径的死链)
    std::string md = doc.markdown();
    JZ_TEST_TRUE(md.find("![") != std::string::npos);
    JZ_TEST_TRUE(md.find("image1.png)") != std::string::npos);

    Json::Value json = doc.toJson();
    JZ_TEST_EQ(std::string("docx"), json["format"].asString());
    JZ_TEST_EQ(8, (int)json["sections"][0]["blocks"].size());
    JZ_TEST_EQ(std::string("text"), json["sections"][0]["blocks"][0]["type"].asString());
    JZ_TEST_EQ(1, json["sections"][0]["blocks"][0]["level"].asInt());
    JZ_TEST_EQ(std::string("image"), json["sections"][0]["blocks"][3]["type"].asString());
    JZ_TEST_EQ(std::string("table"), json["sections"][0]["blocks"][6]["type"].asString());
    JZ_TEST_EQ(std::string("A1"), json["sections"][0]["blocks"][6]["rows"][0][0].asString());
    JZ_TEST_EQ(1, (int)json["images"].size());
    JZ_TEST_TRUE(json["images"][0]["data"].isNull());   // 默认不带 base64

    // "PNG-TEST-BYTES" 的 base64
    Json::Value jsonWithData = doc.toJson(true);
    JZ_TEST_EQ(std::string("UE5HLVRFU1QtQllURVM="), jsonWithData["images"][0]["data"].asString());

    JZFile::remove(kDocxPath);
    return true;
}

// xlsx: 共享串/内联串/数字/日期/布尔/错误值, 空行丢弃
bool jzdoc_xlsx_extract()
{
    JZ_TEST_TRUE(makeXlsx(kXlsxPath));

    JZResult<JZDocSnapshot> ret = openDocSnapshot(kXlsxPath);
    JZ_TEST_TRUE(ret.isOk());
    if (ret.isError())
        return false;
    JZDocSnapshot doc = ret.value();

    JZ_TEST_EQ(std::string("xlsx"), doc.format);
    JZ_TEST_EQ(1, (int)doc.sections.size());
    JZ_TEST_EQ(std::string("人员"), doc.sections[0].name);
    JZ_TEST_EQ(std::string("人员"), doc.title);

    const std::vector<JZDocBlock> &blocks = doc.sections[0].blocks;
    JZ_TEST_EQ(1, (int)blocks.size());                       // 一个 sheet → 一个 Table 块
    JZ_TEST_TRUE(blocks[0].type == JZDocBlockType::Table);

    const std::vector<std::vector<std::string>> &rows = blocks[0].table.rows;
    JZ_TEST_EQ(3, (int)rows.size());                         // 第 4 行是空行, 被丢掉

    JZ_TEST_EQ(3, (int)rows[0].size());
    JZ_TEST_EQ(std::string("姓名"), rows[0][0]);             // t="s" 共享串
    JZ_TEST_EQ(std::string("张三"), rows[0][1]);             // 富文本多 run 拼接
    JZ_TEST_EQ(std::string("年龄"), rows[0][2]);             // t="inlineStr"

    JZ_TEST_EQ(std::string("18"), rows[1][1]);               // 整数不带小数点
    JZ_TEST_EQ(std::string("3.5"), rows[1][2]);              // 小数

    JZ_TEST_EQ(std::string("2023-03-15"), rows[2][0]);       // s="1" → numFmt 164 → 日期
    JZ_TEST_EQ(std::string("TRUE"), rows[2][1]);             // t="b"
    JZ_TEST_EQ(std::string("#DIV/0!"), rows[2][2]);          // t="e"

    JZ_TEST_TRUE(blocks[0].text.find("| 姓名 | 张三 | 年龄 |") != std::string::npos);
    jzInfo() << "xlsx markdown:\n" << doc.markdown();

    JZFile::remove(kXlsxPath);
    return true;
}

// xlsx 图片: sheet → drawing → media 的链路, 锚点文案(单元格区域)与 rId 去重
bool jzdoc_xlsx_image()
{
    const std::string path = "jzdoc_test_img.xlsx";
    JZ_TEST_TRUE(makeXlsxWithImage(path));

    JZResult<JZDocSnapshot> ret = openDocSnapshot(path);
    JZ_TEST_TRUE(ret.isOk());
    if (ret.isError())
        return false;
    JZDocSnapshot doc = ret.value();

    JZ_TEST_EQ(1, (int)doc.sections.size());
    const std::vector<JZDocBlock> &blocks = doc.sections[0].blocks;
    // Table 块在前, Image 块在后(图是"贴在表上的")
    JZ_TEST_EQ(3, (int)blocks.size());
    JZ_TEST_TRUE(blocks[0].type == JZDocBlockType::Table);
    JZ_TEST_TRUE(blocks[1].type == JZDocBlockType::Image);
    JZ_TEST_TRUE(blocks[2].type == JZDocBlockType::Image);

    // 锚点进 style("image@B2:D6"), text 是包内路径(与 docx/pdf 同口径)
    JZ_TEST_EQ(std::string("image@B2:D6"), blocks[1].style);
    JZ_TEST_EQ(std::string("image@A7"), blocks[2].style);
    JZ_TEST_EQ(std::string("xl/media/image1.png"), blocks[1].text);

    // 两个锚点引用同一个 rId → images 里只有一项, 两个 block 指向同一个下标
    JZ_TEST_EQ(1, (int)doc.images.size());
    JZ_TEST_EQ(std::string("xl/media/image1.png"), doc.images[0].name);
    JZ_TEST_EQ(std::string("png"), doc.images[0].ext);
    JZ_TEST_EQ(std::string("PNG-TEST-BYTES"),
               std::string(doc.images[0].data.constData(), (size_t)doc.images[0].data.size()));
    JZ_TEST_EQ(blocks[1].image, blocks[2].image);
    JZ_TEST_EQ(0, blocks[1].image);

    // 输出形态: text() 的占位用落盘后的磁盘路径(与 docx 一致); 锚点在 style 里,
    // 工具层(JZDocumentTools)把它一起显示出来
    JZ_TEST_TRUE(doc.text().find("[图片: ") != std::string::npos);
    JZ_TEST_TRUE(doc.text().find("image1.png]") != std::string::npos);
    jzInfo() << "xlsx image markdown:\n" << doc.markdown();

    JZFile::remove(path);
    return true;
}

// 门面: 按后缀分派 + 错误路径
bool jzdoc_facade()
{
    std::vector<std::string> formats = jzdoc::Factory::supportedFormats();
    JZ_TEST_EQ(7, (int)formats.size());
    JZ_TEST_EQ(std::string("docx"), formats[0]);
    JZ_TEST_EQ(std::string("xlsx"), formats[1]);
    JZ_TEST_EQ(std::string("pdf"), formats[2]);
    JZ_TEST_EQ(std::string("txt"), formats[3]);
    JZ_TEST_EQ(std::string("md"), formats[4]);
    JZ_TEST_EQ(std::string("html"), formats[5]);
    JZ_TEST_EQ(std::string("csv"), formats[6]);

    // 文件不存在 / 扩展名不认识: 都必须是 error, 不能拿到空文档
    JZ_TEST_TRUE(jzdoc::Factory::open("no_such_file.docx").isError());
    JZ_TEST_TRUE(jzdoc::Factory::open("a.unknown").isError());

    // zip 里没有 word/document.xml → 明确报错, 而不是返回空结果
    JZ_TEST_TRUE(makeXlsx(kDocxPath));
    JZ_TEST_TRUE(jzdoc::Factory::open(kDocxPath).isError());
    JZFile::remove(kDocxPath);
    return true;
}

// 真实文件冒烟: 设环境变量 JZDOC_SMOKE_FILE 指向真实 docx/xlsx(默认不跑, 因为仓库里没有素材)。
// 只打印结构统计, 不打印正文 —— 既能验证「真 Office 文件能不能解析」, 又不泄露文档内容。
bool jzdoc_smoke_real_file()
{
    const char *path = getenv("JZDOC_SMOKE_FILE");
    if (!path || !*path)
    {
        jzInfo() << "skip: JZDOC_SMOKE_FILE not set";
        return true;
    }

    JZResult<JZDocSnapshot> ret = openDocSnapshot(path);
    if (ret.isError())
    {
        jzInfo() << "open failed:" << ret.errorMessage();
        return false;
    }
    JZ_TEST_TRUE(ret.isOk());

    const JZDocSnapshot &doc = ret.value();
    int textBlocks = 0, imageBlocks = 0, tableBlocks = 0, tableRows = 0;
    for (size_t s = 0; s < doc.sections.size(); s++)
    {
        for (size_t i = 0; i < doc.sections[s].blocks.size(); i++)
        {
            const JZDocBlock &block = doc.sections[s].blocks[i];
            if (block.type == JZDocBlockType::Text)
                textBlocks++;
            else if (block.type == JZDocBlockType::Image)
                imageBlocks++;
            else if (block.type == JZDocBlockType::Table)
            {
                tableBlocks++;
                tableRows += block.table.rowCount();
            }
        }
    }
    jzInfo() << "smoke" << path
             << "format:" << doc.format
             << "sections:" << (int)doc.sections.size()
             << "text:" << textBlocks
             << "image:" << imageBlocks
             << "table:" << tableBlocks
             << "rows:" << tableRows
             << "images:" << (int)doc.images.size()
             << "textLen:" << (int)doc.text().size();
    JZ_TEST_GT(textBlocks + imageBlocks + tableBlocks, 0);
    return true;
}

// PDF 后端(jzpdf/PDFium): 设 JZDOC_PDF_FILE 指向真实 pdf(默认跳过, 仓库里没有素材)。
// 只打印结构统计, 不打印正文。
bool jzdoc_pdf_extract()
{
    const char *path = getenv("JZDOC_PDF_FILE");
    if (!path || !*path)
    {
        jzInfo() << "skip: JZDOC_PDF_FILE not set";
        return true;
    }

    JZResult<JZDocSnapshot> ret = openDocSnapshot(path);
    if (ret.isError())
    {
        jzInfo() << "open failed:" << ret.errorMessage();
        return false;
    }
    JZ_TEST_TRUE(ret.isOk());

    const JZDocSnapshot &doc = ret.value();
    JZ_TEST_EQ(std::string("pdf"), doc.format);
    JZ_TEST_GT((int)doc.sections.size(), 0);

    int textBlocks = 0, imageBlocks = 0;
    int textLen = 0;
    bool hasCjk = false;
    for (size_t s = 0; s < doc.sections.size(); s++)
    {
        for (size_t i = 0; i < doc.sections[s].blocks.size(); i++)
        {
            const JZDocBlock &block = doc.sections[s].blocks[i];
            if (block.type == JZDocBlockType::Text)
            {
                textBlocks++;
                textLen += (int)block.text.size();
                // 文本块必须有 bbox(PDF 的核心价值就是带坐标)
                JZ_TEST_TRUE(block.bbox.w > 0 && block.bbox.h > 0);
                // 中文 PDF: 确认传到 C++ 侧的是真 UTF-8(没被 \uXXXX 转义后没解回来)
                for (size_t k = 0; k < block.text.size(); k++)
                {
                    if ((unsigned char)block.text[k] >= 0xE4)
                        hasCjk = true;
                }
            }
            else if (block.type == JZDocBlockType::Image)
            {
                imageBlocks++;
                JZ_TEST_TRUE(block.image >= 0 && block.image < (int)doc.images.size());
                JZ_TEST_TRUE(doc.images[block.image].data.size() > 0);
            }
        }
    }
    jzInfo() << "pdf" << path
             << "pages:" << (int)doc.sections.size()
             << "text:" << textBlocks
             << "image:" << imageBlocks
             << "images:" << (int)doc.images.size()
             << "textLen:" << textLen
             << "cjk:" << (int)(hasCjk ? 1 : 0);
    JZ_TEST_GT(textBlocks + imageBlocks, 0);
    JZ_TEST_GT(textLen, 0);
    JZ_TEST_TRUE(hasCjk);
    return true;
}

// txt / md: 与 docx 同一套 JZDocResult(空行分段 / 标题层级 / 代码块 / 表格)
bool jzdoc_text_markdown()
{
    const std::string mdPath = "jzdoc_test.md";
    const std::string txtPath = "jzdoc_test.txt";

    const char *mdText =
        "# 标题一\n"
        "\n"
        "第一段\n"
        "继续一行\n"
        "\n"
        "## 小节\n"
        "\n"
        "| A | B |\n"
        "| --- | --- |\n"
        "| 1 | 2 |\n"
        "\n"
        "```cpp\n"
        "int a = 1;\n"
        "```\n";
    {
        FILE *f = fopen(mdPath.c_str(), "wb");
        JZ_TEST_TRUE(f != nullptr);
        if (!f)
            return false;
        fwrite(mdText, 1, strlen(mdText), f);
        fclose(f);
    }

    JZResult<JZDocSnapshot> mdRet = openDocSnapshot(mdPath);
    JZ_TEST_TRUE(mdRet.isOk());
    JZDocSnapshot md = mdRet.value();
    JZ_TEST_EQ(std::string("md"), md.format);
    JZ_TEST_EQ(std::string("标题一"), md.title);
    JZ_TEST_EQ(1, (int)md.sections.size());
    const std::vector<JZDocBlock> &blocks = md.sections[0].blocks;
    JZ_TEST_EQ(5, (int)blocks.size());
    JZ_TEST_EQ(1, blocks[0].level);
    JZ_TEST_EQ(std::string("标题一"), blocks[0].text);
    JZ_TEST_EQ(std::string("第一段\n继续一行"), blocks[1].text);
    JZ_TEST_EQ(2, blocks[2].level);
    JZ_TEST_TRUE(blocks[3].type == JZDocBlockType::Table);
    JZ_TEST_EQ(2, (int)blocks[3].table.rows.size());
    JZ_TEST_EQ(std::string("A"), blocks[3].table.rows[0][0]);
    JZ_TEST_EQ(std::string("2"), blocks[3].table.rows[1][1]);
    JZ_TEST_EQ(std::string("code:cpp"), blocks[4].style);
    JZ_TEST_EQ(std::string("int a = 1;"), blocks[4].text);
    JZ_TEST_TRUE(md.text().find("# 标题一") != std::string::npos);

    const char *txtText =
        "第一段第一行\n"
        "第一段第二行\n"
        "\n"
        "第二段\n";
    {
        FILE *f = fopen(txtPath.c_str(), "wb");
        JZ_TEST_TRUE(f != nullptr);
        if (!f)
            return false;
        fwrite(txtText, 1, strlen(txtText), f);
        fclose(f);
    }

    JZResult<JZDocSnapshot> txtRet = openDocSnapshot(txtPath);
    JZ_TEST_TRUE(txtRet.isOk());
    JZDocSnapshot txt = txtRet.value();
    JZ_TEST_EQ(std::string("txt"), txt.format);
    JZ_TEST_EQ(1, (int)txt.sections.size());
    JZ_TEST_EQ(2, (int)txt.sections[0].blocks.size());
    JZ_TEST_EQ(std::string("第一段第一行\n第一段第二行"), txt.sections[0].blocks[0].text);
    JZ_TEST_EQ(std::string("第二段"), txt.sections[0].blocks[1].text);

    remove(mdPath.c_str());
    remove(txtPath.c_str());
    return true;
}

// 新 API: outline / section / search(docx + md)
bool jzdoc_api_outline_search()
{
    JZ_TEST_TRUE(makeDocx(kDocxPath));

    JZResult<std::shared_ptr<jzdoc::Document>> ret = jzdoc::Factory::open(kDocxPath);
    JZ_TEST_TRUE(ret.isOk());
    std::shared_ptr<jzdoc::Document> doc = ret.value();
    JZ_TEST_EQ(std::string("docx"), doc->format());

    // outline: h1 + 嵌套 h2(1 / 1.1)
    JZResult<jzdoc::Outline> outRet = doc->outline(jzdoc::OutlineOptions());
    JZ_TEST_TRUE(outRet.isOk());
    jzdoc::Outline out = outRet.value();
    JZ_TEST_TRUE(!out.flat.empty());
    bool hasH1 = false, hasH2 = false;
    for (size_t i = 0; i < out.flat.size(); ++i)
    {
        if (out.flat[i].id == "1" && out.flat[i].title == "测试标题")
        {
            hasH1 = true;
            JZ_TEST_EQ(1, out.flat[i].level);
        }
        if (out.flat[i].id == "1.1" && out.flat[i].title == "二级标题")
        {
            hasH2 = true;
            JZ_TEST_EQ(2, out.flat[i].level);
        }
    }
    JZ_TEST_TRUE(hasH1);
    JZ_TEST_TRUE(hasH2);

    // section("1") 覆盖整章(含子标题与表格)
    JZResult<jzdoc::Section> sec = doc->section("1", jzdoc::SectionOptions());
    JZ_TEST_TRUE(sec.isOk());
    JZ_TEST_TRUE(sec.value().text.find("测试标题") != std::string::npos);
    JZ_TEST_TRUE(sec.value().text.find("第一段") != std::string::npos);
    JZ_TEST_TRUE(sec.value().text.find("二级标题") != std::string::npos);
    JZ_TEST_TRUE(!sec.value().truncated);

    // 预算截断 + nextIds(预算单位是字节)
    jzdoc::SectionOptions small;
    small.maxBytes = 16;
    JZResult<jzdoc::Section> cut = doc->section("1", small);
    JZ_TEST_TRUE(cut.isOk());
    JZ_TEST_TRUE(cut.value().truncated);
    JZ_TEST_TRUE(!cut.value().nextIds.empty());

    // search: 命中可直接喂回 section
    JZResult<std::vector<jzdoc::Hit>> hits = doc->search("二级标题", jzdoc::SearchOptions());
    JZ_TEST_TRUE(hits.isOk());
    JZ_TEST_EQ(1, (int)hits.value().size());
    JZ_TEST_EQ(std::string("1.1"), hits.value()[0].id);
    JZ_TEST_TRUE(doc->section(hits.value()[0].id).isOk());

    // 不存在 / 空查询
    JZ_TEST_TRUE(doc->section("9.9").isError());
    JZ_TEST_TRUE(doc->search("").isError());

    // DTO 出口仍在
    JZ_TEST_TRUE(!doc->snapshot().sections.empty());

    JZFile::remove(kDocxPath);

    // md: 标题层级 + 代码块 + 表格; search 命中代码
    const std::string mdPath = "jzdoc_api.md";
    const char *mdText =
        "# 标题一\n\n第一段\n\n## 小节\n\n| A | B |\n| --- | --- |\n| 1 | 2 |\n\n```cpp\nint a = 1;\n```\n";
    {
        FILE *f = fopen(mdPath.c_str(), "wb");
        JZ_TEST_TRUE(f != nullptr);
        if (!f)
            return false;
        fwrite(mdText, 1, strlen(mdText), f);
        fclose(f);
    }
    JZResult<std::shared_ptr<jzdoc::Document>> mret = jzdoc::Factory::open(mdPath);
    JZ_TEST_TRUE(mret.isOk());
    std::shared_ptr<jzdoc::Document> mdoc = mret.value();
    JZ_TEST_EQ(std::string("md"), mdoc->format());
    JZResult<jzdoc::Outline> mo = mdoc->outline(jzdoc::OutlineOptions());
    JZ_TEST_TRUE(mo.isOk());
    JZ_TEST_TRUE(mo.value().flat.size() >= 2);
    bool mdH2 = false;
    for (size_t i = 0; i < mo.value().flat.size(); ++i)
        if (mo.value().flat[i].id == "1.1" && mo.value().flat[i].title == "小节")
            mdH2 = true;
    JZ_TEST_TRUE(mdH2);
    JZResult<std::vector<jzdoc::Hit>> mh = mdoc->search("int a = 1", jzdoc::SearchOptions());
    JZ_TEST_TRUE(mh.isOk());
    JZ_TEST_EQ(1, (int)mh.value().size());
    JZ_TEST_EQ(std::string("code1"), mh.value()[0].id);
    JZFile::remove(mdPath);
    return true;
}

// 图片落盘: open 后 images[].path 指向磁盘, read_image 才打得开
bool jzdoc_image_materialize()
{
    const std::string dir = "jzdoc_img_out";
    JZDir().removeRecursively();

    JZ_TEST_TRUE(makeDocx(kDocxPath));
    JZ_TEST_TRUE(makeXlsxWithImage(kXlsxPath));

    // ---- docx: 图片字节 → 磁盘 ----
    {
        jzdoc::OpenOptions opt;
        opt.imageDir = dir + "/docx";
        JZResult<std::shared_ptr<jzdoc::Document>> ret = jzdoc::Factory::open(kDocxPath, opt);
        JZ_TEST_TRUE(ret.isOk());
        if (ret.isError())
            return false;

        const JZDocSnapshot &snap = ret.value()->snapshot();
        JZ_TEST_EQ(1, (int)snap.images.size());
        JZ_TEST_TRUE(!snap.images[0].path.empty());
        JZ_TEST_TRUE(JZFileInfo(snap.images[0].path).exists());
        // 落盘的就是原始字节
        JZFile f;
        JZ_TEST_TRUE(f.open(snap.images[0].path, "rb"));
        const JZByteArray bytes = f.readAll();
        f.close();
        JZ_TEST_EQ((int64_t)14, bytes.size());   // "PNG-TEST-BYTES"
        // text() 用磁盘路径(不是包内路径) —— 模型拿它去 read_image
        JZ_TEST_TRUE(ret.value()->snapshot().text().find(snap.images[0].path) != std::string::npos);
    }

    // ---- xlsx: 同上, 且锚点仍在 style 里 ----
    {
        jzdoc::OpenOptions opt;
        opt.imageDir = dir + "/xlsx";
        JZResult<std::shared_ptr<jzdoc::Document>> ret = jzdoc::Factory::open(kXlsxPath, opt);
        JZ_TEST_TRUE(ret.isOk());
        const JZDocSnapshot &snap = ret.value()->snapshot();
        JZ_TEST_EQ(1, (int)snap.images.size());
        JZ_TEST_TRUE(!snap.images[0].path.empty());
        JZ_TEST_TRUE(JZFileInfo(snap.images[0].path).exists());
        JZ_TEST_EQ(std::string("image@B2:D6"), snap.sections[0].blocks[1].style);
    }

    // ---- 默认目录(不给 imageDir): 落在 <cwd>/jzdoc_images/<文档名>/ ----
    {
        JZFile::remove(kDocxPath);
        JZ_TEST_TRUE(makeDocx(kDocxPath));
        JZResult<std::shared_ptr<jzdoc::Document>> ret = jzdoc::Factory::open(kDocxPath);
        JZ_TEST_TRUE(ret.isOk());
        const JZDocSnapshot &snap = ret.value()->snapshot();
        JZ_TEST_TRUE(!snap.images[0].path.empty());
        JZ_TEST_TRUE(snap.images[0].path.find("/jzdoc_images/") != std::string::npos);
        JZ_TEST_TRUE(JZFileInfo(snap.images[0].path).exists());
    }

    JZFile::remove(kDocxPath);
    JZFile::remove(kXlsxPath);
    JZDir(dir).removeRecursively();
    return true;
}

// CSV: Factory::open 把 .csv 变成"一张表"的文档(首行当表头)
bool jzdoc_csv_document()
{
    const std::string path = "jzdoc_csv.csv";
    FILE *f = fopen(path.c_str(), "wb");
    JZ_TEST_TRUE(f != nullptr);
    if (!f)
        return false;
    const char *text = "id,name\r\n1,\"hello, world\"\r\n";
    fwrite(text, 1, strlen(text), f);
    fclose(f);

    JZResult<std::shared_ptr<jzdoc::Document>> ret = jzdoc::Factory::open(path);
    JZ_TEST_TRUE(ret.isOk());
    if (ret.isError())
        return false;

    std::shared_ptr<jzdoc::Document> doc = ret.value();
    JZ_TEST_EQ(std::string("csv"), doc->format());
    JZ_TEST_EQ(std::string("jzdoc_csv"), doc->title());

    // 整份 CSV = 一个 Table 块, outline 里能看到
    JZResult<jzdoc::Outline> out = doc->outline(jzdoc::OutlineOptions());
    JZ_TEST_TRUE(out.isOk());
    bool hasTable = false;
    for (size_t i = 0; i < out.value().flat.size(); ++i)
        if (out.value().flat[i].kind == jzdoc::Kind::Table)
            hasTable = true;
    JZ_TEST_TRUE(hasTable);

    // section 读出来是 markdown 表格
    JZResult<jzdoc::Section> sec = doc->section("t1", jzdoc::SectionOptions());
    JZ_TEST_TRUE(sec.isOk());
    JZ_TEST_TRUE(sec.value().text.find("| id | name |") != std::string::npos);
    JZ_TEST_TRUE(sec.value().text.find("hello, world") != std::string::npos);

    JZFile::remove(path);

    // 列数不一致(RFC 4180 §2.4)必须报错, 不能悄悄给个残缺文档
    f = fopen(path.c_str(), "wb");
    JZ_TEST_TRUE(f != nullptr);
    if (!f)
        return false;
    const char *bad = "a,b\r\n1\r\n";
    fwrite(bad, 1, strlen(bad), f);
    fclose(f);
    JZ_TEST_TRUE(jzdoc::Factory::open(path).isError());

    JZFile::remove(path);
    return true;
}

// 预算按**字节**算(SectionOptions::maxBytes), 但截断落点必须在码点边界上;
// 展示规模(charCount)仍按**码点**算 —— 两者别混
bool jzdoc_char_budget()
{
    const std::string path = "jzdoc_budget.md";
    // 6 个汉字 + 换行 = 19 字节; 预算 9 字节 → 只给前 3 个汉字(各 3 字节), 不留半个字
    const char *text = "一二三四五六\n";
    FILE *f = fopen(path.c_str(), "wb");
    JZ_TEST_TRUE(f != nullptr);
    if (!f)
        return false;
    fwrite(text, 1, strlen(text), f);
    fclose(f);

    JZResult<std::shared_ptr<jzdoc::Document>> ret = jzdoc::Factory::open(path);
    JZ_TEST_TRUE(ret.isOk());
    std::shared_ptr<jzdoc::Document> doc = ret.value();

    // 展示规模 charCount 是码点数(6), 不是字节数(18)
    JZ_TEST_EQ(6, doc->charCount());
    JZResult<jzdoc::Outline> out = doc->outline(jzdoc::OutlineOptions());
    JZ_TEST_TRUE(out.isOk());
    JZ_TEST_EQ(6, out.value().charCount);

    // 预算 9 字节: 截断后 text 里恰好 3 个汉字(9 字节), 末字完整
    jzdoc::SectionOptions small;
    small.maxBytes = 9;
    JZResult<jzdoc::Section> sec = doc->section("p1", small);
    JZ_TEST_TRUE(sec.isOk());
    const std::string body = sec.value().text.substr(0, sec.value().text.find('\n'));
    JZ_TEST_EQ(std::string("一二三"), body);

    // 预算不是 3 的倍数(10 字节)也不能切出半个汉字: 退回到 3 个字(9 字节)
    jzdoc::SectionOptions odd;
    odd.maxBytes = 10;
    JZResult<jzdoc::Section> sec2 = doc->section("p1", odd);
    JZ_TEST_TRUE(sec2.isOk());
    const std::string body2 = sec2.value().text.substr(0, sec2.value().text.find('\n'));
    JZ_TEST_EQ(std::string("一二三"), body2);

    JZFile::remove(path);
    return true;
}

// HTML 正文清洗: 链接密集的整页容器不能连正文一起杀(web_fetch 报"未解析出可读文本"的根因)
bool jzhtml_link_dense_wrapper()
{
    // 门户型结构: 整页 div 里既有导航链接, 也有正文文字
    // 整页链接占比 > 50%(实测 www.gov.cn 0.74 / csdn 0.62 / qq 0.75 / 企微帮助页 0.82),
    // 旧实现按"链接密度"整块 continue ⇒ 正文全丢; 现在要求"非链接文本 < 40 字"才算样板块
    std::string html = "<html><body><div id=\"app\">";
    for (int i = 0; i < 40; i++)
        html += "<a href=\"/nav" + std::to_string(i) + "\">导航条目名称" + std::to_string(i) + "</a>";
    html += "<div class=\"content\"><p>正文第一段，说明长连接是开发者服务器主动发起的持久化通道。</p>"
            "<p>正文第二段，凭证订阅需要携带 BotID 与 Secret 完成身份校验。</p></div>";
    html += "</div></body></html>";

    const std::string text = JZHtmlText::toText(html);
    JZ_TEST_TRUE(text.find("长连接是开发者服务器主动发起") != std::string::npos);
    JZ_TEST_TRUE(text.find("凭证订阅需要携带") != std::string::npos);
    return true;
}

// 噪声词表(class/id/role)仍然要生效 —— 宽松重跑只关掉链接密度那一条规则
bool jzhtml_noise_still_filtered()
{
    std::string html = "<html><body><div id=\"app\">"
                       "<div class=\"ad-banner\">AD </div>"
                       "<div class=\"sidebar\">侧栏推广位文字</div>"
                       "<div class=\"content\"><p>正文段落，用来说明侧栏和广告位必须继续被丢掉。</p></div>"
                       "</div></body></html>";
    const std::string text = JZHtmlText::toText(html);
    JZ_TEST_TRUE(text.find("正文段落") != std::string::npos);
    JZ_TEST_TRUE(text.find("AD") == std::string::npos);
    JZ_TEST_TRUE(text.find("侧栏推广位文字") == std::string::npos);
    return true;
}

// 正常文章页(链接不密集)行为不变: 严格路径直接返回, 不走宽松重跑
bool jzhtml_article_unchanged()
{
    std::string html = "<html><body><article><h1>标题</h1>"
                       "<p>第一段是一个很长的正文段落，里面没有链接，应当原样保留下来给模型阅读。</p>"
                       "<p>第二段也是一个很长的正文段落，内容足够长，让严格路径的结果超过宽松重跑阈值。</p>"
                       "<p>第三段同样是正文，重复若干文字以凑够字数，确保这里走的是严格路径而不是宽松重跑。</p>"
                       "<p>第四段继续补充正文内容，说明结构化的文章页面提取行为没有发生变化。</p>"
                       "</article><nav><a href=\"/x\">导航</a></nav></body></html>";
    const std::string text = JZHtmlText::toText(html);
    JZ_TEST_TRUE(text.find("第一段是一个很长的正文段落") != std::string::npos);
    JZ_TEST_TRUE(text.find("标题") != std::string::npos);
    // 跳出率高的样板块照旧被丢(链接密度与 prose 都不足)
    JZ_TEST_TRUE(text.find("导航") == std::string::npos);

    // 结构化接口同样不能因为整页容器被杀空
    const std::vector<JZHtmlText::Block> blocks = JZHtmlText::toBlocks(html);
    JZ_TEST_TRUE(!blocks.empty());
    return true;
}

// CSV: 严格 RFC 4180(跨行字段 / 引号规则 / 列数一致 / 报错而非猜测)
bool jzcsv_rfc4180()
{
    typedef std::vector<std::vector<std::string>> Table;

    // 1) 基本: CRLF + 最后一条记录无结尾换行
    {
        JZResult<Table> r = jzParseCsv("a,b,c\r\n1,2,3\r\n");
        JZ_TEST_TRUE(r.isOk());
        JZ_TEST_EQ(2, (int)r.value().size());
        JZ_TEST_EQ(3, (int)r.value()[0].size());
        JZ_TEST_EQ(std::string("b"), r.value()[0][1]);
        JZ_TEST_EQ(std::string("3"), r.value()[1][2]);

        JZResult<Table> noEol = jzParseCsv("a,b\r\n1,2");
        JZ_TEST_TRUE(noEol.isOk());
        JZ_TEST_EQ(2, (int)noEol.value().size());
        JZ_TEST_EQ(std::string("2"), noEol.value()[1][1]);
    }

    // 2) 引号字段: 内含逗号 / 内含 "" / 两端空白原样保留
    {
        JZResult<Table> r = jzParseCsv("a,\"b,c\",d\r\nx,\"he said \"\"hi\"\"\",y\r\np,\"  x  \",q\r\n");
        JZ_TEST_TRUE(r.isOk());
        JZ_TEST_EQ(std::string("b,c"), r.value()[0][1]);
        JZ_TEST_EQ(std::string("he said \"hi\""), r.value()[1][1]);
        JZ_TEST_EQ(std::string("  x  "), r.value()[2][1]);   // 无 trim
    }

    // 3) 跨行字段(RFC 4180 §2.6): 引号内 CRLF 原样留在字段里, 不影响列数
    {
        JZResult<Table> r = jzParseCsv("a,\"x\r\ny\",b\r\nc,d,e\r\n");
        JZ_TEST_TRUE(r.isOk());
        JZ_TEST_EQ(2, (int)r.value().size());
        JZ_TEST_EQ(std::string("x\r\ny"), r.value()[0][1]);
        JZ_TEST_EQ(std::string("b"), r.value()[0][2]);
        JZ_TEST_EQ(std::string("c"), r.value()[1][0]);
    }

    // 4) 空字段 / 全空记录 / 空文件
    {
        JZResult<Table> r = jzParseCsv("a,b,\r\n,,\r\n");
        JZ_TEST_TRUE(r.isOk());
        JZ_TEST_EQ(2, (int)r.value().size());
        JZ_TEST_EQ(std::string(""), r.value()[0][2]);

        JZResult<Table> empty = jzParseCsv("");
        JZ_TEST_TRUE(empty.isOk());
        JZ_TEST_EQ(0, (int)empty.value().size());
    }

    // 5) UTF-8 BOM 不粘在第一个字段上
    {
        JZResult<Table> r = jzParseCsv("\xEF\xBB\xBF" "id,name\r\n1,a\r\n");
        JZ_TEST_TRUE(r.isOk());
        JZ_TEST_EQ(std::string("id"), r.value()[0][0]);
    }

    // 6) 非法输入必须报错, 而不是静默纠正
    JZ_TEST_TRUE(jzParseCsv("a,\"unterminated").isError());          // 引号未闭合
    JZ_TEST_TRUE(jzParseCsv("a,\"x\"y,c").isError());                // 闭合引号后还有字符
    JZ_TEST_TRUE(jzParseCsv("a,b\"c,d").isError());                  // 未引号字段里出现引号
    JZ_TEST_TRUE(jzParseCsv("a,b\r\n1,2,3\r\n").isError());          // 列数不一致
    JZ_TEST_TRUE(jzParseCsv("a,b\r\n1\r\n").isError());              // 列数不一致

    // 错误信息带行列号
    {
        JZResult<Table> r = jzParseCsv("a,b\r\n1,2,3\r\n");
        JZ_TEST_TRUE(r.isError());
        JZ_TEST_TRUE(r.errorMessage().find("line 2") != std::string::npos);
    }

    // 7) '#' 不再当注释, 第一列以 # 开头照样是数据
    {
        JZResult<Table> r = jzParseCsv("#FF0000,1\r\n#00FF00,2\r\n");
        JZ_TEST_TRUE(r.isOk());
        JZ_TEST_EQ(2, (int)r.value().size());
        JZ_TEST_EQ(std::string("#FF0000"), r.value()[0][0]);
    }

    // 8) jzReadCsv: 读文件 + 读不到时报错
    {
        const std::string path = "jzcsv_test.csv";
        const char *csvText = "id,name\r\n1,\"hello, world\"\r\n";
        FILE *f = fopen(path.c_str(), "wb");
        JZ_TEST_TRUE(f != nullptr);
        if (!f)
            return false;
        fwrite(csvText, 1, strlen(csvText), f);
        fclose(f);

        JZResult<Table> r = jzReadCsv(path);
        JZ_TEST_TRUE(r.isOk());
        JZ_TEST_EQ(2, (int)r.value().size());
        JZ_TEST_EQ(std::string("hello, world"), r.value()[1][1]);

        remove(path.c_str());
        JZ_TEST_TRUE(jzReadCsv(path).isError());
    }

    return true;
}

int main(int argc, char *argv[])
{
    JZApplication app;

    JZTest test;
    auto suite = std::make_shared<JZTestSuite>("document");
    suite->addTestCase("docx_extract", jzdoc_docx_extract);
    suite->addTestCase("docx_output", jzdoc_docx_output);
    suite->addTestCase("xlsx_extract", jzdoc_xlsx_extract);
    suite->addTestCase("xlsx_image", jzdoc_xlsx_image);
    suite->addTestCase("facade", jzdoc_facade);
    suite->addTestCase("smoke_real_file", jzdoc_smoke_real_file);
    suite->addTestCase("pdf_extract", jzdoc_pdf_extract);
    suite->addTestCase("text_markdown", jzdoc_text_markdown);
    suite->addTestCase("api_outline_search", jzdoc_api_outline_search);
    suite->addTestCase("image_materialize", jzdoc_image_materialize);
    suite->addTestCase("csv_document", jzdoc_csv_document);
    suite->addTestCase("char_budget", jzdoc_char_budget);
    suite->addTestCase("csv_rfc4180", jzcsv_rfc4180);
    suite->addTestCase("html_link_dense_wrapper", jzhtml_link_dense_wrapper);
    suite->addTestCase("html_noise_still_filtered", jzhtml_noise_still_filtered);
    suite->addTestCase("html_article_unchanged", jzhtml_article_unchanged);
    test.addSuite(suite);

    return test.run(argc, argv);
}
