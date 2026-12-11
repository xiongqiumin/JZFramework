#ifndef JZ_DOCUMENT_TOOLS_H_
#define JZ_DOCUMENT_TOOLS_H_

#include <map>
#include <memory>
#include <string>

#include "JZCodeTools.h"

namespace jzdoc
{
class Document;
}

// ---------------------------------------------------------------------------
// read_document: 结构化读取文档(docx / xlsx / pdf / txt / md / html)
//
//   outline  —— 先看目录: 每行 [id] 标题 (层级/字符数), 模型据此挑要读哪节
//   section  —— 按 id 读一节(含子树), 受 max_chars 约束并回 nextIds
//   search   —— 关键词定位, 命中回 [id] + 片段, 可直接喂回 section
//   full     —— 整篇兜底(大文件别用)
//
// 实现是薄壳: 解析与导航全在 JZDocument/JZDocApi(jzdoc::Document), 这里只做
// 路径审核 + 参数 + 结果格式化 + 解析缓存(按 path+size+mtime, 最多 4 份)。
// ---------------------------------------------------------------------------
class JZReadDocumentTool : public JZCodeTool
{
public:
    JZReadDocumentTool();
    virtual void call(const ToolCall &params) override;

private:
    struct CacheEntry
    {
        std::shared_ptr<jzdoc::Document> doc;
        long long lastModified = 0;
        int size = 0;
        long long usedAt = 0;
    };

    std::shared_ptr<jzdoc::Document> acquire(const std::string &abs, bool reload, std::string &error);
    void release(const std::string &abs, const std::shared_ptr<jzdoc::Document> &doc);

    std::map<std::string, CacheEntry> m_cache;
    long long m_tick = 0;   // 简易 LRU 计数
};

#endif // !JZ_DOCUMENT_TOOLS_H_
