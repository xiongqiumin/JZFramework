#include "JZEnvTools.h"

#include "JZStd.h"

using namespace std;

JZEnvTool::JZEnvTool()
{
    ToolDefine def;
    def.name = "env";
    // ⚠ 只有 read / search, **没有 replace**: 环境说明是宿主算出来的配置(profile / 授信目录 /
    //   程序表 / 节点清单都来自本机配置), 模型改它改不出新事实, 只会与配置漂移 ——
    //   与 memory(模型自己攒的结论, 必须能改)不同, 所以不给写入口。
    def.description =
        "本机环境说明(工作目录 / 权限档 / 授信目录 / 本机程序表 / 可用节点 / 运行时边界 / 记忆根目录)。\n"
        "action=read  : 一次性读全文(第一次用 terminal_run / remote_ssh / file_sync 前先看它)。\n"
        "action=search: 在环境说明里按关键词找(空格分隔多个词 = 都要命中); 没命中会附全文。\n"
        "内容里没有的(比如某台远端节点内部的细节)以工具回包与代码为准。";
    def.parameters.push_back(makeParam("action", ParamType::String, "read / search"));
    def.parameters.push_back(makeParam("query", ParamType::String, "search 的关键词; 空格分隔多个词 = 全部命中"));
    def.required_parameters.push_back("action");
    setToolDefine(def);
}

void JZEnvTool::setup(const string &text)
{
    m_text = text;
}

void JZEnvTool::setProvider(const function<string()> &provider)
{
    m_provider = provider;
}

// provider 现算的正文优先; 它抛不出异常但可能返回空 —— 空就退回静态文本, 别让模型读到空白。
string JZEnvTool::text() const
{
    if (m_provider)
    {
        string live = m_provider();
        if (!live.empty())
            return live;
    }
    return m_text;
}

void JZEnvTool::call(const ToolCall &params)
{
    string action = str_toLower(str_trimmed(params.params.get("action", "").asString()));
    if (action.empty())
        action = "read";

    // 只认 read / search: 其余(含旧的 replace / write / update)一律拒 ——
    // 环境说明由宿主按本机配置算出, 模型没有写入口, 别静默当 read 蒙过去。
    if (action != "read" && action != "search")
    {
        finish(params, false, "action 只能是 read 或 search(收到: " + action + ")");
        return;
    }

    const string full = text();
    if (full.empty())
    {
        finish(params, false, "这个任务没有配环境说明(宿主没给)");
        return;
    }

    // ---- search: 逐行扫(够用的 grep, 与 memory search 同思路) ----
    if (action == "search")
    {
        vector<string> words;
        {
            string q = str_trimmed(params.params.get("query", "").asString());
            if (!q.empty())
                words = str_split(q, " ", JZ::SkipEmptyParts);
        }
        vector<string> lines = str_split(full, "\n");
        vector<string> hits;
        for (size_t i = 0; i < lines.size(); ++i)
        {
            string line = lines[i];
            if (!line.empty() && line[line.size() - 1] == '\r')
                line.erase(line.size() - 1);
            if (str_trimmed(line).empty())
                continue;
            bool all = !words.empty();
            for (const string &w : words)
            {
                if (w.empty())
                    continue;
                if (!str_contains(line, w, false))       // 不区分大小写
                {
                    all = false;
                    break;
                }
            }
            if (all)
                hits.push_back(to_string(i + 1) + ": " + line);
        }
        if (hits.empty())
            // 没命中就把全文一并给: 环境说明本来就不长, 让模型为一次没命中的 search
            // 再补一次 read 是白绕一步(与 memory search 不同 —— 那份可能很大)。
            finish(params, true, "没有匹配的行, 下面是全文:\n" + full);
        else
            finish(params, true, str_join(hits, "\n"));
        return;
    }

    finish(params, true, full);
}