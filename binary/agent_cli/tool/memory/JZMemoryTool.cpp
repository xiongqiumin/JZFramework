#include "JZMemoryTool.h"

#include <ctime>
#include <string>
#include <utility>
#include <vector>

#include "JZByteArray.h"
#include "JZDir.h"
#include "JZFile.h"
#include "JZFileInfo.h"
#include "JZStd.h"

using namespace std;

namespace {

// 记忆条目时间戳(本地时间)。每日文件按天分, 片内只写时分; 全局文件写完整日期。
string memoryStamp(bool withDate)
{
    time_t t = time(nullptr);
    struct tm tm_buf;
#ifdef _WIN32
    localtime_s(&tm_buf, &t);
#else
    localtime_r(&t, &tm_buf);
#endif
    char buf[64] = {0};
    strftime(buf, sizeof(buf), withDate ? "%Y-%m-%d %H:%M" : "%H:%M", &tm_buf);
    return string(buf);
}

} // namespace

string JZMemoryTool::dateText(int dayOffset)
{
    time_t t = time(nullptr);
    t += (time_t)dayOffset * 86400;
    struct tm tm_buf;
#ifdef _WIN32
    localtime_s(&tm_buf, &t);
#else
    localtime_r(&t, &tm_buf);
#endif
    char buf[32] = {0};
    strftime(buf, sizeof(buf), "%Y-%m-%d", &tm_buf);
    return string(buf);
}

JZMemoryTool::JZMemoryTool()
{
    ToolDefine def;
    def.name = "memory";
    def.description =
        "纯文本长期记忆(agent 开工时会被自动带进上下文, 所以只记\"下次还用得上\"的结论, 不记流水账)。\n"
        "scope=global 跨任务的长期结论(环境事实: 构建/运行命令、程序路径、依赖版本; 接口/目录约定; "
        "踩过的坑; 最终做法)。\n"
        "scope=daily  当天的进展与一次性结论(默认)。按天自动分文件, 不会和旧日子混在一起。\n"
        "action=read    : 看记忆内容(scope 缺省 all = 全局 + 今天; 可加 date 看某一天)。\n"
        "action=search  : 在记忆里按关键词找(全量扫描, 不建索引; 返回 文件:行号: 内容)。"
        "query 空格分隔多个词 = 都要命中, 不区分大小写。scope 缺省 all = 全局 + 所有每日文件; "
        "加 date 只看某一天; limit 限制返回行数(默认 20)。旧结论没被自动注入时, 用这个找。\n"
        "action=append  : 追加一条(自动带时间戳)。收尾前自检: 这次有没有值得下次复用的结论? "
        "有就写, 没有就不写。\n"
        "action=replace : 整份重写。只在需要精简/纠正过时结论时用, 重写前先 read, 别丢内容。";
    def.parameters.push_back(makeParam("action", ParamType::String, "read / search / append / replace"));
    def.parameters.push_back(makeParam("scope", ParamType::String,
        "global(跨任务长期) / daily(当天, 默认); read/search 时还可用 all"));
    def.parameters.push_back(makeParam("query", ParamType::String,
        "search 的关键词; 空格分隔多个词 = 全部命中(AND), 不区分大小写"));
    def.parameters.push_back(makeParam("text", ParamType::String,
        "append / replace 要写入的内容(append 一条一句或一小段; replace 是整份新内容)"));
    def.parameters.push_back(makeParam("date", ParamType::String,
        "可选, YYYY-MM-DD; daily 用。read 缺省今天, search 缺省=所有每日文件"));
    def.parameters.push_back(makeParam("limit", ParamType::Number,
        "可选, search 返回的最大行数(默认 20, 最多 100)"));
    def.required_parameters.push_back("action");
    setToolDefine(def);
}

void JZMemoryTool::setup(const string &dir, const string &globalFile, int maxBytes)
{
    m_dir = dir;
    m_globalFile = globalFile.empty() ? codeNormalizePath(m_dir + "/.agent_memory.md")
                                      : codeNormalizePath(globalFile);
    m_maxBytes = maxBytes > 0 ? maxBytes : 8192;
}

string JZMemoryTool::dailyFile(const string &date) const
{
    return codeNormalizePath(m_dir + "/daily/" + date + ".md");
}

string JZMemoryTool::fileOf(Scope scope, const string &date) const
{
    return scope == ScopeGlobal ? m_globalFile : dailyFile(date);
}

bool JZMemoryTool::readRaw(const string &file, string &text)
{
    text.clear();
    if (file.empty())
        return false;
    JZFileInfo info(file);
    if (!info.exists() || !info.isFile())
        return false;

    JZFile f;
    if (!f.open(file, "rb"))
        return false;
    JZByteArray data = f.readAll();
    f.close();

    text.assign(data.data(), data.size());
    // 去掉 BOM: 记忆文件是给人看也给人编的, 编辑器存出来的 BOM 别渗进模型上下文
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text = text.substr(3);
    return true;
}

bool JZMemoryTool::writeAll(const string &file, const string &text, string &error)
{
    string dir = JZFileInfo(file).path();
    if (!dir.empty())
    {
        JZDir parent;
        if (!parent.exists(dir) && !parent.mkpath(dir))
        {
            error = "创建记忆文件所在目录失败: " + dir;
            return false;
        }
    }

    JZFile f;
    if (!f.open(file, "wb"))
    {
        error = "打开记忆文件失败(权限?): " + file;
        return false;
    }
    int written = f.write(str_toUtf8(text));
    f.close();
    if (written != (int)text.size())
    {
        error = "写入记忆文件长度不符: " + file;
        return false;
    }
    return true;
}

string JZMemoryTool::readMemory(Scope scope, const string &date,
                                int *totalBytes, bool *truncated) const
{
    if (totalBytes)
        *totalBytes = 0;
    if (truncated)
        *truncated = false;

    const string file = fileOf(scope, date);
    string text;
    if (!readRaw(file, text))
        return string();

    while (!text.empty() && (text[text.size() - 1] == '\n' || text[text.size() - 1] == '\r'))
        text.erase(text.size() - 1);

    if (totalBytes)
        *totalBytes = (int)text.size();
    if ((int)text.size() <= m_maxBytes)
        return text;

    // 超上限: 只给最近的(append 语义下新的在后面), 旧的还在文件里, 让它自己去看/去精简
    if (truncated)
        *truncated = true;
    string tail = text.substr(text.size() - m_maxBytes);
    size_t nl = tail.find('\n');
    if (nl != string::npos)
        tail = tail.substr(nl + 1);
    return "(更早的内容已省略: 共 " + to_string(text.size()) + " 字节, 上限 " + to_string(m_maxBytes) +
           " 字节。旧内容还在 " + file + " 里, 可以用 read_file 分段看; 如果不再有用, "
           "用 memory replace 把它精简掉)\n" + tail;
}

void JZMemoryTool::call(const ToolCall &params)
{
    if (!enabled())
    {
        finish(params, false, "记忆功能没有配置存储目录, 不可用");
        return;
    }

    string action = str_toLower(str_trimmed(params.params.get("action", "").asString()));
    string scopeText = str_toLower(str_trimmed(params.params.get("scope", "").asString()));
    string text = params.params.get("text", "").asString();
    string query = str_trimmed(params.params.get("query", "").asString());
    string date = str_trimmed(params.params.get("date", "").asString());
    bool dateGiven = !date.empty();          // search 用它区分"只看某天"和"所有天"
    if (date.empty())
        date = dateText(0);
    if (action.empty())
        action = "read";       // 缺省只读: 写动作必须显式说, 免得误写

    // ---- read: scope 缺省 all(全局 + 指定日), 也能只看一个 ----
    if (action == "read")
    {
        bool readGlobal = (scopeText.empty() || scopeText == "all" || scopeText == "global");
        bool readDaily = (scopeText.empty() || scopeText == "all" || scopeText == "daily");
        if (!readGlobal && !readDaily)
        {
            finish(params, false, "scope 必须是 global / daily / all");
            return;
        }

        string out = "记忆根目录: " + m_dir + "\n";
        bool any = false;

        if (readGlobal)
        {
            int total = 0;
            bool cut = false;
            string mem = readMemory(ScopeGlobal, date, &total, &cut);
            out += "[全局] " + m_globalFile + "  共 " + to_string(total) + " 字节" +
                   (cut ? " (本次只返回最近的部分)" : "") + "\n";
            out += str_trimmed(mem).empty() ? "(空)\n" : (mem + "\n");
            any = any || !str_trimmed(mem).empty();
        }
        if (readDaily)
        {
            int total = 0;
            bool cut = false;
            string mem = readMemory(ScopeDaily, date, &total, &cut);
            out += "[每日 " + date + "] " + dailyFile(date) + "  共 " + to_string(total) + " 字节" +
                   (cut ? " (本次只返回最近的部分)" : "") + "\n";
            out += str_trimmed(mem).empty() ? "(空)\n" : (mem + "\n");
            any = any || !str_trimmed(mem).empty();
        }

        if (!any)
            out += "还没有记忆。后面得到值得复用的结论时, 用 memory append 写进来"
                   "(当天结论 scope=daily, 跨任务长期结论 scope=global)。";
        finish(params, true, out);
        return;
    }

    // ---- search: 逐行扫记忆文件(够用的 grep) ----
    if (action == "search")
    {
        bool readGlobal = (scopeText.empty() || scopeText == "all" || scopeText == "global");
        bool readDaily = (scopeText.empty() || scopeText == "all" || scopeText == "daily");
        if (!readGlobal && !readDaily)
        {
            finish(params, false, "scope 必须是 global / daily / all");
            return;
        }
        if (query.empty())
        {
            finish(params, false, "search 需要 query(关键词; 空格分隔多个词 = 都要命中)");
            return;
        }

        int limit = params.params.get("limit", 0).asInt();
        if (limit <= 0)
            limit = 20;
        if (limit > 100)
            limit = 100;

        // 关键词: 空白切分。记忆是 append 的短条目, 词越多越准, 不必做分词/权重。
        vector<string> words;
        {
            string cur;
            for (size_t i = 0; i < query.size(); ++i)
            {
                char c = query[i];
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                {
                    if (!cur.empty())
                    {
                        words.push_back(cur);
                        cur.clear();
                    }
                }
                else
                {
                    cur += c;
                }
            }
            if (!cur.empty())
                words.push_back(cur);
        }

        // 待扫文件: 新的在前(每日文件按文件名倒序), 命中数饱和时先看到最近的
        vector<pair<string, bool>> files;      // (路径, 是否全局)
        if (readGlobal)
            files.push_back(make_pair(m_globalFile, true));
        if (readDaily)
        {
            if (dateGiven)
            {
                files.push_back(make_pair(dailyFile(date), false));
            }
            else
            {
                JZDir dailyDir(codeNormalizePath(m_dir + "/daily"));
                vector<JZFileInfo> list = dailyDir.entryInfoList(
                    vector<string>(1, "*.md"), JZDir::Files | JZDir::NoDotAndDotDot,
                    JZDir::SortName | JZDir::SortReversed);
                for (size_t i = 0; i < list.size(); ++i)
                    files.push_back(make_pair(
                        codeNormalizePath(m_dir + "/daily/" + list[i].fileName()), false));
            }
        }

        int totalHits = 0;
        int shown = 0;
        string out;
        for (size_t i = 0; i < files.size(); ++i)
        {
            const bool isGlobal = files[i].second;
            const string &file = files[i].first;
            string raw;
            if (!readRaw(file, raw))
                continue;      // 还没写过(全局文件/某天文件不存在) = 跳过, 不算错

            size_t pos = 0;
            int lineNo = 0;
            while (pos <= raw.size())
            {
                size_t nl = raw.find('\n', pos);
                string line = (nl == string::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
                pos = (nl == string::npos) ? raw.size() + 1 : nl + 1;
                ++lineNo;
                if (!line.empty() && line[line.size() - 1] == '\r')
                    line.erase(line.size() - 1);
                if (line.empty())
                    continue;

                bool all = true;
                for (size_t w = 0; w < words.size(); ++w)
                {
                    if (!str_contains(line, words[w], false))     // 不区分大小写
                    {
                        all = false;
                        break;
                    }
                }
                if (!all)
                    continue;

                ++totalHits;
                if (shown >= limit)
                    continue;        // 继续数总数, 只是不再列
                ++shown;
                out += (isGlobal ? "[全局] " : "[每日] ") + file + ":" + to_string(lineNo) + ": " +
                       str_utf8_truncate(str_trimmed(line), 300) + "\n";
            }
        }

        string head = "搜索 \"" + query + "\": 扫了 " + to_string(files.size()) + " 个记忆文件, 命中 " +
                      to_string(totalHits) + " 行";
        if (totalHits > shown)
            head += "(只列最近的 " + to_string(shown) + " 行; 用 date 限定某天, 或换更精确的关键词)";
        head += "\n";

        if (totalHits == 0)
        {
            out = "没有命中。换个关键词试试, 或者用 action=read 直接看全文"
                  "(read 的 scope=all 会带上全局和今天)。";
        }
        finish(params, true, head + out);
        return;
    }

    // ---- append / replace: scope 缺省 daily ----
    if (action == "append" || action == "replace")
    {
        bool isGlobal = (scopeText == "global");
        if (!scopeText.empty() && !isGlobal && scopeText != "daily")
        {
            finish(params, false, "写记忆的 scope 只能是 global / daily");
            return;
        }
        if (str_trimmed(text).empty())
        {
            finish(params, false, "text 不能为空");
            return;
        }

        Scope scope = isGlobal ? ScopeGlobal : ScopeDaily;
        const string file = fileOf(scope, date);

        string body;
        if (action == "append")
        {
            // 记忆每次开工都要注入上下文: 无限长 = 每次任务都白烧一遍 token, 还会把真正
            // 关键的结论挤到省略区外面。所以超过硬上限就拒绝追加, 逼模型先精简 ——
            // 这一次"什么才算关键"的取舍, 比继续往上堆有价值。
            string raw;
            readRaw(file, raw);
            long long hard = (long long)m_maxBytes * 4;
            if ((long long)raw.size() > hard)
            {
                finish(params, false, "记忆文件已 " + to_string(raw.size()) + " 字节, 超过上限 " +
                                          to_string(hard) + " 字节。请先 read, 再用 memory replace "
                                          "精简成条目式结论(合并重复的、删掉过时的), 然后继续。");
                return;
            }

            while (!raw.empty() && (raw[raw.size() - 1] == '\n' || raw[raw.size() - 1] == '\r'))
                raw.erase(raw.size() - 1);

            string one = text;
            str_replace(one, "\r\n", "\n");
            str_replace(one, "\n", "\n  ");     // 多行缩进两格: 一条一块, 注入时好读
            string entry = "- [" + memoryStamp(isGlobal) + "] " + one;
            body = raw.empty() ? entry : (raw + "\n" + entry);
            body += "\n";
        }
        else
        {
            body = text;
            if (!body.empty() && body[body.size() - 1] != '\n')
                body += "\n";
        }

        string error;
        if (!writeAll(file, body, error))
        {
            finish(params, false, error, DenyReason::WriteDenied);
            return;
        }

        string msg = (action == "append" ? "已追加到" : "已重写");
        msg += (isGlobal ? "全局记忆" : ("每日记忆 " + date));
        msg += "(" + file + ", 现在 " + to_string(body.size()) + " 字节)";
        if ((int)body.size() > m_maxBytes)
            msg += "。⚠ 已超过注入上限 " + to_string(m_maxBytes) + " 字节, 超出的旧内容不会被自动带进上下文, "
                   "建议用 memory replace 精简";
        finish(params, true, msg);
        return;
    }

    finish(params, false, "action 必须是 read / search / append / replace");
}
