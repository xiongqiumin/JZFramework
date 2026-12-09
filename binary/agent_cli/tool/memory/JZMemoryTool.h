#ifndef JZ_MEMORY_TOOL_H_
#define JZ_MEMORY_TOOL_H_

#include <string>

#include "JZCodeTools.h"   // JZCodeTool(工具基类) / ToolCall

// ------------------------------------------------------------------
// memory: 纯文本记忆, 两个作用域共用一个工具
//   global : <dir>/<globalName>         跨任务长期结论(环境/约定/踩过的坑/最终做法)
//   daily  : <dir>/daily/YYYY-MM-DD.md  当日进展与一次性结论, 按天自动分文件
//
// 为什么是"工具 + 固定格式"而不是让模型自己 write_file 维护一个 md:
//   - append 语义: 模型不用 read-modify-write 整个文件(长记忆时这一步极易写坏/截断);
//   - 时间戳 + 单条目, 格式统一, 注入时好读;
//   - 有大小上限, 不会无限膨胀(超了让模型先 replace 整理);
//   - 文件工具被关掉(allowFileTools=false)时记忆仍然可用。
//
// 路径由宿主 setup 给定 —— 模型改不了(工具没有 path 参数 = 没有越界面), 所以这里不做
// 路径审核; 但这条写权限是宿主授权的: dir 配到工作区外就等于往外写。
// 读取/注入的上限是同一个数: 超了只给**最近的**(append 语义下新的在后面), 旧内容还在
// 文件里, 模型可以用 read_file 分段看, 或者用 replace 精简。
//
// search = 直接扫文件(内存里 grep), 不建索引:
//   记忆是 append 的纯文本, 单条就是一行 "- [时间] 内容"; 规模在几十~几百 KB 级,
//   全量逐行扫的代价比维护一份索引(增量更新/切片/一致性)低得多, 也没有额外依赖。
//   多词按空格切分, 全部命中才算(AND), ASCII 不区分大小写; 中文直接子串。
// ------------------------------------------------------------------
class JZMemoryTool : public JZCodeTool
{
public:
    enum Scope { ScopeGlobal = 0, ScopeDaily = 1 };

    JZMemoryTool();

    // dir: 记忆根目录(<workspace>/.jzagent/memory)
    // globalFile: 全局记忆文件全路径(空 = <dir>/.agent_memory.md)
    // maxBytes: 单份记忆的注入上限(<=0 取 8192)
    void setup(const std::string &dir, const std::string &globalFile, int maxBytes);

    virtual void call(const ToolCall &params) override;

    bool enabled() const { return !m_dir.empty(); }
    const std::string &dir() const { return m_dir; }
    const std::string &globalFile() const { return m_globalFile; }

    // YYYY-MM-DD(dayOffset: 0 = 今天, -1 = 昨天)
    static std::string dateText(int dayOffset = 0);
    std::string dailyFile(const std::string &date) const;

    // 读一份记忆(超上限只返回尾部)。返回空串 = 还没有记忆(文件不存在/为空)。
    // 宿主"开工注入"和工具的 read 动作走同一份逻辑 —— 模型读到的 == 注入的, 不两套。
    std::string readMemory(Scope scope, const std::string &date,
                           int *totalBytes = nullptr, bool *truncated = nullptr) const;

private:
    std::string fileOf(Scope scope, const std::string &date) const;

    static bool readRaw(const std::string &file, std::string &text);          // 整份原文(去 BOM)
    static bool writeAll(const std::string &file, const std::string &text, std::string &error);

    std::string m_dir;
    std::string m_globalFile;
    int m_maxBytes = 8192;
};

#endif // !JZ_MEMORY_TOOL_H_
