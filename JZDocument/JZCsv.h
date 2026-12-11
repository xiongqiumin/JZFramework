#ifndef JZ_CSV_H_
#define JZ_CSV_H_
#pragma once

#include "JZCore/JZResult.h"
#include "JZDocSnapshot.h"

#include <string>
#include <vector>

// ============================================================================
// JZCsv: CSV 文本解析 (JZDocument 的表格能力, 游戏/工具共用)。
//
// 规则: 逗号分隔; 双引号包字段, "" 转义引号; 跳过空行与 '#' 开头的注释行;
//       字段两端空白去掉。不处理跨行引号字段 (游戏配置表用不到)。
// 输出与 JZDocTable::rows 同构: 每行一个 vector<string>, 首行通常是表头。
// ============================================================================

JZFRAMEWORK_API std::vector<std::vector<std::string>> jzParseCsv(const std::string& text);

// 按路径读入并解析; 读不到时 JZResult 带错误信息。
JZFRAMEWORK_API JZResult<std::vector<std::vector<std::string>>> jzReadCsv(const std::string& path);

#endif // JZ_CSV_H_
