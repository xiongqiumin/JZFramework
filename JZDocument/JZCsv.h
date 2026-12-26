#ifndef JZ_CSV_H_
#define JZ_CSV_H_
#pragma once

#include "JZCore/JZResult.h"
#include "JZDocSnapshot.h"

#include <string>
#include <vector>

// ============================================================================
// JZCsv: CSV 解析 —— 严格按 RFC 4180 (Common Format and MIME Type for CSV Files)。
//
// 规则(全部来自 RFC 4180, 不含任何私有扩展):
//   · 每条记录占一行, 以 CRLF 分隔; 最后一条记录可以有也可能没有结尾换行;
//   · 字段以 ',' 分隔; 同一文件内每条记录的字段数必须一致;
//   · 字段可以加双引号包裹(引号必须紧贴字段首字符); 引号内 "" 表示一个 '"',
//     引号内允许出现 ',' 和换行 —— 即字段可以跨行;
//   · 未加引号的字段里不允许出现 '"'; 闭合引号之后只能是 ',' / 记录结尾 / 文本结束;
//   · 字段内容原样保留: 不做任何 trim, 空字段就是空串;
//   · 空文件 -> 0 条记录。
//
// 违反以上规则(引号未闭合 / 引号位置非法 / 列数不一致)一律返回 Error,
// 错误信息带 (line, column), 不做"尽量修好"的猜测。
//
// 相对 RFC 字面表述的三处宽松(都是业界通行做法, 且只放宽不影响语义):
//   1) 记录分隔符除 CRLF 外也接受裸 LF 和裸 CR;
//   2) 文件开头的 UTF-8 BOM 会被跳过(否则会粘到第一个字段上);
//   3) 完全空的物理行被跳过 —— RFC 未规定空行, 保留它会变成"只有一个空字段的
//      记录", 必然撞上列数不一致。
//
// 输出与 JZDocTable::rows 同构: 每行一个 vector<string>, 首行通常是表头。
// ============================================================================

JZFRAMEWORK_API JZResult<std::vector<std::vector<std::string>>> jzParseCsv(const std::string& text);

// 按路径读入并解析; 读不到时 JZResult 带错误信息。
JZFRAMEWORK_API JZResult<std::vector<std::vector<std::string>>> jzReadCsv(const std::string& path);

#endif // JZ_CSV_H_
