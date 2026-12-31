#include "JZDocSnapshot.h"
#include "JZDocumentInternal.h"

#include "JZCore/JZStd.h"

#include <algorithm>   // std::max

// ============================================================================
// xlsx 提取
//
// xlsx = zip + OOXML(SpreadsheetML)。关注:
//   xl/workbook.xml                 sheet 列表(name + r:id)
//   xl/_rels/workbook.xml.rels      r:id → worksheet 路径
//   xl/worksheets/sheetN.xml        <sheetData> → <row> → <c>
//                                 + <drawing r:id>(该 sheet 的 drawing)
//   xl/worksheets/_rels/sheetN.xml.rels   rId → ../media/image1.png
//   xl/drawings/drawingN.xml        <xdr:twoCellAnchor>/<oneCellAnchor> → <a:blip r:embed>
//   xl/sharedStrings.xml            共享字符串(<si>), 单元格 t="s" 时按 <v> 索引
//   xl/styles.xml                   cellXfs/numFmts —— 判断「这个数字其实是日期」
//   xl/media/*                      图片原始字节
//
// 单元格类型 t: s=共享字符串, inlineStr=内联, str=公式字符串结果, b=布尔, e=错误,
//               d=ISO 日期, n/缺省=数字。数字按 numFmt 判定是否转成日期字符串。
//
// 每个 sheet 输出一个 Section:
//   · 表格 → Table 块(text 是 markdown 表格, 首行当表头, table.rows 是结构化单元格)。
//   · 图片 → Image 块(锚点进 style="image@B2:D6", text 是包内路径), 一律排在 Table 之后
//     —— 图是"贴在表上的", 先给完整表格再给图, 读起来更顺。
// 空行(整行都没有值)默认丢掉, 免得几万空行灌给 LLM。
// ============================================================================

namespace
{
struct SheetInfo
{
    std::string name;
    std::string target;   // zip 内路径
};

// custom numFmt: id → formatCode
void parseNumFmts(JZUnZip &zip, std::map<int, std::string> &numFmts)
{
    JZDomDocument doc;
    std::string err;
    if (!JZDocInternal::readXml(zip, "xl/styles.xml", doc, err))
        return;

    std::vector<JZDomElement> list = JZDocInternal::childElements(doc.documentElement(), "numFmts");
    for (size_t i = 0; i < list.size(); i++)
    {
        std::vector<JZDomElement> fmts = JZDocInternal::childElements(list[i], "numFmt");
        for (size_t k = 0; k < fmts.size(); k++)
        {
            bool ok = false;
            int id = str_toInt(JZDocInternal::attrValue(fmts[k], "numFmtId"), &ok);
            if (ok)
                numFmts[id] = JZDocInternal::attrValue(fmts[k], "formatCode");
        }
    }
}

// cellXfs: 第 i 个 <xf> 的 numFmtId(单元格 s="i" 指向它)
void parseCellXfs(JZUnZip &zip, std::vector<int> &cellXfs)
{
    JZDomDocument doc;
    std::string err;
    if (!JZDocInternal::readXml(zip, "xl/styles.xml", doc, err))
        return;

    JZDomElement xfs = JZDocInternal::childElement(doc.documentElement(), "cellXfs");
    std::vector<JZDomElement> list = JZDocInternal::childElements(xfs, "xf");
    for (size_t i = 0; i < list.size(); i++)
    {
        bool ok = false;
        int id = str_toInt(JZDocInternal::attrValue(list[i], "numFmtId"), &ok);
        cellXfs.push_back(ok ? id : 0);
    }
}

void parseSharedStrings(JZUnZip &zip, std::vector<std::string> &sharedStrings)
{
    JZDomDocument doc;
    std::string err;
    if (!JZDocInternal::readXml(zip, "xl/sharedStrings.xml", doc, err))
        return;   // 没有共享字符串表: 全是数字/内联串, 合法

    std::vector<JZDomElement> list = JZDocInternal::childElements(doc.documentElement(), "si");
    for (size_t i = 0; i < list.size(); i++)
    {
        std::string text;
        JZDocInternal::collectTextNodes(list[i], text);
        sharedStrings.push_back(text);
    }
}

std::string cellValue(const JZDomElement &c, const std::vector<std::string> &sharedStrings,
                      const std::vector<int> &cellXfs, const std::map<int, std::string> &numFmts)
{
    std::string type = JZDocInternal::attrValue(c, "t");
    JZDomElement v = JZDocInternal::childElement(c, "v");
    std::string raw = v.isNull() ? std::string() : v.text();

    if (type == "inlineStr")
    {
        std::string text;
        JZDomElement is = JZDocInternal::childElement(c, "is");
        JZDocInternal::collectTextNodes(is.isNull() ? c : is, text);
        return text;
    }
    if (type == "s")
    {
        bool ok = false;
        int index = str_toInt(raw, &ok);
        if (!ok || index < 0 || index >= (int)sharedStrings.size())
            return std::string();
        return sharedStrings[index];
    }
    if (type == "str" || type == "e" || type == "d")
        return raw;                      // 公式字符串结果 / 错误值 / ISO 日期
    if (type == "b")
        return (raw == "1" || raw == "true" || raw == "TRUE") ? "TRUE" : "FALSE";

    // 数字(含 t 缺省 / t="n")
    bool ok = false;
    double number = str_toDouble(raw, &ok);
    if (!ok)
        return raw;

    bool styleOk = false;
    int styleIndex = str_toInt(JZDocInternal::attrValue(c, "s"), &styleOk);
    if (styleOk && styleIndex >= 0 && styleIndex < (int)cellXfs.size())
    {
        int numFmtId = cellXfs[styleIndex];
        std::map<int, std::string>::const_iterator it = numFmts.find(numFmtId);
        std::string code = (it != numFmts.end()) ? it->second : std::string();
        if (JZDocInternal::isDateNumFmt(numFmtId, code))
        {
            std::string date = JZDocInternal::serialToDate(number);
            if (!date.empty())
                return date;
        }
    }
    return JZDocInternal::formatNumber(number);
}

bool rowIsEmpty(const std::vector<std::string> &cells)
{
    for (size_t i = 0; i < cells.size(); i++)
    {
        if (!JZDocInternal::trimmed(cells[i]).empty())
            return false;
    }
    return true;
}

// 列号 → A / B / ... / Z / AA / AB(锚点文案用; 再宽就退回 "col<数字>")
std::string columnName(int col)
{
    if (col < 0)
        return std::string();
    if (col < 26)
        return std::string(1, (char)('A' + col));
    if (col < 702)
        return str_asprintf("%c%c", (char)('A' + col / 26 - 1), (char)('A' + col % 26));
    return str_asprintf("col%d", col + 1);
}

// 单元格引用("B7" 这种写法; 0 基的 col/row → 1 起的行号)
std::string cellRef(int col, int row)
{
    return columnName(col) + str_asprintf("%d", row + 1);
}

// ---------------------------------------------------------------------------
// 图片: 单元格锚点
//
// 链路: sheet 的 <drawing r:embed="rId1"> → xl/worksheets/_rels/sheetN.xml.rels
//       → xl/drawings/drawing1.xml → <xdr:twoCellAnchor><xdr:from><xdr:col>/<xdr:row>
//       + <a:blip r:embed="rId2"> → xl/drawings/_rels/drawing1.xml.rels → xl/media/image1.png
// 锚点只给"这张图贴在哪个单元格区域"(模型据此知道图讲的是哪块内容), 不给像素坐标。
// ---------------------------------------------------------------------------

struct AnchoredImage
{
    std::string rid;        // <a:blip r:embed> 的值(相对 drawing 的 rels)
    int fromCol = 0;        // 锚点起始列(0 基)
    int fromRow = 0;        // 锚点起始行(0 基)
    int toCol = -1;         // twoCellAnchor 的结束列(-1 = oneCellAnchor / 无)
    int toRow = -1;
};

// 锚点文案, 如 "B7" 或 "B7:D12"; from==to 时只给单格
std::string anchorText(const AnchoredImage &img)
{
    const std::string from = cellRef(img.fromCol, img.fromRow);
    if (img.toCol <= img.fromCol && img.toRow <= img.fromRow)
        return from;
    return from + ":" + cellRef(std::max(img.toCol, 0), std::max(img.toRow, 0));
}

// 锚点文案 → Image 块的 style("image@B2:D6")。
// 为什么锚点不进 text: text 要与 docx / pdf 的 Image 块同口径(= 包内路径)。
// 锚点是 xlsx 独有的信息(图贴在哪个单元格区域), 塞进 style 让上层要用时再取 ——
// 工具层会把它拼成 "[图片: <磁盘路径> @ B2:D6]"。
std::string imageStyle(const AnchoredImage &img)
{
    return "image@" + anchorText(img);
}

// <xdr:from> / <xdr:to> 里的 <xdr:col>/<xdr:row>(0 基)
bool anchorPoint(const JZDomElement &anchor, int &col, int &row)
{
    if (anchor.isNull())
        return false;
    JZDomElement colEl = JZDocInternal::childElement(anchor, "col");
    JZDomElement rowEl = JZDocInternal::childElement(anchor, "row");
    if (colEl.isNull() || rowEl.isNull())
        return false;
    bool ok = false;
    col = str_toInt(colEl.text(), &ok);
    if (!ok)
        return false;
    row = str_toInt(rowEl.text(), &ok);
    return ok;
}

// drawingN.xml → 按文档顺序的图片锚点
std::vector<AnchoredImage> parseDrawing(JZUnZip &zip, const std::string &drawingEntry)
{
    std::vector<AnchoredImage> out;

    JZDomDocument doc;
    std::string err;
    if (!JZDocInternal::readXml(zip, drawingEntry, doc, err))
        return out;

    // 一次遍历, 按文档顺序取锚点(分 tag 收两趟会打乱图的顺序)
    std::vector<JZDomElement> anchors = JZDocInternal::childElements(doc.documentElement(), "");
    for (size_t i = 0; i < anchors.size(); i++)
    {
        const std::string tag = JZDocInternal::localName(anchors[i].tagName());
        if (tag != "twoCellAnchor" && tag != "oneCellAnchor")
            continue;

        JZDomElement blip = JZDocInternal::findElement(anchors[i], "a:blip");
        if (blip.isNull())
            continue;
        std::string rid = JZDocInternal::attrValue(blip, "embed");
        if (rid.empty())
            rid = JZDocInternal::attrValue(blip, "link");
        if (rid.empty())
            continue;

        AnchoredImage img;
        img.rid = rid;
        anchorPoint(JZDocInternal::childElement(anchors[i], "from"), img.fromCol, img.fromRow);
        anchorPoint(JZDocInternal::childElement(anchors[i], "to"), img.toCol, img.toRow);
        out.push_back(img);
    }
    return out;
}

// sheet 的 <drawing r:embed> → zip 内 drawingN.xml
std::vector<std::string> sheetDrawingEntries(JZUnZip &zip, const std::string &sheetTarget,
                                             std::map<std::string, std::string> &rels)
{
    std::vector<std::string> out;

    JZDomDocument doc;
    std::string err;
    if (!JZDocInternal::readXml(zip, sheetTarget, doc, err))
        return out;

    JZDomElement drawing = JZDocInternal::findElement(doc.documentElement(), "drawing");
    if (drawing.isNull())
        return out;

    std::string rid = JZDocInternal::attrValue(drawing, "id");
    if (rid.empty())
        rid = JZDocInternal::attrValue(drawing, "embed");

    std::map<std::string, std::string>::const_iterator it = rels.find(rid);
    if (it == rels.end())
        return out;   // 关系缺失: 这张图不知道在哪, 跳过

    out.push_back(it->second);
    return out;
}

// 关系表: entry 同目录的 _rels/<文件名>.rels → rId 映射(Target 相对 baseDir)。
// workbook / sheet / drawing 的 rels 结构完全一样, 只是 baseDir 不同, 所以共用这一份。
void parseRelsOf(JZUnZip &zip, const std::string &entry, const std::string &baseDir,
                 std::map<std::string, std::string> &rels)
{
    const size_t slash = entry.find_last_of('/');
    const std::string dir = (slash == std::string::npos) ? std::string() : entry.substr(0, slash + 1);
    const std::string relsEntry =
        dir + "_rels/" + (slash == std::string::npos ? entry : entry.substr(slash + 1)) + ".rels";

    JZDomDocument doc;
    std::string err;
    if (!JZDocInternal::readXml(zip, relsEntry, doc, err))
        return;

    std::vector<JZDomElement> list = JZDocInternal::childElements(doc.documentElement(), "Relationship");
    for (size_t i = 0; i < list.size(); i++)
    {
        std::string id = JZDocInternal::attrValue(list[i], "Id");
        std::string target = JZDocInternal::attrValue(list[i], "Target");
        if (id.empty() || target.empty() || JZDocInternal::attrValue(list[i], "TargetMode") == "External")
            continue;
        rels[id] = JZDocInternal::resolveTarget(baseDir, target);
    }
}

void collectSheetImages(JZUnZip &zip, const std::string &sheetTarget,
                        JZDocSnapshot &result, std::vector<JZDocBlock> &outBlocks)
{
    // sheet 自己的 rels: xl/worksheets/sheet1.xml → xl/worksheets/_rels/sheet1.xml.rels
    std::map<std::string, std::string> sheetRels;
    parseRelsOf(zip, sheetTarget, "xl/worksheets/", sheetRels);
    if (sheetRels.empty())
        return;

    // 一张 sheet 的图片抽取。drawing 的 rels 里 rId → 包内路径;
    // 同一个 rId 被多处引用时复用同一个 images 下标(与 docx 同口径)。
    std::vector<std::string> drawings = sheetDrawingEntries(zip, sheetTarget, sheetRels);

    for (size_t d = 0; d < drawings.size(); d++)
    {
        std::vector<AnchoredImage> images = parseDrawing(zip, drawings[d]);
        if (images.empty())
            continue;

        // drawing 的 rels: xl/drawings/drawing1.xml → xl/drawings/_rels/drawing1.xml.rels
        const size_t slash = drawings[d].find_last_of('/');
        const std::string dir = (slash == std::string::npos) ? std::string() : drawings[d].substr(0, slash + 1);
        std::map<std::string, std::string> drawingRels;
        parseRelsOf(zip, drawings[d], dir, drawingRels);

        std::map<std::string, int> cache;   // rId → images 下标
        for (size_t i = 0; i < images.size(); i++)
        {
            std::map<std::string, int>::const_iterator cached = cache.find(images[i].rid);
            int index = -1;
            if (cached != cache.end())
            {
                index = cached->second;
            }
            else
            {
                std::map<std::string, std::string>::const_iterator target = drawingRels.find(images[i].rid);
                if (target == drawingRels.end())
                    continue;

                JZResult<JZByteArray> data = zip.extractToMemory(target->second);
                if (data.isError())
                    continue;

                JZDocImage image;
                image.name = target->second;
                image.ext = JZDocInternal::fileExt(image.name);
                image.data = std::move(data.value());
                index = (int)result.images.size();
                result.images.push_back(image);
                cache[images[i].rid] = index;
            }

            JZDocBlock block;
            block.type = JZDocBlockType::Image;
            block.image = index;
            block.style = imageStyle(images[i]);   // "image@B2:D6"(锚点在 '@' 之后)
            block.text = result.images[index].name;   // 包内路径; Factory::open 落盘后
                                                      // images[].path 会被填上磁盘路径
            outBlocks.push_back(block);
        }
    }
}

void parseSheet(JZUnZip &zip, const SheetInfo &sheet, const std::vector<std::string> &sharedStrings,
                const std::vector<int> &cellXfs, const std::map<int, std::string> &numFmts,
                JZDocSnapshot &result)
{
    JZDomDocument doc;
    std::string err;
    if (!JZDocInternal::readXml(zip, sheet.target, doc, err))
        return;   // 单个 sheet 读不出来, 跳过而不是整篇失败

    JZDomElement sheetData = JZDocInternal::childElement(doc.documentElement(), "sheetData");
    if (sheetData.isNull())
        return;

    JZDocSection section;
    section.name = sheet.name;

    JZDocTable table;
    std::vector<JZDomElement> rows = JZDocInternal::childElements(sheetData, "row");
    for (size_t r = 0; r < rows.size(); r++)
    {
        std::vector<std::string> cells;
        int col = 0;
        std::vector<JZDomElement> cs = JZDocInternal::childElements(rows[r], "c");
        for (size_t k = 0; k < cs.size(); k++)
        {
            int index = JZDocInternal::columnFromRef(JZDocInternal::attrValue(cs[k], "r"));
            if (index >= 0)
                col = index;
            if ((int)cells.size() < col)
                cells.resize(col, std::string());

            std::string value = cellValue(cs[k], sharedStrings, cellXfs, numFmts);
            if (col == (int)cells.size())
                cells.push_back(value);
            else
                cells[col] = value;
            col++;
        }

        // 去掉尾部空单元格(很多表右侧有一堆空列)
        while (!cells.empty() && cells.back().empty())
            cells.pop_back();
        if (cells.empty() || rowIsEmpty(cells))
            continue;

        table.rows.push_back(cells);
    }

    // 顺序: 先 Table 后 Image —— 图是"贴在表上的", 先把完整表格给出去, 再给图。
    std::vector<JZDocBlock> imageBlocks;
    collectSheetImages(zip, sheet.target, result, imageBlocks);

    if (!table.isEmpty())
    {
        JZDocBlock block;
        block.type = JZDocBlockType::Table;
        block.style = "sheet";
        block.table = table;
        block.text = table.toMarkdown();
        section.blocks.push_back(block);
    }
    for (size_t i = 0; i < imageBlocks.size(); i++)
        section.blocks.push_back(imageBlocks[i]);

    if (section.blocks.empty())
        return;   // 空 sheet 不产块

    result.sections.push_back(section);
}

}  // namespace

JZResult<JZDocSnapshot> jzReadXlsx(const std::string &path)
{
    JZUnZip zip;
    JZResult<void> opened = zip.open(path);
    if (opened.isError())
        return JZResult<JZDocSnapshot>::Error(opened.errorCode(), opened.errorMessage());

    JZDocSnapshot result;
    result.format = "xlsx";

    std::map<std::string, std::string> rels;
    // 关系表里 Target 相对 xl/ 目录
    parseRelsOf(zip, "xl/workbook.xml", "xl/", rels);

    JZDomDocument workbook;
    std::string err;
    if (!JZDocInternal::readXml(zip, "xl/workbook.xml", workbook, err))
        return JZResult<JZDocSnapshot>::Error("not a xlsx file: " + err);

    JZDomElement sheets = JZDocInternal::childElement(workbook.documentElement(), "sheets");
    std::vector<JZDomElement> sheetList = JZDocInternal::childElements(sheets, "sheet");
    if (sheetList.empty())
        return JZResult<JZDocSnapshot>::Error("not a xlsx file: xl/workbook.xml has no <sheet>");

    std::vector<SheetInfo> infos;
    for (size_t i = 0; i < sheetList.size(); i++)
    {
        SheetInfo info;
        info.name = JZDocInternal::attrValue(sheetList[i], "name");
        std::string rid = JZDocInternal::attrValue(sheetList[i], "r:id");
        std::map<std::string, std::string>::iterator it = rels.find(rid);
        if (it != rels.end())
            info.target = it->second;
        else
            info.target = str_asprintf("xl/worksheets/sheet%d.xml", (int)i + 1);   // 关系表缺失时的兜底
        infos.push_back(info);
    }

    std::vector<std::string> sharedStrings;
    parseSharedStrings(zip, sharedStrings);

    std::vector<int> cellXfs;
    parseCellXfs(zip, cellXfs);

    std::map<int, std::string> numFmts;
    parseNumFmts(zip, numFmts);

    for (size_t i = 0; i < infos.size(); i++)
        parseSheet(zip, infos[i], sharedStrings, cellXfs, numFmts, result);

    if (result.title.empty() && !result.sections.empty())
        result.title = result.sections[0].name;   // 工作簿名拿不到时, 用首个 sheet 名
    return JZResult<JZDocSnapshot>::Ok(result);
}