// 代码工具类的冒烟测试: search_file(按文件名找文件) / search_context(搜文本·正则)
//
// 为什么要单测这两个名字: 以前只有一个 "search_file", 做的却是"搜内容" —— 名字与行为不符,
// 模型想"按文件名找文件"只能拿 file_filter 硬凑。现在拆开:
//   search_file    按文件名 / 相对路径找文件(通配符), 只回路径
//   search_context 搜文本 / 正则, 回 "路径:行号:内容"
// 这一层是模型真正看到的东西(回包文案、跳过说明、上限提示), 所以单独测:
//
// 覆盖:
//   工具名与注册名一致(改名没漏) / 通配符与"文件名或路径任一命中" / 大小写不敏感 / 递归
//   跳过生成目录(build)并在回包里说明 / max_results 上限提示 / 无匹配时的统计
//   search_context 的文本·正则·file_filters·非法正则报错 / 参数缺失报错
//   bash 风格路径翻译(整张 MSYS 挂载表)
//   web_search / web_fetch 被**并行调用**时两次结果都要回来(回归: 旧实现共享成员状态, 并发互踩)
// 期望输出: ALL PASS
//
// 注: 搜索类工具都是**同步**回包(finish 里直接 emit), 不需要事件循环; 只有最后一组
//     web_search/web_fetch 并行用例是异步的, 那一段自己跑 JZEventLoop 等结果。

#include <stdio.h>

#include <fstream>
#include <map>
#include <string>

#include "JZApplication.h"
#include "JZCodeTools.h"
#include "JZWebSearchTool.h"
#include "JZWebFetchTool.h"
#include "JZDir.h"
#include "JZEventLoop.h"
#include "JZHttpServer.h"
#include "JZNetworkAccessManager.h"
#include "JZShell/JZShellAudit.h"
#include "JZShell/JZShellPolicy.h"
#include "JZThread.h"
#include "JZTimer.h"
#include "JZVirtualTerminalConfig.h"
#include "json/json.h"

using namespace std;

static int g_fail = 0;

static void check(bool ok, const string &what)
{
    printf("%s %s\n", ok ? "[ok]  " : "[fail]", what.c_str());
    if (!ok)
        g_fail++;
}

static bool contains(const string &text, const string &needle)
{
    return text.find(needle) != string::npos;
}

// 整串是不是合法 UTF-8(不允许末尾留下半个字符)。
// 用来抓"字节截断切碎多字节字符 ⇒ 落到模型那儿是 U+FFFD 乱码"这类回归。
static bool isValidUtf8(const string &s)
{
    size_t i = 0;
    while (i < s.size())
    {
        const unsigned char c = (unsigned char)s[i];
        size_t need = 0;
        if (c < 0x80)
            need = 1;
        else if ((c & 0xE0) == 0xC0)
            need = 2;
        else if ((c & 0xF0) == 0xE0)
            need = 3;
        else if ((c & 0xF8) == 0xF0)
            need = 4;
        else
            return false;                       // 续字节出现在首字节位置 / 非法首字节
        if (i + need > s.size())
            return false;                       // 尾部不足一个完整字符
        for (size_t k = 1; k < need; ++k)
            if (((unsigned char)s[i + k] & 0xC0) != 0x80)
                return false;                   // 续字节不合法
        i += need;
    }
    return true;
}

// test 里的参数要带 \n / 尾随空格 / 引号, 走一遍 JSON 转义再交给工具。
static string jsonString(const string &s)
{
    string out = "\"";
    for (size_t i = 0; i < s.size(); ++i)
    {
        const unsigned char c = (unsigned char)s[i];
        switch (c)
        {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)c);
                out += buf;
            }
            else
                out += (char)c;
            break;
        }
    }
    out += "\"";
    return out;
}

// 宿主: 工具只需要"终端配置(目录边界)"与"读文件"两件事, 这里给最小实现
class TestHost : public ICodeToolHost
{
public:
    JZVirtualTerminalConfig cfg;

    const JZVirtualTerminalConfig &toolTerminalConfig() const override { return cfg; }

    bool toolReadFile(const std::string &absPath, std::string &text, std::string &error) override
    {
        std::ifstream in(absPath.c_str(), std::ios::binary);
        if (!in.is_open())
        {
            error = "读不了文件: " + absPath;
            return false;
        }
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        text = content;
        return true;
    }
};

// 一次调用的回包
struct LastResult
{
    int count = 0;
    bool ok = false;
    string text;
};

// 本地搜索源(返回 RSS): ⚠ 故意延迟 300ms 才回 - 这样两次调用**一定**重叠在途,
// 才踩得到"并发调用互相取消/互相覆盖状态"那个坑(不等延迟就是这个 bug 的触发条件)。
class SlowRssHandler : public JZHttpHandler
{
public:
    void handle(JZHttpServerClient *client, const JZHttpRequest &req) override
    {
        string q = req.queryParam("q");
        string body = "<rss><channel><item><title>" + q + "-TITLE</title>"
                      "<link>http://127.0.0.1/x/" + q + "</link>"
                      "<description>desc-" + q + "</description></item></channel></rss>";
        slowRespond(client, body, "application/rss+xml");
    }

protected:
    static void slowRespond(JZHttpServerClient *client, const string &body, const char *ctype)
    {
        string head = string("HTTP/1.1 200 OK\r\nContent-Type: ") + ctype +
                      "\r\nContent-Length: " + to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
        const string resp = head + body;
        // 定时器挂在 client 上: 连接断了就不会再发
        JZTimer::singleShot(300, client, [client, resp]() {
            client->response(JZByteArray(resp.data(), (int)resp.size()));
        });
    }
};

// 本地网页(给 web_fetch 用)
class SlowPageHandler : public SlowRssHandler
{
public:
    void handle(JZHttpServerClient *client, const JZHttpRequest &req) override
    {
        string tag = req.queryParam("tag");
        slowRespond(client, "<html><body><p>PAGE-" + tag + "</p></body></html>", "text/html");
    }
};

// 本地 DeepSeek Search API 模拟端: 记录 POST/Bearer/JSON body, 返回 DeepSeek 形状结果
class DeepSeekSearchHandler : public JZHttpHandler
{
public:
    string auth;
    string contentType;
    Json::Value body;
    int hits = 0;

    void handle(JZHttpServerClient *client, const JZHttpRequest &req) override
    {
        hits++;
        auth = req.header("Authorization");
        contentType = req.header("Content-Type");
        Json::Reader reader;
        reader.parse(str_fromUtf8(req.body()), body);

        Json::Value root(Json::objectValue);
        root["type"] = "text";
        Json::Value item(Json::objectValue);
        item["rerank_score"] = 2.4;
        item["title"] = "DS-TITLE";
        item["url"] = "https://example.com/deepseek-v4";
        item["snippet"] = "DS-SNIPPET";
        item["summary"] = "DS-SUMMARY";
        item["content"] = "";
        item["site_name"] = Json::Value();
        item["site_icon"] = Json::Value();
        item["date"] = "2026-06-01T08:00:00+08:00";
        item["authority"] = 3;
        Json::Value results(Json::arrayValue);
        results.append(item);
        root["results"] = results;

        const string respBody = Json::FastWriter().write(root);
        const string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                            to_string(respBody.size()) + "\r\nConnection: close\r\n\r\n" + respBody;
        client->response(JZByteArray(resp.data(), (int)resp.size()));
    }
};

// 只数请求次数、返回一条通用结果的 GET 搜索端(额度限流用例用):
//   hits 用来断言"超出额度那次没发请求" —— 这是额度是否真生效的唯一机械证据。
class CountingSearchHandler : public JZHttpHandler
{
public:
    int hits = 0;

    void handle(JZHttpServerClient *client, const JZHttpRequest &) override
    {
        hits++;
        Json::Value root(Json::objectValue);
        Json::Value item(Json::objectValue);
        item["title"] = "Q-TITLE";
        item["url"] = "https://example.com/q";
        item["snippet"] = "Q-SNIPPET";
        Json::Value results(Json::arrayValue);
        results.append(item);
        root["results"] = results;

        const string respBody = Json::FastWriter().write(root);
        const string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                            to_string(respBody.size()) + "\r\nConnection: close\r\n\r\n" + respBody;
        client->response(JZByteArray(resp.data(), (int)resp.size()));
    }
};

class CodeToolTest
{
public:
    int run()
    {
        // 自己的临时工作区(建在 exe 目录下), 免得污染仓库
        m_ws = jzApp->applicationDirPath() + "/codetools_ws";
        JZDir(m_ws).removeRecursively();
        JZDir().mkpath(m_ws);

        m_host.cfg.zone.workspace = m_ws;

        makeFile("src/a.ts", "const a = 1; // NEEDLE_A\n");
        makeFile("src/sub/b.ts", "// NEEDLE_B\nconst b = 2;\n");
        makeFile("other/c.ts", "// needle_c(小写)\n");
        // 文件名带逗号: 验证数组里逗号是字面字符(旧字符串调用也不再按逗号拆)
        makeFile("comma/a,b.md", "NEEDLE_COMMA\n");
        // 类型声明(真实工程里的布局: js_wrapper/<包>/types/*.d.ts)
        makeFile("js_wrapper/net/types/http.d.ts", "export function createServer(): void;\n");
        makeFile("js_wrapper/core/types/bytes.d.ts", "export class ByteReader {}\n");
        // 生成目录里的同名文件: 默认必须被跳过, 且要在回包里说明
        makeFile("build/gen/skip.d.ts", "export const generated: number;\n");

        printf("     workspace=%s\n\n", m_ws.c_str());

        m_file.setHost(&m_host);
        m_context.setHost(&m_host);
        m_read.setHost(&m_host);
        m_modify.setHost(&m_host);
        connect(&m_file.sigResult, [this](const ToolCallResult &r) { record(m_fileRes, r); });
        connect(&m_context.sigResult, [this](const ToolCallResult &r) { record(m_contextRes, r); });
        connect(&m_read.sigResult, [this](const ToolCallResult &r) { record(m_readRes, r); });
        connect(&m_modify.sigResult, [this](const ToolCallResult &r) { record(m_modifyRes, r); });

        check(m_file.toolName() == "search_file", "工具名 = search_file (找文件)");
        check(m_context.toolName() == "search_context", "工具名 = search_context (搜内容, 原 search_file 改名)");
        const auto &fp = m_file.toolDefine().parameters;
        const auto &cp = m_context.toolDefine().parameters;
        check(!fp.empty() && fp[0].name == "patterns" && fp[0].type == ParamType::Array &&
              fp[0].array_item_type.isSome() && fp[0].array_item_type.value() == ParamType::String,
              "search_file schema 宣传 patterns:string[]");
        check(cp.size() > 2 && cp[2].name == "file_filters" && cp[2].type == ParamType::Array &&
              cp[2].array_item_type.isSome() && cp[2].array_item_type.value() == ParamType::String,
              "search_context schema 宣传 file_filters:string[]");
        const auto &fileParams = m_file.toolDefine().parameters;
        const auto &contextParams = m_context.toolDefine().parameters;
        check(!fileParams.empty() && fileParams[0].name == "patterns" &&
              fileParams[0].type == ParamType::Array && fileParams[0].array_item_type.isSome() &&
              fileParams[0].array_item_type.value() == ParamType::String,
              "search_file 的 patterns schema 是 string[]");
        check(contextParams.size() > 2 && contextParams[2].name == "file_filters" &&
              contextParams[2].type == ParamType::Array && contextParams[2].array_item_type.isSome() &&
              contextParams[2].array_item_type.value() == ParamType::String,
              "search_context 的 file_filters schema 是 string[]");

        testBashPathTranslate();
        testZoneResolveRelativeParent();
        testCheckCriticalFloorBashCd();
        testFindByName();
        testFindByPathPattern();
        testFindScopeAndOptions();
        testFindEdges();
        testSearchContent();
        testSearchEdges();
        testModifyFileTextSemantics();
        testReadFileByteBudget();
        testTextClassifyEdges();
        testSkippedCountOnlyCountsScanned();
        testWebToolsParallel();
        testWebSearchDeepSeek();
        testWebSearchFailover();
        testWebSearchStrategies();
        testWebSearchQuota();

        printf("\n%s: fail=%d\n", g_fail == 0 ? "ALL PASS" : "FAILED", g_fail);
        return g_fail;
    }

private:
    static void record(LastResult &out, const ToolCallResult &r)
    {
        out.count++;
        out.ok = r.isOk;
        out.text = r.result;
    }

    void makeFile(const string &rel, const string &content)
    {
        const string abs = m_ws + "/" + rel;
        const size_t slash = abs.find_last_of('/');
        if (slash != string::npos)
            JZDir().mkpath(abs.substr(0, slash));      // 父目录不存在就建出来
        std::ofstream out(abs.c_str(), std::ios::binary);
        out.write(content.c_str(), (std::streamsize)content.size());
        out.close();
    }

    static ToolCall makeCall(const string &argsJson)
    {
        ToolCall tc;
        tc.id = "call";
        tc.type = "function";
        tc.function_args = argsJson;
        Json::Reader reader;
        if (!reader.parse(argsJson, tc.params))
            tc.params = Json::Value(Json::objectValue);
        return tc;
    }

    void runFile(const string &argsJson)
    {
        m_fileRes = LastResult();
        m_file.call(makeCall(argsJson));
    }

    void runContext(const string &argsJson)
    {
        m_contextRes = LastResult();
        m_context.call(makeCall(argsJson));
    }

    void runRead(const string &argsJson)
    {
        m_readRes = LastResult();
        m_read.call(makeCall(argsJson));
    }

    void runModify(const string &argsJson)
    {
        m_modifyRes = LastResult();
        m_modify.call(makeCall(argsJson));
    }

    string readFile(const string &rel)
    {
        std::ifstream in((m_ws + "/" + rel).c_str(), std::ios::binary);
        return string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    // ---- search_file ----

    void testFindByName()
    {
        printf("search_file: 按文件名\n");
        runFile("{\"patterns\":[\"*.d.ts\"]}");
        check(m_fileRes.ok && m_fileRes.count == 1, "调用成功且只回一次包");
        check(contains(m_fileRes.text, "js_wrapper/net/types/http.d.ts"), "命中 js_wrapper/net/types/http.d.ts");
        check(contains(m_fileRes.text, "js_wrapper/core/types/bytes.d.ts"), "命中整棵树里的同类文件(递归)");
        check(contains(m_fileRes.text, "共 2 项"), "只回 js_wrapper 下那两个, 不含其它扩展名");
        check(m_fileRes.text.find("build/gen/skip.d.ts") == string::npos, "生成目录 build 里的文件没被扫到");
        check(contains(m_fileRes.text, "已跳过这些生成/隐藏目录") && contains(m_fileRes.text, "build"),
              "回包里说明了被跳过的目录(build)");

        runFile("{\"pattern\":\"b.ts\"}");   // 旧字段兼容: 单个字符串当一个 pattern
        check(contains(m_fileRes.text, "src/sub/b.ts"), "按精确文件名命中(含子目录)");

        runFile("{\"patterns\":[\"*.D.TS\"]}");
        check(contains(m_fileRes.text, "js_wrapper/net/types/http.d.ts"), "默认不区分大小写(*.D.TS 也能命中)");
        runFile("{\"patterns\":[\"*.D.TS\"],\"case_sensitive\":true}");
        check(contains(m_fileRes.text, "没有匹配"), "case_sensitive=true 时不命中");
    }

    void testFindByPathPattern()
    {
        printf("search_file: 按路径通配\n");
        runFile("{\"patterns\":[\"js_wrapper/*/types/*.d.ts\"]}");
        check(m_fileRes.ok && contains(m_fileRes.text, "共 2 项"),
              "路径式通配命中 2 个(靠相对路径匹配, 不是文件名)");
        check(contains(m_fileRes.text, "js_wrapper/net/types/http.d.ts") &&
                  contains(m_fileRes.text, "js_wrapper/core/types/bytes.d.ts"),
              "两个包目录都在结果里");

        runFile("{\"patterns\":[\"src\",\"js_wrapper/core\"]}");
        check(contains(m_fileRes.text, "src/a.ts") || contains(m_fileRes.text, "src/"),
              "数组第一个模式生效");
        check(contains(m_fileRes.text, "js_wrapper/core"), "数组第二个模式生效");

        runFile("{\"pattern\":\"src,js_wrapper/core\"}");
        check(!m_fileRes.ok || contains(m_fileRes.text, "没有匹配"),
              "旧字符串里的逗号是字面字符，不再拆成多个模式");

        runFile("{\"patterns\":[\"a,b.md\"]}");
        check(m_fileRes.ok && contains(m_fileRes.text, "comma/a,b.md"),
              "数组模式里的逗号是字面字符，能匹配含逗号的文件名");
    }

    void testFindScopeAndOptions()
    {
        printf("search_file: path 与上限\n");
        runFile("{\"patterns\":[\"*.ts\"],\"path\":\"src\"}");
        check(m_fileRes.ok, "指定 path=src 能跑");
        check(contains(m_fileRes.text, "src/a.ts") && contains(m_fileRes.text, "src/sub/b.ts"),
              "path 之下递归命中两个 .ts");
        check(m_fileRes.text.find("other/c.ts") == string::npos, "path 之外的文件没被扫到");

        runFile("{\"patterns\":[\"*.ts\"],\"path\":\"src/sub/b.ts\"}");
        check(m_fileRes.ok && contains(m_fileRes.text, "src/sub/b.ts"), "path 直接给一个文件时命中它就回它");

        runFile("{\"patterns\":[\"*.ts\"],\"path\":\"src/a.ts\",\"file_filter\":\"x\"}");
        check(m_fileRes.ok, "path 给文件时不再受 file_filter 影响(那是 search_context 的参数)");

        runFile("{\"patterns\":[\"*.ts\"],\"max_results\":1}");
        check(contains(m_fileRes.text, "已达 max_results 上限"), "max_results 触顶有明确提示");

        // 真去生成目录里找: 跳过只作用于"递归的子目录", 直接指过去应该能扫到
        runFile("{\"patterns\":[\"skip.d.ts\"],\"path\":\"build\"}");
        check(m_fileRes.ok && contains(m_fileRes.text, "build/gen/skip.d.ts"),
              "直接把 path 指到生成目录时能扫到里面的文件");
    }

    void testFindEdges()
    {
        printf("search_file: 边界\n");
        runFile("{\"patterns\":[]}");
        check(!m_fileRes.ok && contains(m_fileRes.text, "patterns 不能为空"), "空 patterns 明确报错");

        runFile("{\"patterns\":[\"\"]}");
        check(!m_fileRes.ok && contains(m_fileRes.text, "不能为空字符串"), "空字符串模式明确报错");

        runFile("{\"patterns\":[\"nope*.zzz\"]}");
        check(m_fileRes.ok && contains(m_fileRes.text, "没有匹配"), "没有匹配时回统计信息, 不是错误");
        check(contains(m_fileRes.text, "已扫描"), "无匹配回包带扫描量");

        runFile("{\"patterns\":[\"*.ts\"],\"path\":\"not_exist_dir\"}");
        check(!m_fileRes.ok && contains(m_fileRes.text, "路径不存在"), "path 不存在明确报错");

        runFile("{\"patterns\":[\"c.ts\"],\"path\":\"other/c.ts\"}");
        check(m_fileRes.ok, "path 直接给文件且命中");

        runFile("{\"patterns\":[\"x.ts\"],\"path\":\"other/c.ts\"}");
        check(!m_fileRes.ok && contains(m_fileRes.text, "不匹配"), "path 给文件但不匹配时明确报错(不静默回空)");
    }

    // ---- search_context ----

    void testSearchContent()
    {
        printf("search_context: 搜内容\n");
        runContext("{\"pattern\":\"NEEDLE_A\"}");
        check(m_contextRes.ok && m_contextRes.count == 1, "调用成功且只回一次包");
        check(contains(m_contextRes.text, "src/a.ts:1:"), "回 \"相对路径:行号:内容\"");

        runContext("{\"pattern\":\"needle_b\"}");
        check(contains(m_contextRes.text, "src/sub/b.ts:1:"), "默认不区分大小写");

        runContext("{\"pattern\":\"needle_b\",\"case_sensitive\":true}");
        check(contains(m_contextRes.text, "没有找到匹配"), "case_sensitive=true 时不命中");

        runContext("{\"pattern\":\"export\",\"path\":\"js_wrapper\",\"regex\":true}");
        check(contains(m_contextRes.text, "js_wrapper/net/types/http.d.ts:1:") &&
                  contains(m_contextRes.text, "js_wrapper/core/types/bytes.d.ts:1:"),
              "regex=true + path=js_wrapper 命中两份声明");

        runContext("{\"pattern\":\"NEEDLE_[AB]\",\"regex\":true}");
        check(contains(m_contextRes.text, "共 2 处"), "正则命中两处");

        runContext("{\"pattern\":\"const\",\"path\":\"src\",\"file_filters\":[\"*.ts\"]}");
        check(contains(m_contextRes.text, "src/a.ts:1:"), "file_filters 生效");
        runContext("{\"pattern\":\"const\",\"path\":\"src\",\"file_filters\":[\"*.ts\",\"*.cpp\"]}");
        check(contains(m_contextRes.text, "src/a.ts:1:"), "file_filters 数组多项生效");
        runContext("{\"pattern\":\"const\",\"path\":\"src\",\"file_filter\":\"*.cpp\"}");
        check(contains(m_contextRes.text, "没有找到匹配"), "旧 file_filter 字符串仍兼容");

        runContext("{\"pattern\":\"NEEDLE_COMMA\",\"path\":\"comma\",\"file_filters\":[\"a,b.md\"]}");
        check(m_contextRes.ok && contains(m_contextRes.text, "comma/a,b.md:1:"),
              "file_filters 里的逗号是字面字符，能匹配含逗号的文件名");
    }

    void testSearchEdges()
    {
        printf("search_context: 边界\n");
        runContext("{\"pattern\":\"(\",\"regex\":true}");
        check(!m_contextRes.ok && contains(m_contextRes.text, "正则表达式无效"), "非法正则明确报错, 不静默变成没匹配");

        runContext("{\"pattern\":\"\"}");
        check(!m_contextRes.ok && contains(m_contextRes.text, "pattern 不能为空"), "空 pattern 明确报错");

        runContext("{\"pattern\":\"generated\",\"path\":\"build/gen/skip.d.ts\"}");
        check(m_contextRes.ok && contains(m_contextRes.text, "build/gen/skip.d.ts:1:"),
              "path 直接指文件时可以搜生成目录里的文件");
    }

    // read_file / modify_file 文本语义:
    //   read_file 展示不露 BOM、CRLF 显示为 LF;
    //   modify_file 用 LF old_str 也能匹配 CRLF 文件, 写回后 BOM/CRLF 原样保留。
    void testModifyFileTextSemantics()
    {
        printf("read_file / modify_file: BOM + CRLF 文本语义\n");
        const string bom = "\xEF\xBB\xBF";
        const string rel = "src/crlf_bom.txt";
        makeFile(rel, bom + "alpha = 1\r\nbeta = 2   \r\n");

        runRead("{\"path\":" + jsonString(rel) + "}");
        check(m_readRes.ok && contains(m_readRes.text, "alpha = 1"), "read_file 能读 BOM 文件");
        check(m_readRes.text.find(bom) == string::npos, "read_file 展示层不露 UTF-8 BOM");
        check(m_readRes.text.find("\r\n") == string::npos, "read_file 展示层把 CRLF 转成 LF");

        // old_str 按 read_file 展示写: LF + 3 个尾随空格; new_str 用 LF。
        const string oldStr = "alpha = 1\nbeta = 2   ";
        const string newStr = "alpha = 9\nbeta = 3";
        runModify("{\"path\":" + jsonString(rel) +
                  ",\"old_str\":" + jsonString(oldStr) +
                  ",\"new_str\":" + jsonString(newStr) + "}");
        check(m_modifyRes.ok, "LF old_str 能匹配 CRLF+BOM 文件并修改成功");

        const string out = readFile(rel);
        check(out.rfind(bom, 0) == 0, "写回后 UTF-8 BOM 保留");
        check(out.find("\r\n") != string::npos && out.find("\n") == out.find("\r\n") + 1,
              "写回后换行仍是 CRLF, 没被模型写的 LF 改掉");
        check(contains(out, "alpha = 9\r\nbeta = 3\r\n"), "替换内容按原文件风格写成 CRLF");
        check(out.find("beta = 2") == string::npos, "旧内容确实被替换了");
    }

    // read_file 的 max_bytes 是**字节**预算, 且截断不能切出半个汉字(否则模型看到 U+FFFD 乱码)。
    // 构造: 单行 1000 个"中"(3000 字节)。预算 500 字节 ⇒ 500 不是 3 的倍数,
    // 直接 substr(0,500) 会留半个字; 正确结果是 166 个字(498 字节)。
    void testReadFileByteBudget()
    {
        printf("read_file: max_bytes 字节预算 + 不切半个汉字\n");
        string line;
        for (int i = 0; i < 1000; i++)
            line += "\xE4\xB8\xAD";
        makeFile("src/zh_line.txt", line + "\n");

        runRead("{\"path\":\"src/zh_line.txt\",\"max_bytes\":500}");
        check(m_readRes.ok, "read_file 按 max_bytes 读取成功");
        check(isValidUtf8(m_readRes.text), "回包整体是合法 UTF-8(没切碎多字节字符)");
        // 正文行(第 1 行)必须是完整的"中"字重复: 长度能被 3 整除
        const size_t at = m_readRes.text.find("\xE4\xB8\xAD");
        check(at != string::npos, "正文里能读到中文");
        if (at != string::npos)
        {
            size_t end = m_readRes.text.find('\n', at);
            const size_t bytes = end == string::npos ? 0 : end - at;
            check(bytes > 0 && bytes % 3 == 0, "被截断的那一行仍是整字(字节数是 3 的倍数)");
            check(bytes <= 500, "正文不超过 max_bytes 字节预算");
        }
        // 截断提示里应指向新参数名
        check(contains(m_readRes.text, "max_bytes"), "截断提示指向 max_bytes");

        // 工具 schema 里的参数名也得是新名字(模型看的是这个)
        bool hasMaxBytes = false;
        for (const auto &p : m_read.toolDefine().parameters)
            if (p.name == "max_bytes")
                hasMaxBytes = true;
        check(hasMaxBytes, "read_file 的 schema 里参数名是 max_bytes");
    }

    // ---- 文本/二进制判定与"跳过"统计 ----

    // isTextFile 只采样前 16KB 判 UTF-8 合法性, 而采样边界**可能正好切在一个多字节字符中间** ——
    // 那时不能把文件判成二进制(否则 read_file / modify_file / search_* 都会拒绝一份正常源码)。
    // 构造: 纯"中"(3 字节/字) 8000 字 = 24000 字节 ⇒ 第 16384 字节正落在某个"中"的中间。
    void testTextClassifyEdges()
    {
        printf("isTextFile: UTF-8 采样边界\n");
        string cjk;
        for (int i = 0; i < 8000; i++)
            cjk += "\xE4\xB8\xAD";                 // "中" 的 UTF-8 三字节
        const string rel = "src/zh_big.txt";
        makeFile(rel, cjk + "\nNEEDLE_ZH\n");

        check(isTextFile(m_ws + "/" + rel),
              "16384 采样边界切在多字节字符中间时仍判为文本(不是二进制)");

        runContext("{\"pattern\":\"NEEDLE_ZH\",\"path\":\"" + rel + "\"}");
        check(m_contextRes.ok && contains(m_contextRes.text, "NEEDLE_ZH"),
              "边界切在中文中间的文件也能被 search_context 搜到");
    }

    // "另有 N 个文件被跳过"是给模型看的**信号**(漏了哪些), 所以只该统计"本来要搜、但没搜成"的文件;
    // 被 file_filter 排除掉的(模型自己指定的过滤)不该算进来, 否则回包会谎报漏搜。
    void testSkippedCountOnlyCountsScanned()
    {
        printf("search_context: 跳过统计只算本要搜的文件\n");
        makeFile("src/huge.dat", string(3 * 1024 * 1024, 'x'));   // 3MB, 超过 2MB 单文件上限

        runContext("{\"pattern\":\"NEEDLE_A\",\"path\":\"src\",\"file_filters\":[\"*.ts\"]}");
        check(m_contextRes.ok && contains(m_contextRes.text, "src/a.ts:1:"), "过滤 *.ts 后仍能搜到");
        check(m_contextRes.text.find("被跳过") == string::npos,
              "被 file_filter 排除的大文件不该算进\"跳过\"统计(不然模型以为漏搜了相关文件)");
    }

    // ---- bash 风格路径翻译(纯函数) ----
    // 模型在终端里用 pwd/ls 看到的是 MSYS 路径(`/c/...`、`/tmp/...`、`/usr/...`); 文件工具与
    // 权限判定**共用配置层这一份**实现(见 JZVirtualTerminalConfig.h 里的挂载表)。不翻的后果:
    // Windows 下把 `/c/tmp/x` 当绝对路径直接拼到盘符后面 ⇒ 拼出的路径恒"文件不存在", 模型据此认定
    // "我的构建没产出"(其实 build/main.js 就在), 反复重跑烧到轮次上限。
    void testBashPathTranslate()
    {
        printf("路径: bash 风格 -> Windows\n");
        const vector<string> temps = {"C:/TempForTest"};
#ifdef _WIN32
        check(codeBashPathToWindows("/c/tmp/x/main.js") == "C:/tmp/x/main.js", "/c/... -> C:/...");
        check(codeBashPathToWindows("/d/work") == "D:/work", "/d/work -> D:/work");
        // 与 Git Bash(MSYS2) 对齐: 没有 /cygdrive 挂载点, 不翻(原样返回 → 后续判存在会失败)
        check(codeBashPathToWindows("/cygdrive/e/a/b") == "/cygdrive/e/a/b",
              "/cygdrive/... 不翻(与 Git Bash 一致)");
        check(codeBashPathToWindows("/c") == "C:/", "裸 /c -> C:/(Git Bash 里就是 C:\\ 根)");
        check(codeBashPathToWindows("/tmp/foo.log", temps) == "C:/TempForTest/foo.log",
              "/tmp/... -> 系统临时目录(与 bash 里 cygpath -w /tmp 一致)");
        check(codeBashPathToWindows("/tmp", temps) == "C:/TempForTest", "/tmp 本身也翻");

        const string bin = codeBashPathToWindows("/bin/ls.exe");
        check(bin == "/bin/ls.exe" || bin.find("/usr/bin/") != string::npos,
              "/bin/... -> <GitRoot>/usr/bin/...(软链; 本机没装 Git 则原样)");
        check(bin.rfind("B:", 0) != 0 && bin.rfind("b:", 0) != 0,
              "首段多字符(/bin)不会被误当成盘符 B:");
        const string etc = codeBashPathToWindows("/etc/profile");
        check(etc == "/etc/profile" || etc.find("/etc/") != string::npos, "/etc/... -> <GitRoot>/etc/...");

        const string tilde = codeBashPathToWindows("~/a.ts");
        check(tilde == "~/a.ts" || tilde.find(':') == 1, "~/... 按 %USERPROFILE% 展开(没设变量时原样)");

        check(codeBashPathToWindows("/dev/null") == "/dev/null",
              "/dev/null 是虚拟设备(硬盘上没有): 不翻, 由报错提示兜");
        check(codeBashPathToWindows("/proc/self/status") == "/proc/self/status", "/proc/* 伪文件系统: 不翻");

        // 原生程序 argv 的 MSYS 转换(与上面的"路径"口径不同): 实测 Git Bash 后对齐。
        // 任务 t1797486872335-1 里 `tasklist //FI ...` 失败就是这里少了 // -> /。
        const string gitUsr = codeBashPathToWindows("/usr");
        const string gitRoot = (gitUsr.size() > 4 && gitUsr.compare(gitUsr.size() - 4, 4, "/usr") == 0)
                                   ? gitUsr.substr(0, gitUsr.size() - 4) : string();
        check(codeBashArgToWindows("//FI") == "/FI", "argv //FI -> /FI(传给原生程序的转义开关)");
        check(codeBashArgToWindows("/FI") == (gitRoot.empty() ? "/FI" : gitRoot + "/FI"),
              "argv /FI -> <GitRoot>/FI(Git Bash 实测)");
        check(codeBashArgToWindows("///FI") == "//FI", "argv ///FI -> //FI(UNC 保留)");
        check(codeBashArgToWindows("/foo/bar") == (gitRoot.empty() ? "/foo/bar" : gitRoot + "/foo/bar"),
              "argv 普通根路径 -> <GitRoot>/...");
        check(codeBashArgToWindows("/c/x") == "C:/x", "argv /c/x -> C:/x");
        check(codeBashArgToWindows("//c/x") == "//c/x", "argv //c/x 是 UNC, 原样");
        check(codeBashArgToWindows("/c:/x") == "c:/x", "argv 盘符路径转义");
        check(codeBashArgToWindows("/dev/null") == "nul", "argv /dev/null -> nul");
        const auto &argvTemps = zoneTempDirs();
        if (!argvTemps.empty())
            check(codeBashArgToWindows("/tmp/x") == argvTemps.front() + "/x",
                  "argv /tmp/x -> 系统临时目录(与 Git Bash 一致)");
        const string procSelf = codeBashArgToWindows("/proc/self/status");
        check(procSelf.find("/proc/") == 0 && procSelf.size() > string("/proc/").size() &&
                  procSelf.compare(procSelf.size() - 7, 7, "/status") == 0,
              "argv /proc/self/status -> /proc/<pid>/status(PID 进程相关,只验形状)");
        check(codeBashArgToWindows("C:/x") == "C:/x", "argv Windows 盘符路径原样");
        check(codeBashArgToWindows("http://host/a") == "http://host/a", "argv URL 原样");
        check(codeBashArgToWindows("std::string") == "std::string", "argv 含 :: 的 C++ 符号原样(不误判成路径表)");
        check(codeBashArgToWindows("a::b") == "a::b", "argv a::b 原样");
        check(codeBashArgToWindows("operator<<(JZDataStream &s, const std::string") ==
                  "operator<<(JZDataStream &s, const std::string",
              "argv 含 :: 的 grep pattern 原样(不误判成路径表)");
        check(codeBashArgToWindows("a/b") == "a/b", "argv 相对路径原样");
        check(codeBashArgToWindows("//server/share") == "//server/share", "argv UNC 原样");
        check(codeBashArgToWindows("--out=/foo") ==
                  (gitRoot.empty() ? "--out=/foo" : "--out=" + gitRoot + "/foo"),
              "argv --out=/foo 只转右值");
        check(codeBashArgToWindows("-I/foo") ==
                  (gitRoot.empty() ? "-I/foo" : "-I" + gitRoot + "/foo"),
              "argv -I/foo 转 -X 后的路径");
        if (!gitRoot.empty())
        {
            string winRoot = gitRoot;
            for (char &ch : winRoot)
                if (ch == '/')
                    ch = '\\';
            const string want = winRoot + "\\usr\\bin;" + winRoot + "\\usr\\bin";
            check(codeBashArgToWindows("/usr/bin:/bin") == want,
                  "argv POSIX 路径表转成分号分隔 Windows 路径表");
        }
#else
        check(codeBashPathToWindows("/c/tmp/x") == "/c/tmp/x", "非 Windows 平台原样返回");
        check(codeBashArgToWindows("//FI") == "//FI", "非 Windows 平台 argv 原样返回");
#endif
        check(codeBashPathToWindows("src/a.ts") == "src/a.ts", "相对路径原样返回");
        check(codeBashPathToWindows("C:/x") == "C:/x", "已是 Windows 盘符路径: 原样返回");
        check(codeLooksLikeBashPath("/tmp/x"), "/tmp/x 判为 bash 风格(报错时据此给提示)");
        check(!codeLooksLikeBashPath("C:/tmp/x"), "C:/tmp/x 不是 bash 风格");
        check(!codeLooksLikeBashPath("src/a.ts"), "相对路径不是 bash 风格");
    }

    // ---- 终端路径审核: 相对 ".." 必须按 cwd 判, 不能只看输入串 ----
    // 回归(2026-12-21): `cd /.../workspace/de_en_test && ... && cd ..` 被误判成
    // "路径越界，不能超出所在分区的根", 命令根本没交给 shell 执行。
    void testZoneResolveRelativeParent()
    {
        printf("\n--- zoneResolvePath: 相对 .. 按 cwd 解析 ---\n");

        JZVirtualTerminalConfig cfg;
        cfg.zone.workspace = m_ws;

        string fsRoot = "/";
        if (m_ws.size() >= 2 && m_ws[1] == ':')
            fsRoot = m_ws.substr(0, 2) + "/";

        const string cwd = codeNormalizePath(m_ws + "/de_en_test");
        const string parent = codeNormalizePath(m_ws);

        string abs, err;
        Zone zone = Zone::Outside;
        check(zoneResolvePath(cfg.zone, cwd, "..", abs, zone, err, true) &&
              abs == parent && zone == Zone::Workspace,
              "深目录 cd .. 回到工作区: 不误判越界");
        check(zoneResolvePath(cfg.zone, cwd, "../other.txt", abs, zone, err, true) &&
              abs == codeNormalizePath(parent + "/other.txt"),
              "相对 ../name 按 cwd 拼出正确绝对路径");

        // 越过工作区但没越过分区根: 解析成功, 区外只读由 zoneCheckAccess 继续判
        check(zoneResolvePath(cfg.zone, cwd, "../../outside.txt", abs, zone, err, true) &&
              abs == codeNormalizePath(codeNormalizePath(parent + "/..") + "/outside.txt"),
              "越过工作区但没越过分区根: 不在解析阶段拒绝");

        err.clear();
        check(!zoneResolvePath(cfg.zone, fsRoot, "..", abs, zone, err, true) &&
              contains(err, "路径越界"),
              "分区根再 .. 仍拒绝(不静默夹住)");
        err.clear();
        check(!zoneResolvePath(cfg.zone, fsRoot, "../../x", abs, zone, err, true) &&
              contains(err, "路径越界"),
              "绝对路径冲出分区根也拒绝");
        check(zoneResolvePath(cfg.zone, fsRoot, "..", abs, zone, err, false) && abs == fsRoot,
              "strict=false 不检查越界(宽松档)");
    }

    // ---- 安全底线: `cd /c/... && rm -rf <工作区内相对路径>` 不误判区外(2026-12-28) ----
    // 回归: cd 用 bash 风格路径时 base 是 "/c/..." 形式, 若 isWithinWorkspace 只走
    // codeNormalizePath, 与 Windows 盘符工作区根 "C:/..." 前缀比对必然失败, 误拒区外。
    void testCheckCriticalFloorBashCd()
    {
        printf("\n--- checkCriticalFloor: cd /c/... 后 rm 相对路径按工作区判 ---\n");

        JZVirtualTerminalConfig cfg;
        cfg.zone.workspace = m_ws;
        JZShellPolicy policy;
        policy.setConfig(cfg);

        // 复现 JZVirtualTerminal 的 cd: zoneResolvePath 返回的 absPath(未翻盘符的 bash 路径)
        // 作为后续命令的判定基准 base
        string bashWs = m_ws;
#ifdef WIN32
        if (bashWs.size() >= 2 && bashWs[1] == ':')
        {
            char d = bashWs[0];
            if (d >= 'A' && d <= 'Z')
                d = (char)(d - 'A' + 'a');
            bashWs = "/" + string(1, d) + bashWs.substr(2);
        }
#endif
        string base, err;
        Zone zone = Zone::Outside;
        check(zoneResolvePath(cfg.zone, m_ws, bashWs, base, zone, err, true) &&
              zone == Zone::Workspace && base == bashWs,
              "cd /c/... 解析成功, base 保留 bash 风格路径");

        auto rm = [](const string &arg) {
            jzsh::AuditCommand c;
            c.argv = {"rm", "-rf", arg};
            return c;
        };

        JZShellPolicy::Verdict v1 = policy.checkCriticalFloor(rm("tmp_jzcli_demo"), base);
        check(v1.allowed(), "cd /c/... 后 rm -rf tmp_jzcli_demo 不误判区外");

        JZShellPolicy::Verdict v2 = policy.checkCriticalFloor(rm(bashWs + "/tmp_jzcli_demo"), base);
        check(v2.allowed(), "cd /c/... 后 rm -rf /c/.../tmp_jzcli_demo 不误判区外");

        const string outside = codeNormalizePath(m_ws + "/../outside_probe");
        JZShellPolicy::Verdict v3 = policy.checkCriticalFloor(rm(outside), base);
        check(!v3.allowed() && contains(v3.detail, "禁止删除工作区外的文件"),
              "工作区外 rm 仍被安全底线拒绝");

        JZShellPolicy::Verdict v4 = policy.checkCriticalFloor(rm("/"), base);
        check(!v4.allowed() && contains(v4.detail, "禁止删除根目录"),
              "rm -rf / 仍被安全底线拒绝");
    }

    // ---- web_search / web_fetch: 同一工具被**并行调用** ----
    // 回归(2026-10-15 aime25 实测三连撞): 这两个工具以前把"本轮状态"放成员变量里
    // (web_search 还会 close 掉"上一次"在途请求, web_fetch 同样)。模型一轮里同时发两个查询时
    // 互相踩 ⇒ 前一个调用的结果**永远不回** ⇒ agent 侧 m_pendingTools 永久非空 ⇒ llmLoop 的
    // 门卫永久挡住 ⇒ 整轮静默停住(日志不涨、CPU≈0、无任何报错)。现在每次调用一份 ctx,
    // 两个结果都必须回来, 且取消其中一个不能连坐另一个。
    struct Collector
    {
        std::map<string, LastResult> got;
        size_t want = 0;
        JZEventLoop *loop = nullptr;

        void onResult(const ToolCallResult &r)
        {
            LastResult lr;
            lr.count++;
            lr.ok = r.isOk;
            lr.text = r.result;
            got[r.id] = lr;
            if (loop && got.size() >= want)
                loop->quit();
        }
    };

    void testWebToolsParallel()
    {
        printf("\n--- web_search / web_fetch 并行调用(同一工具) ---\n");

        const int port = 18777;
        JZHttpServer server;
        SlowRssHandler rss;
        SlowPageHandler page;
        server.addRoute("/search", &rss);
        server.addRoute("/page", &page);
        if (!server.listen("127.0.0.1", port))
        {
            check(false, "本地 HTTP 服务起不来(端口被占?)");
            return;
        }

        JZNetworkAccessManager net;
        const string base = "http://127.0.0.1:" + std::to_string(port);

        // ---------- ① 两个 web_search 同时发 ----------
        {
            JZWebSearchTool tool;
            tool.setNetworkAccessManager(&net);
            tool.setSearchUrlTemplate(base + "/search?q={q}");

            JZEventLoop loop;
            Collector col;
            col.want = 2;
            col.loop = &loop;
            connect(&tool.sigResult, [&col](const ToolCallResult &r) { col.onResult(r); });
            JZTimer guard;
            guard.setSingleShot(true);
            connect(&guard.sigTimeout, [&loop]() { loop.quit(); });
            guard.start(8000);

            ToolCall s1 = makeCall("{\"query\":\"alpha\"}");
            s1.id = "s1";
            ToolCall s2 = makeCall("{\"query\":\"beta\"}");
            s2.id = "s2";
            tool.call(s1);
            tool.call(s2);        // ⚠ 关键: 第二个在第一个还没回来时发出
            if (col.got.size() < 2)
                loop.exec();

            check(col.got.size() == 2, "并行两个 web_search: 两个结果都回来了(旧实现会丢前一个)");
            if (col.got.count("s1"))
                check(contains(col.got["s1"].text, "alpha-TITLE"), "s1 回的是自己那次查询的内容");
            if (col.got.count("s2"))
                check(contains(col.got["s2"].text, "beta-TITLE"), "s2 回的是自己那次查询的内容");
        }

        // ---------- ② 取消其中一个, 不能连坐另一个 ----------
        {
            JZWebSearchTool tool;
            tool.setNetworkAccessManager(&net);
            tool.setSearchUrlTemplate(base + "/search?q={q}");

            JZEventLoop loop;
            Collector col;
            col.want = 1;
            col.loop = &loop;
            connect(&tool.sigResult, [&col](const ToolCallResult &r) { col.onResult(r); });
            JZTimer guard;
            guard.setSingleShot(true);
            connect(&guard.sigTimeout, [&loop]() { loop.quit(); });
            guard.start(8000);

            ToolCall s3 = makeCall("{\"query\":\"gone\"}");
            s3.id = "s3";
            ToolCall s4 = makeCall("{\"query\":\"kept\"}");
            s4.id = "s4";
            tool.call(s3);
            tool.call(s4);
            tool.cancel("s3");       // 只停 s3
            if (col.got.size() < 1)
                loop.exec();

            check(col.got.count("s4") && !col.got.count("s3"),
                  "取消 s3 不连坐: s4 照常回结果, s3 不再回");
        }

        // ---------- ③ 两个 web_fetch 同时抓 ----------
        {
            JZWebFetchTool tool;
            tool.setNetworkAccessManager(&net);

            JZEventLoop loop;
            Collector col;
            col.want = 2;
            col.loop = &loop;
            connect(&tool.sigResult, [&col](const ToolCallResult &r) { col.onResult(r); });
            JZTimer guard;
            guard.setSingleShot(true);
            connect(&guard.sigTimeout, [&loop]() { loop.quit(); });
            guard.start(8000);

            ToolCall f1 = makeCall("{\"url\":\"" + base + "/page?tag=one\"}");
            f1.id = "f1";
            ToolCall f2 = makeCall("{\"url\":\"" + base + "/page?tag=two\"}");
            f2.id = "f2";
            tool.call(f1);
            tool.call(f2);
            if (col.got.size() < 2)
                loop.exec();

            check(col.got.size() == 2, "并行两个 web_fetch: 两个结果都回来了(旧实现会丢前一个)");
            if (col.got.count("f1"))
                check(contains(col.got["f1"].text, "PAGE-one"), "f1 抓的是自己那条链接");
            if (col.got.count("f2"))
                check(contains(col.got["f2"].text, "PAGE-two"), "f2 抓的是自己那条链接");
        }

        server.close();
    }

    void testWebSearchDeepSeek()
    {
        printf("\n--- web_search DeepSeek 后端(POST JSON + Bearer) ---\n");
        const int port = 18778;
        JZHttpServer server;
        DeepSeekSearchHandler ds;
        server.addRoute("/v1/tools/search", &ds);
        if (!server.listen("127.0.0.1", port))
        {
            check(false, "本地 DeepSeek 模拟服务起不来(端口被占?)");
            return;
        }

        JZNetworkAccessManager net;
        JZWebSearchTool tool;
        tool.setDeepSeekBackend("http://127.0.0.1:" + to_string(port) + "/v1/tools/search",
                                "test-bearer-key");
        tool.setNetworkAccessManager(&net);

        JZEventLoop loop;
        Collector col;
        col.want = 1;
        col.loop = &loop;
        connect(&tool.sigResult, [&col](const ToolCallResult &r) { col.onResult(r); });
        JZTimer guard;
        guard.setSingleShot(true);
        connect(&guard.sigTimeout, [&loop]() { loop.quit(); });
        guard.start(8000);

        ToolCall call = makeCall("{\"query\":\"DeepSeek 搜索\",\"num_results\":7}");
        call.id = "ds1";
        tool.call(call);
        if (col.got.size() < 1)
            loop.exec();

        check(ds.hits == 1, "发出 1 次 POST 请求");
        check(ds.auth == "Bearer test-bearer-key", "Authorization 为 Bearer");
        check(contains(ds.contentType, "application/json"), "Content-Type 为 application/json");
        check(ds.body.isObject() && ds.body["type"].asString() == "text" &&
              ds.body["query"].asString() == "DeepSeek 搜索" &&
              ds.body["count"].asInt() == 7 && ds.body["need_content"].asBool() == false,
              "POST body 含 type/query/count/need_content");
        check(col.got.count("ds1") && col.got["ds1"].ok &&
              contains(col.got["ds1"].text, "DS-TITLE") &&
              contains(col.got["ds1"].text, "DS-SUMMARY") &&
              !contains(col.got["ds1"].text, "DS-SNIPPET"),
              "解析 DeepSeek results[] 并优先展示 summary");
        server.close();
    }

    void testWebSearchFailover()
    {
        printf("\n--- web_search 多源按序回退(前失败 -> 后 DeepSeek) ---\n");
        const int port = 18779;
        JZHttpServer server;
        class FailHandler : public JZHttpHandler
        {
        public:
            int hits = 0;
            void handle(JZHttpServerClient *client, const JZHttpRequest &) override
            {
                hits++;
                const string body = "{\"error\":\"upstream down\"}";
                const string resp = "HTTP/1.1 500 Internal Server Error\r\nContent-Type: application/json\r\n"
                                    "Content-Length: " + to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                client->response(JZByteArray(resp.data(), (int)resp.size()));
            }
        } fail;
        DeepSeekSearchHandler ds;
        server.addRoute("/fail", &fail);
        server.addRoute("/v1/tools/search", &ds);
        if (!server.listen("127.0.0.1", port))
        {
            check(false, "本地回退模拟服务起不来(端口被占?)");
            return;
        }

        JZNetworkAccessManager net;
        JZWebSearchTool tool;
        const string base = "http://127.0.0.1:" + to_string(port);
        Json::Value c1(Json::objectValue);
        c1["type"] = "selfhosted";
        c1["url"] = base + "/fail?q={q}";
        Json::Value c2(Json::objectValue);
        c2["type"] = "deepseek";
        c2["url"] = base + "/v1/tools/search";
        c2["token"] = "fallback-key";
        vector<Json::Value> configs = { c1, c2 };
        tool.setConfigs(configs);
        tool.setNetworkAccessManager(&net);

        JZEventLoop loop;
        Collector col;
        col.want = 1;
        col.loop = &loop;
        connect(&tool.sigResult, [&col](const ToolCallResult &r) { col.onResult(r); });
        JZTimer guard;
        guard.setSingleShot(true);
        connect(&guard.sigTimeout, [&loop]() { loop.quit(); });
        guard.start(8000);

        ToolCall call = makeCall("{\"query\":\"回退测试\"}");
        call.id = "fo1";
        tool.call(call);
        if (col.got.size() < 1)
            loop.exec();

        check(fail.hits == 1, "先按序请求第一个源");
        check(ds.hits == 1 && ds.auth == "Bearer fallback-key", "第一个源失败后回退到 DeepSeek");
        check(col.got.count("fo1") && col.got["fo1"].ok &&
              contains(col.got["fo1"].text, "DS-TITLE"),
              "回退到第二个源后正常返回结果");
        server.close();
    }

    void testWebSearchStrategies()
    {
        printf("\n--- web_search 后端策略(各自解析配置 / bing / baidu) ---\n");
        string err;

        // 工厂: 4 种类型都认, type 必填(空/未知返回空)
        check(makeSearchStrategy("selfhosted") && makeSearchStrategy("deepseek") &&
              makeSearchStrategy("bing") && makeSearchStrategy("baidu"),
              "工厂识别 selfhosted/deepseek/bing/baidu");
        check(!makeSearchStrategy("") && !makeSearchStrategy("get") &&
              !makeSearchStrategy("unknown_backend"),
              "空 type / 旧 get / 未知后端均返回空(type 必填)");

        // deepseek: 自己解析 token + 默认端点, 构造 POST JSON
        auto ds = makeSearchStrategy("deepseek");
        Json::Value dsCfg(Json::objectValue);
        dsCfg["token"] = "my-key";
        check(ds->parseConfig(dsCfg, err), "deepseek 只配 token 即可(默认端点)");
        auto dsReq = ds->buildRequest("测试 关键词", 7);
        check(dsReq.method == "POST" && contains(dsReq.url, "api.deepseek.com/v1/tools/search") &&
              dsReq.headers["Authorization"] == "Bearer my-key", "deepseek 构造 POST + Bearer");
        Json::Value dsBody;
        Json::Reader().parse(str_fromUtf8(dsReq.body), dsBody);
        check(dsBody["query"].asString() == "测试 关键词" && dsBody["count"].asInt() == 7 &&
              dsBody["need_content"].asBool() == false, "deepseek body 含 query/count/need_content");
        vector<string> out;
        check(ds->parseResponse("{\"type\":\"text\",\"results\":[{\"title\":\"T\",\"url\":\"https://e.com\","
                                "\"snippet\":\"SNIP\",\"summary\":\"SUM\",\"content\":\"\",\"authority\":3}]}",
                                5, out, err) &&
              out.size() == 1 && contains(out[0], "SUM") && !contains(out[0], "SNIP"),
              "deepseek 优先取 summary");

        // bing: 默认 RSS URL, 影子结果识别(item < 5 判失败)
        auto bing = makeSearchStrategy("bing");
        Json::Value bingCfg(Json::objectValue);
        check(bing->parseConfig(bingCfg, err), "bing 空配置即可(自带默认 RSS URL)");
        auto bingReq = bing->buildRequest("天气", 5);
        check(bingReq.method == "GET" && contains(bingReq.url, "format=rss") &&
              contains(bingReq.url, "setlang=zh-CN") && contains(bingReq.headers["User-Agent"], "Chrome"),
              "bing 构造 GET RSS + 浏览器头");
        string rssHead = "<rss><channel>";
        string rssItem = "<item><title>T</title><link>https://e.com</link><description>D</description></item>";
        string rssTail = "</channel></rss>";
        string rss3 = rssHead + rssItem + rssItem + rssItem + rssTail;
        string rss10;
        for (int i = 0; i < 10; ++i) rss10 += rssItem;
        check(!bing->parseResponse(rss3, 5, out, err) && contains(err, "影子"),
              "bing item<5 判降级失败(触发回退)");
        check(bing->parseResponse(rssHead + rss10 + rssTail, 5, out, err) && out.size() == 10,
              "bing 正常 10 条解析成功");

        // baidu: 默认 URL, 验证码识别 + HTML 结果解析
        auto baidu = makeSearchStrategy("baidu");
        Json::Value baiduCfg(Json::objectValue);
        check(baidu->parseConfig(baiduCfg, err), "baidu 空配置即可(自带默认 URL)");
        auto baiduReq = baidu->buildRequest("test", 5);
        check(baiduReq.method == "GET" && contains(baiduReq.url, "www.baidu.com/s?wd="),
              "baidu 构造 GET 结果页");
        check(!baidu->parseResponse("<html><script>location='https://wappass.baidu.com/captcha'</script></html>",
                                    5, out, err) && contains(err, "验证码"),
              "baidu 识别验证码页判失败");
        string html = "<div class='result'><h3 class='t'><a href='https://e.com/a'>B-TITLE</a></h3>"
                      "<div class='c-abstract'>B-DESC</div></div>";
        check(baidu->parseResponse(html, 5, out, err) && out.size() == 1 &&
              contains(out[0], "B-TITLE") && contains(out[0], "B-DESC"),
              "baidu 解析 HTML 标题/链接/摘要");
    }

    // web_search 按时间恢复的额度限流: 初始 N 次, 每 recoverMs 恢复 1 次; 提示/描述不报次数。
    void testWebSearchQuota()
    {
        printf("\n--- web_search 按时间恢复的额度限流 ---\n");
        const int port = 18780;
        JZHttpServer server;
        CountingSearchHandler handler;
        server.addRoute("/search", &handler);
        if (!server.listen("127.0.0.1", port))
        {
            check(false, "本地额度模拟服务起不来(端口被占?)");
            return;
        }

        JZNetworkAccessManager net;
        const string url = "http://127.0.0.1:" + std::to_string(port) + "/search?q={q}";

        // 容量 2, 每 200ms 恢复 1 次(测试用短间隔)
        JZWebSearchTool tool(2, 200);
        tool.setSearchUrlTemplate(url);
        tool.setNetworkAccessManager(&net);

        check(tool.maxUses() == 2, "maxUses 即初始容量, 由构造函数传入");
        check(!contains(tool.toolDefine().description, "最多搜") &&
              !contains(tool.toolDefine().description, "次"),
              "工具描述不写额度/剩余次数");

        // 不限流(<=0): 描述里同样不写额度句
        {
            JZWebSearchTool unlimited(0);
            check(!contains(unlimited.toolDefine().description, "最多搜"),
                  "maxUses<=0 时描述里不写额度");
        }

        JZEventLoop loop;
        Collector col;
        col.want = 3;      // 前 2 次成功 + 第 3 次被拒 = 3 个回包
        col.loop = &loop;
        connect(&tool.sigResult, [&col](const ToolCallResult &r) { col.onResult(r); });
        JZTimer guard;
        guard.setSingleShot(true);
        connect(&guard.sigTimeout, [&loop]() { loop.quit(); });
        guard.start(8000);

        ToolCall a = makeCall("{\"query\":\"one\"}");
        a.id = "q1";
        ToolCall b = makeCall("{\"query\":\"two\"}");
        b.id = "q2";
        ToolCall c = makeCall("{\"query\":\"three\"}");
        c.id = "q3";
        tool.call(a);
        tool.call(b);
        tool.call(c);      // 超出额度: 应立刻回错误, 不发请求
        if (col.got.size() < 3)
            loop.exec();

        check(handler.hits == 2, "第 3 次调用被拒, 没有多发请求(只发了 2 次)");
        check(col.got.count("q1") && col.got["q1"].ok && contains(col.got["q1"].text, "Q-TITLE"),
              "额度内第 1 次正常返回");
        check(col.got.count("q2") && col.got["q2"].ok && contains(col.got["q2"].text, "Q-TITLE"),
              "额度内第 2 次正常返回");
        check(col.got.count("q3") && !col.got["q3"].ok &&
              contains(col.got["q3"].text, "请约") &&
              !contains(col.got["q3"].text, "已搜") && !contains(col.got["q3"].text, "2/2"),
              "用尽时只给等待秒数, 不报已用/剩余次数");

        // 按时间恢复: 等过恢复间隔后同一个工具对象又能搜(不靠任务复位)
        JZThread::msleep(250);
        {
            JZEventLoop loop2;
            Collector col2;
            col2.want = 1;
            col2.loop = &loop2;
            connect(&tool.sigResult, [&col2](const ToolCallResult &r) { col2.onResult(r); });
            JZTimer guard2;
            guard2.setSingleShot(true);
            connect(&guard2.sigTimeout, [&loop2]() { loop2.quit(); });
            guard2.start(8000);

            ToolCall d = makeCall("{\"query\":\"four\"}");
            d.id = "q4";
            tool.call(d);
            if (col2.got.size() < 1)
                loop2.exec();
            check(handler.hits == 3 && col2.got.count("q4") && col2.got["q4"].ok,
                  "按时间恢复 1 次额度后, 下一次请求正常发出");
        }

        // 令牌桶本身: 初始满额度, 用尽按时间恢复且不超过容量
        {
            JZWebSearchQuota quota(2, 200);
            int retry = 0;
            check(quota.available() == 2 && quota.tryTake(retry) && quota.tryTake(retry) &&
                  !quota.tryTake(retry) && retry >= 1,
                  "桶初始满额度, 用尽后返回等待秒数");
            JZThread::msleep(250);
            check(quota.available() == 1 && quota.tryTake(retry) && !quota.tryTake(retry),
                  "桶按时间恢复 1 次, 不会超过容量");
        }

        server.close();
    }

    string m_ws;
    TestHost m_host;
    JZSearchFileTool m_file;
    JZSearchContextTool m_context;
    JZReadFileTool m_read;
    JZModifyFileTool m_modify;
    LastResult m_fileRes;
    LastResult m_contextRes;
    LastResult m_readRes;
    LastResult m_modifyRes;
};

int test_code_tools(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    CodeToolTest test;
    return test.run();
}
