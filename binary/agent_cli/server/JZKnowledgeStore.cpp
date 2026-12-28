#include "JZKnowledgeStore.h"

#include "JZDir.h"
#include "JZDateTime.h"
#include "JZDebug.h"
#include "JZSqlDatabase.h"
#include "JZStd.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

using namespace std;

namespace {

const char *kKbSchema =
    "CREATE TABLE IF NOT EXISTS kb_doc ("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,"
    " kind TEXT NOT NULL DEFAULT 'text',"
    " title TEXT NOT NULL DEFAULT '',"
    " source TEXT NOT NULL DEFAULT '',"
    " url TEXT NOT NULL DEFAULT '',"
    " body TEXT NOT NULL DEFAULT '',"
    " chars INTEGER NOT NULL DEFAULT 0,"
    " created_at INTEGER NOT NULL DEFAULT 0,"
    " updated_at INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE TABLE IF NOT EXISTS kb_chunk ("
    " doc_id INTEGER NOT NULL,"
    " seq INTEGER NOT NULL,"
    " title TEXT NOT NULL DEFAULT '',"
    " text TEXT NOT NULL DEFAULT '',"
    " chars INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY (doc_id, seq)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_kb_doc_kind ON kb_doc(kind);"
    // 检索是全表扫块, 这里给"按 doc 取块 / 按 seq 排序"兜一条(删文档时也走它)
    "CREATE INDEX IF NOT EXISTS idx_kb_chunk_doc ON kb_chunk(doc_id, seq);";

// 一行是不是 markdown 标题(用于给块起个"这一块在讲什么"的标题; 不是就必须有)
bool markdownHeading(const string &line, string &title)
{
    size_t i = 0;
    while (i < line.size() && line[i] == ' ')
        ++i;
    if (i >= line.size() || line[i] != '#')
        return false;
    size_t j = i;
    while (j < line.size() && line[j] == '#')
        ++j;
    if (j - i > 6)
        return false;
    if (j < line.size() && line[j] != ' ' && line[j] != '\t')
        return false;
    string t = str_trimmed(line.substr(j));
    if (t.empty())
        return false;
    title = t;
    return true;
}

// 按 UTF-8 字符边界取"前 n 字节": 不切出半个多字节字符
string headUtf8(const string &s, size_t n)
{
    if (s.size() <= n)
        return s;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80)
        --n;
    return s.substr(0, n);
}

// 把正文切成块: 按换行聚段, 攒到 maxBytes 为止; 单个超长段落硬切。
// chunkTitle = 当前所处的最近一条 markdown 标题(没标题就是空, 由调用方回落到文档标题)。
void splitChunks(const string &body, int maxBytes,
                 vector<pair<string, string> > &out)   // (title, text)
{
    out.clear();
    if (maxBytes <= 0)
        maxBytes = JZKnowledgeStore::kChunkBytes;

    string curTitle;
    string cur;
    auto flush = [&]() {
        string t = str_trimmed(cur);
        if (!t.empty())
            out.push_back(make_pair(curTitle, t));
        cur.clear();
    };

    size_t pos = 0;
    while (pos <= body.size())
    {
        size_t nl = body.find('\n', pos);
        string line = (nl == string::npos) ? body.substr(pos) : body.substr(pos, nl - pos);
        pos = (nl == string::npos) ? body.size() + 1 : nl + 1;
        if (!line.empty() && line[line.size() - 1] == '\r')
            line.erase(line.size() - 1);

        string heading;
        if (markdownHeading(line, heading))
        {
            // 换标题 = 换话题: 先把上一块收掉, 新块起头带上这个标题
            flush();
            curTitle = heading;
            cur += line;
            cur += "\n";
            continue;
        }

        if (!line.empty())
        {
            // 单行本身就超过预算: 硬切成若干块(极端长的行, 例如没有换行的整段正文)
            if ((int)line.size() > maxBytes)
            {
                flush();
                string rest = line;
                while ((int)rest.size() > maxBytes)
                {
                    string head = headUtf8(rest, (size_t)maxBytes);
                    if (head.empty())
                        break;
                    out.push_back(make_pair(curTitle, head));
                    rest = rest.substr(head.size());
                }
                if (!rest.empty())
                    cur += rest + "\n";
                continue;
            }
            if ((int)(cur.size() + line.size() + 1) > maxBytes)
                flush();
            cur += line;
            cur += "\n";
        }
        else
        {
            // 空行: 段落分隔。已攒够一定量就收块, 否则保留这个分隔(同一块里的段间空行)
            if ((int)cur.size() >= maxBytes / 2)
                flush();
            else if (!cur.empty())
                cur += "\n";
        }
    }
    flush();
}

// 不区分 ASCII 大小写地找 sub 在 text 里的第一次出现; 找不到返回 string::npos。
// 只在 ASCII 字母上偷懒(与 memory 的 search 同口径): 中文/数字/符号都是原样比较。
size_t findNoCase(const string &text, const string &sub, size_t from)
{
    if (sub.empty() || from >= text.size() || text.size() - from < sub.size())
        return string::npos;
    for (size_t i = from; i + sub.size() <= text.size(); ++i)
    {
        bool ok = true;
        for (size_t k = 0; k < sub.size(); ++k)
        {
            const unsigned char a = (unsigned char)text[i + k];
            const unsigned char b = (unsigned char)sub[k];
            const unsigned char la = (a >= 'A' && a <= 'Z') ? (unsigned char)(a + 32) : a;
            const unsigned char lb = (b >= 'A' && b <= 'Z') ? (unsigned char)(b + 32) : b;
            if (la != lb)
            {
                ok = false;
                break;
            }
        }
        if (ok)
            return i;
    }
    return string::npos;
}

// 不区分 ASCII 大小写地数 sub 在 text 里出现几次; 第一次出现的位置回给 firstPos。
int countOccurrences(const string &text, const string &sub, size_t *firstPos = nullptr)
{
    if (sub.empty() || text.size() < sub.size())
        return 0;
    int count = 0;
    size_t pos = 0;
    while (pos + sub.size() <= text.size())
    {
        size_t at = findNoCase(text, sub, pos);
        if (at == string::npos)
            break;
        if (firstPos && *firstPos == string::npos)
            *firstPos = at;
        ++count;
        pos = at + sub.size();
    }
    return count;
}

// 取命中上下文: 命中点前后各约 snippetChars 个字节(按 UTF-8 边界收)
string snippetAround(const string &text, size_t at, size_t len, int snippetChars)
{
    if (snippetChars <= 0)
        snippetChars = 80;
    size_t half = (size_t)snippetChars;
    size_t start = at > half ? at - half : 0;
    size_t end = at + len + half;
    if (end > text.size())
        end = text.size();
    // start 往前退到一个字符的头; end 往后退到一个字符的尾
    while (start > 0 && ((unsigned char)text[start] & 0xC0) == 0x80)
        --start;
    while (end > start && end < text.size() && ((unsigned char)text[end] & 0xC0) == 0x80)
        ++end;

    string out;
    if (start > 0)
        out += "...";
    out += text.substr(start, end - start);
    if (end < text.size())
        out += "...";
    // 片段里的换行压成空格: 检索结果是"一行一条"给模型看的
    for (size_t i = 0; i < out.size(); ++i)
        if (out[i] == '\n' || out[i] == '\r' || out[i] == '\t')
            out[i] = ' ';
    return out;
}

vector<string> splitKeywords(const string &query)
{
    vector<string> words;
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
    return words;
}

} // namespace

const int JZKnowledgeStore::kChunkBytes;

JZKnowledgeStore::JZKnowledgeStore(const string &dataDir)
{
    m_dataDir = dataDir;
    m_dbFile = dataDir + "/knowledge.db";
}

JZKnowledgeStore::~JZKnowledgeStore()
{
    close();
}

bool JZKnowledgeStore::open(string *error)
{
    close();

    JZDir dir;
    dir.mkpath(m_dataDir);

    m_db = new JZSqlDatabase();
    if (!m_db->open(m_dbFile))
    {
        if (error)
            *error = m_db->lastError();
        jzWarning() << "知识库打不开:" << m_db->lastError();
        delete m_db;
        m_db = nullptr;
        return false;
    }
    m_db->setBusyTimeout(3000);
    if (!m_db->exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;") ||
        !m_db->exec(kKbSchema))
    {
        if (error)
            *error = m_db->lastError();
        jzWarning() << "知识库初始化失败:" << m_db->lastError();
        m_db->close();
        delete m_db;
        m_db = nullptr;
        return false;
    }
    return true;
}

void JZKnowledgeStore::close()
{
    if (!m_db)
        return;
    m_db->close();
    delete m_db;
    m_db = nullptr;
}

string JZKnowledgeStore::kindName(const string &kind)
{
    if (kind == "web")
        return "网页";
    if (kind == "text")
        return "文本";
    return kind;
}

namespace {

// 入库的公共落地: 插一行 kb_doc + 切块写 kb_chunk(body 为空已在外面拦过)
int insertDoc(JZSqlDatabase *db, const string &kind, const string &title,
              const string &source, const string &url, const string &body, string &error)
{
    const long long now = (long long)JZDateTime::currentMSecsSinceEpoch();

    JZSqlQuery ins;
    if (!ins.prepare(*db, "INSERT INTO kb_doc(kind,title,source,url,body,chars,created_at,updated_at)"
                          " VALUES(?,?,?,?,?,?,?,?)"))
    {
        error = "知识库写入准备失败:" + ins.lastError();
        return 0;
    }
    ins.bind(1, kind);
    ins.bind(2, title);
    ins.bind(3, source);
    ins.bind(4, url);
    ins.bind(5, body);
    ins.bind(6, (int)body.size());
    ins.bind(7, (int64_t)now);
    ins.bind(8, (int64_t)now);
    // INSERT 的 step(): 成功 = 返回 false 且 isDone() 为真(见 JZSqlQuery::step 的约定)
    ins.step();
    if (!ins.isDone())
    {
        error = "知识库写入失败:" + ins.lastError();
        return 0;
    }
    const int docId = (int)db->lastInsertRowId();
    if (docId <= 0)
    {
        error = "知识库写入失败(没有拿到文档 id)";
        return 0;
    }

    vector<pair<string, string> > chunks;
    splitChunks(body, JZKnowledgeStore::kChunkBytes, chunks);
    if (chunks.empty())
    {
        // 正文只有空白: 回滚这一行(不留"有文档没内容"的脏数据)
        db->exec("DELETE FROM kb_doc WHERE id=" + to_string(docId));
        error = "正文为空, 没有可索引的内容";
        return 0;
    }

    db->exec("BEGIN IMMEDIATE;");
    JZSqlQuery cq;
    if (!cq.prepare(*db, "INSERT INTO kb_chunk(doc_id,seq,title,text,chars) VALUES(?,?,?,?,?)"))
    {
        db->exec("ROLLBACK;");
        db->exec("DELETE FROM kb_doc WHERE id=" + to_string(docId));
        error = "块写入准备失败:" + cq.lastError();
        return 0;
    }
    for (size_t i = 0; i < chunks.size(); ++i)
    {
        cq.reset();
        cq.clearBindings();
        cq.bind(1, docId);
        cq.bind(2, (int)i);
        cq.bind(3, chunks[i].first);
        cq.bind(4, chunks[i].second);
        cq.bind(5, (int)chunks[i].second.size());
        cq.step();
    }
    cq.finalize();
    db->exec("COMMIT;");
    return docId;
}

} // namespace

int JZKnowledgeStore::addTextDoc(const string &title, const string &path,
                                 const string &body, string &error)
{
    if (!m_db)
    {
        error = "知识库未打开";
        return 0;
    }
    if (str_trimmed(body).empty())
    {
        error = "正文为空, 没有可索引的内容";
        return 0;
    }
    return insertDoc(m_db, "text", title, path, string(), body, error);
}

int JZKnowledgeStore::addWebDoc(const string &title, const string &url,
                                const string &body, string &error)
{
    if (!m_db)
    {
        error = "知识库未打开";
        return 0;
    }
    if (str_trimmed(url).empty())
    {
        error = "网页知识需要 url(源地址)";
        return 0;
    }
    if (str_trimmed(body).empty())
    {
        error = "网页正文为空(可能是纯脚本页面或需要登录), 没有可索引的内容";
        return 0;
    }
    // source 与 url 同值: 列表/命中里统一用 source 展示"它从哪来", 不分 kind 取值
    return insertDoc(m_db, "web", title, url, url, body, error);
}

vector<JZKbDoc> JZKnowledgeStore::listDocs() const
{
    vector<JZKbDoc> out;
    if (!m_db)
        return out;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT d.id, d.kind, d.title, d.source, d.url, d.chars, d.created_at, d.updated_at,"
                   " (SELECT COUNT(*) FROM kb_chunk c WHERE c.doc_id=d.id)"
                   " FROM kb_doc d ORDER BY d.id DESC"))
        return out;
    while (q.step())
    {
        JZKbDoc d;
        d.id = q.columnInt(0);
        d.kind = q.columnText(1);
        d.title = q.columnText(2);
        d.source = q.columnText(3);
        d.url = q.columnText(4);
        d.chars = q.columnInt(5);
        d.createdAt = q.columnInt64(6);
        d.updatedAt = q.columnInt64(7);
        d.chunks = q.columnInt(8);
        out.push_back(d);
    }
    return out;
}

bool JZKnowledgeStore::fetchDoc(int docId, JZKbDoc &out) const
{
    if (!m_db || docId <= 0)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT id, kind, title, source, url, body, chars, created_at, updated_at"
                   " FROM kb_doc WHERE id=?"))
        return false;
    q.bind(1, docId);
    if (!q.step())
        return false;
    out.id = q.columnInt(0);
    out.kind = q.columnText(1);
    out.title = q.columnText(2);
    out.source = q.columnText(3);
    out.url = q.columnText(4);
    out.body = q.columnText(5);
    out.chars = q.columnInt(6);
    out.createdAt = q.columnInt64(7);
    out.updatedAt = q.columnInt64(8);
    out.chunks = chunkCount(docId);
    return true;
}

int JZKnowledgeStore::chunkCount(int docId) const
{
    if (!m_db || docId <= 0)
        return 0;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT COUNT(*) FROM kb_chunk WHERE doc_id=?"))
        return 0;
    q.bind(1, docId);
    if (!q.step())
        return 0;
    return q.columnInt(0);
}

bool JZKnowledgeStore::fetchChunk(int docId, int seq, string &title, string &text) const
{
    title.clear();
    text.clear();
    if (!m_db || docId <= 0 || seq < 0)
        return false;
    JZSqlQuery q;
    if (!q.prepare(*m_db, "SELECT title, text FROM kb_chunk WHERE doc_id=? AND seq=?"))
        return false;
    q.bind(1, docId);
    q.bind(2, seq);
    if (!q.step())
        return false;
    title = q.columnText(0);
    text = q.columnText(1);
    return true;
}

bool JZKnowledgeStore::deleteDoc(int docId)
{
    if (!m_db || docId <= 0)
        return false;
    JZSqlQuery d1, d2;
    if (!d1.prepare(*m_db, "DELETE FROM kb_chunk WHERE doc_id=?") ||
        !d2.prepare(*m_db, "DELETE FROM kb_doc WHERE id=?"))
        return false;
    m_db->exec("BEGIN IMMEDIATE;");
    d1.bind(1, docId);
    d1.step();
    d2.bind(1, docId);
    d2.step();
    const bool ok = m_db->changes() > 0;
    m_db->exec("COMMIT;");
    return ok;
}

vector<JZKbHit> JZKnowledgeStore::search(const string &query, int limit, int snippetChars) const
{
    vector<JZKbHit> out;
    if (!m_db)
        return out;

    const vector<string> words = splitKeywords(query);
    if (words.empty())
        return out;
    if (limit <= 0)
        limit = 5;
    if (limit > 50)
        limit = 50;
    if (snippetChars <= 0)
        snippetChars = 80;

    // 一次把"文档 + 块"扫出来(第一版不建索引): SQLite 一条语句做 join, 少一次
    // 往返; 规模在几十 MB 以内时这个代价远低于维护索引的复杂度。
    JZSqlQuery q;
    if (!q.prepare(*m_db,
                   "SELECT d.id, c.seq, d.title, d.kind, d.source, c.title, c.text"
                   " FROM kb_chunk c JOIN kb_doc d ON d.id=c.doc_id"))
        return out;
    while (q.step())
    {
        const string docTitle = q.columnText(2);
        const string chunkTitle = q.columnText(5);
        const string text = q.columnText(6);

        // 关键词必须**全部命中**(AND): 少一个就不算这条命中 ——
        // 与 memory 的 search 同口径, 词越多越准(不用分词/权重)。
        bool all = true;
        int score = 0;
        size_t firstHitPos = string::npos;
        size_t firstHitLen = 0;
        for (size_t w = 0; w < words.size(); ++w)
        {
            size_t at = string::npos;
            int inText = countOccurrences(text, words[w], &at);
            int inTitle = countOccurrences(chunkTitle, words[w]) +
                          countOccurrences(docTitle, words[w]);
            if (inText <= 0 && inTitle <= 0)
            {
                all = false;
                break;
            }
            // 标题命中权重更高: 标题就是这个块/文档在讲什么, 命中它通常比正文里
            // 顺带出现一次更相关。
            score += inText + inTitle * 3;
            if (at != string::npos && firstHitPos == string::npos)
            {
                firstHitPos = at;
                firstHitLen = words[w].size();
            }
        }
        if (!all)
            continue;

        JZKbHit h;
        h.docId = q.columnInt(0);
        h.seq = q.columnInt(1);
        h.docTitle = docTitle;
        h.kind = q.columnText(3);
        h.source = q.columnText(4);
        h.chunkTitle = chunkTitle;
        h.score = score;
        // 命中片段: 正文里第一个命中词的上下文; 只在标题里命中(正文没有)时,
        // 退回正文开头一段 —— 让模型看到这一块大致在说什么。
        if (firstHitPos != string::npos)
            h.snippet = snippetAround(text, firstHitPos, firstHitLen, snippetChars);
        else
            h.snippet = snippetAround(text, 0, 0, snippetChars);
        out.push_back(h);
    }

    // 分数高的在前; 同分按 docId 新的在前(刚放进去的文档先被看到)
    sort(out.begin(), out.end(), [](const JZKbHit &a, const JZKbHit &b) {
        if (a.score != b.score)
            return a.score > b.score;
        if (a.docId != b.docId)
            return a.docId > b.docId;
        return a.seq < b.seq;
    });
    if ((int)out.size() > limit)
        out.resize((size_t)limit);
    return out;
}
