#ifndef JZ_HTML_TEXT_H_
#define JZ_HTML_TEXT_H_

#include <string>
#include <vector>

#include "JZCore/JZGlobal.h"

// ---------------------------------------------------------------------------
// JZHtmlText —— HTML 正文清洗: 把网页转成"可读纯文本"
//
// 用途: web_fetch 回包前把页面转成正文(给模型看); 也适合日志/摘要复用。
// 只依赖 JZXml(解析) 与标准库 —— 不碰网络、不碰文件, 所以可以直接单测。
// 归属: JZDocument(文档/内容提取层)。agent_cli 的 web_fetch 只是它的调用方,
//       这里不依赖任何 agent 类型(2026-12-11 从 binary/agent_cli/tool 迁入)。
//
// 两段式:
//   ① normalize(): HTML 洗成**良构 XML**。HTML 不是 XML(隐式闭合 / void 元素 /
//      大小写不敏感 / 无引号属性 / script 里写着 "a<b"), 直接丢给 XML 解析器必然
//      大面积失败, 所以先做"取正文所需的最小清洗"。
//   ② extract():   JZXml(JZDomDocument) 解析后只递归取文本节点, 块级元素进出补换行。
//   洗不成 XML(极端脏页面) 退回 fallback(): 纯字符流剥标签 —— 宁可降级成粗剥,
//   也不要因为一个脏标签把整页正文丢掉。
//
// 提取时顺手做样板过滤(去广告/导航/侧栏/评论区/页脚):
//   · 标签级: script/style/head/nav/footer/aside/form ...
//   · class/id/role 命中噪声词表(ad/banner/sponsor/sidebar/comment/related ...) -> 整块丢
//   · 块内链接密度 >= 0.5 且文本 >= 100 字 **且非链接文本 < 40 字** -> 整块丢(导航/推荐位/标签云)
//
// 第三条的"非链接文本"条件是必需的: 只看链接占比会把**整页容器**(div.main / div#app /
// div#root / div#js_single_page_container ...)连着正文一起杀掉 —— 这类容器包着全站导航
// 加正文, 链接占比天然 60%~90%。实测 www.gov.cn / csdn / qq / open.work.weixin 的帮助页
// 都会因此返回空文本(web_fetch 报"未解析出可读文本")。
//
// 兜底: 严格结果 < 500 字时, 关掉第三条(噪声词表仍生效)宽松重跑一次, 取更长的那个结果。
//   典型场景是"内容本来就写在 <a> 里"的门户首页/文档目录页, 用比例规则必然杀空。
//   class/id/role 噪声过滤不做宽松重跑 —— 那是有明确语义信号的样板块。
//
// ⚠ 为什么"逐字符剥标签"不能当主路径:
//   `<!-- 若 a > b ... -->` 会在中间那个 '>' 处提前结束, 余下部分漏成正文 —— 这是
//   网页正文里藏指令最顺手的入口。JZXml 把注释解析成独立节点, 顺手丢掉, 洞自然没了。
//
// ⚠ 这是"内容清洗", 不是安全边界: 它降低模型被说服的概率, 但拦不住模型照做。
//   真正的边界是权限/沙箱(见 JZShellPolicy、AppContainer)。
// ---------------------------------------------------------------------------

class JZFRAMEWORK_API JZHtmlText
{
public:
    struct Options
    {
        // 输入超过这么多字节就不建 DOM: 一页能造出几十万个节点, 内存/时间都不值当
        // (原始响应在 web_fetch 侧另有 5MB 上限)。<=0 表示不限制。
        int maxDomBytes = 4 * 1024 * 1024;
        // 嵌套上限: 超过就不再开新标签 —— JZXml 的解析是递归的, 恶意深嵌套会爆栈
        int maxDepth = 256;
    };

    // 结构化版本: 标题(h1..h6)与段落分开, 供 read_document 的大纲/按节读用。
    //   level = 1..6: 标题层级; level = 0: 普通段落
    //   段落来源 = p/li/pre/blockquote/td/th/figcaption/dd/dt + 容器里的裸文本
    //   容器(section/article/div/...)递归向下; 跳过 script/style/nav/广告位等噪声块
    struct Block
    {
        int level = 0;
        std::string text;
    };
    static std::vector<Block> toBlocks(const std::string &html, const Options &opt);
    static std::vector<Block> toBlocks(const std::string &html);

    // 主入口。解析失败会自动退化成 fallback(粗剥标签)。
    static std::string toText(const std::string &html, const Options &opt);
    static std::string toText(const std::string &html)
    {
        return toText(html, Options());
    }

    // 中间产物: 洗好的良构 XML。暴露出来只为测试/排查, 正常调用只用 toText()。
    static std::string normalize(const std::string &html, int maxDepth = 256);

    // 兜底路径: 纯字符流剥标签(保留最初的实现)。同上, 只为测试。
    static std::string fallback(const std::string &html);
};

#endif // !JZ_HTML_TEXT_H_
