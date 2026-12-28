#ifndef JZ_KNOWLEDGE_STORE_H_
#define JZ_KNOWLEDGE_STORE_H_

#include <string>
#include <vector>

class JZSqlDatabase;

// ---------------------------------------------------------------------------
// JZKnowledgeStore —— 知识库的落盘层(data/knowledge.db)
//
// 与 JZAgentTaskStore / JZAgentChatStore 同一套约定:
//   · 打开失败不退化成内存库, 直接报错(知识库存不住就没有意义);
//   · 表结构在 open() 里 CREATE TABLE IF NOT EXISTS, 幂等;
//   · 所有时间都是 epoch 毫秒。
//
// 两类数据:
//   kb_doc    一份"文档" = 一条知识。kind 只有两种:
//              text  本地文本(标题 + 正文; source = 入库时的文件路径, 可空)
//              web   网页(标题 + **本地正文** + 源 URL; url 是源, body 是抓下来清洗后的正文)
//            网页为什么要存本地正文: 网页会变/会 404, 知识库要的是"入库那一刻的内容",
//            而且检索不该依赖外网(搜一次就要发一次 HTTP = 又慢又不稳)。
//   kb_chunk  把 body 切成若干块(块是检索与返回的最小单位)。
//            为什么切块: 正文动辄几万字, 整篇塞给模型既超上下文又没重点;
//            块 + 片段(命中上下文)才能让模型先"看目录级的命中"再 fetch 全文。
//
// 检索(第一版): **全量扫 + 关键词打分**, 不建索引。
//   为什么先不建索引: ① sqlite3.c 的 amalgamation 目前没编 SQLITE_ENABLE_FTS5
//   (要索引就得改编译宏, 属于"地基"改动, 不该和首个可用版本绑在一起);
//   ② 知识库是"人放进去的文档", 规模在几百 KB~几十 MB 量级, 逐块扫的代价
//   (30MB 约 30ms) 比维护一份索引(增量更新/一致性/分词)低得多 ——
//   与 memory 工具"不建索引"的那条判断同源。
//   ⚠ 升级路径: 只要给 sqlite3.c 加 SQLITE_ENABLE_FTS5 并在下面建一张 FTS5 虚表
//   (trigram 分词, 中文可用), search() 内部换成 FTS 查询即可, 接口不变。
//
// 关键词口径(与 memory 的 search 一致): 空白切分, **全部命中**(AND);
// 匹配不区分 ASCII 大小写; 中文直接子串。命中次数 + 标题命中加权 = 分。
// ---------------------------------------------------------------------------

struct JZKbDoc
{
    int id = 0;
    std::string kind;      // text / web
    std::string title;
    std::string source;    // text: 入库时的本地路径(可空); web: 与 url 同值
    std::string url;       // web: 源 URL
    std::string body;      // 本地正文(只有 fetchDoc 会填; listDocs 不填, 省内存)
    int chars = 0;         // body 的字节数(口径与 JZStd 的字符串长度一致)
    int chunks = 0;        // 块数(查询时聚合出来, 不落表)
    long long createdAt = 0;
    long long updatedAt = 0;
};

// 一条命中(检索结果的一项 = 一个块 + 本词在某处的上下文片段)
struct JZKbHit
{
    int docId = 0;
    int seq = 0;               // 块序号(0 起), fetch 时传回去
    std::string docTitle;
    std::string kind;          // text / web
    std::string source;        // web 时是 URL, text 时是本地路径(都可空)
    std::string chunkTitle;    // 块标题(文档标题 / md 的最近一级标题, 可空)
    std::string snippet;       // 命中片段(命中词前后若干字)
    int score = 0;             // 名词命中次数 + 标题命中的加权分
};

class JZKnowledgeStore
{
public:
    explicit JZKnowledgeStore(const std::string &dataDir);
    ~JZKnowledgeStore();

    bool open(std::string *error = nullptr);
    void close();
    bool isOpen() const { return m_db != nullptr; }
    const std::string &dbFile() const { return m_dbFile; }

    // ---- 入库 ----
    // 本地文本: body 是正文; path 是它来自哪个文件(可空, 只做记录/展示)。
    // 入库时会自动切块(body 为空/只有空白 → 失败)。
    int addTextDoc(const std::string &title, const std::string &path,
                   const std::string &body, std::string &error);
    // 网页: url 是源, body 是**本地正文**(调用方已清洗好; 传进来还带 HTML 标签的话
    // 这里会再过一遍 JZHtmlText —— 但更好的是入库前就清洗掉)。
    int addWebDoc(const std::string &title, const std::string &url,
                  const std::string &body, std::string &error);

    // ---- 查询 ----
    std::vector<JZKbDoc> listDocs() const;
    bool fetchDoc(int docId, JZKbDoc &out) const;          // 带 body
    bool deleteDoc(int docId);                             // 连块一起删
    int chunkCount(int docId) const;
    // 取某一块的全文(块不存在返回 false)
    bool fetchChunk(int docId, int seq, std::string &title, std::string &text) const;

    // 检索: query 为空 → 空结果。limit<=0 取 5; snippetChars<=0 取 80。
    std::vector<JZKbHit> search(const std::string &query, int limit, int snippetChars) const;

    // 分块参数(入库与"要不要重建块"共用一份口径, 别两处各写一个数)
    //   按段落聚到 maxBytes 为止, 超长的单段再硬切; 相邻块不留重叠。
    static const int kChunkBytes = 1200;

    static std::string kindName(const std::string &kind);   // 展示用

private:
    JZSqlDatabase *m_db = nullptr;
    std::string m_dataDir;
    std::string m_dbFile;
};

#endif // !JZ_KNOWLEDGE_STORE_H_
