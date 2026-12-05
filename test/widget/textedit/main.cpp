// 图文混排 (私有域码点占位) 回归测试
//
// 设计 (2026-09-10): 图片在文本流里占**一个私有域码点** (U+F0000..),
// 由进程级单例 JZTextImageMap 按 key 幂等分配, 并维护引用计数。
// 因为图片就是普通字符, 所以:
//   - 视觉长度 == 码点个数 (图片算 1);
//   - 方向键一步跨过整张图; 退格/Delete 整段删掉该码点;
//   - 光标可以停在图片前后, 但不会"停在图片内部"(不存在内部)。
#include "JZTest.h"
#include "JZApplication.h"
#include "JZTextEdit.h"
#include "JZTextImageMap.h"
#include "JZEmojiImageMap.h"
#include "JZImage.h"
#include "JZPixmap.h"
#include "JZKeyEvent.h"
#include "JZUtf8Iterator.h"

#include <memory>
#include <string>
#include <vector>

namespace {

// 取 UTF-8 串第 index 个码点 (越界返回 0); 这些用例只关心"第几个码点是什么"
char32_t cpAtText(const std::string& s, int index)
{
    size_t pos = 0;
    for (int i = 0; i < index && pos < s.size(); ++i) {
        char32_t cp = 0;
        int len = 1;
        if (!JZUtf8Iterator::decode(s.data(), s.size(), pos, cp, len) || len <= 0)
            len = 1;
        pos += static_cast<size_t>(len);
    }
    if (pos >= s.size())
        return 0;

    char32_t cp = 0;
    int len = 1;
    if (!JZUtf8Iterator::decode(s.data(), s.size(), pos, cp, len))
        return 0xFFFD;
    return cp;
}

int cpCountText(const std::string& s)
{
    return JZUtf8Iterator::countCodepoints(s);
}

JZImage solidImage(int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (int i = 0; i < w * h; ++i) {
        px[static_cast<size_t>(i) * 4 + 0] = r;
        px[static_cast<size_t>(i) * 4 + 1] = g;
        px[static_cast<size_t>(i) * 4 + 2] = b;
        px[static_cast<size_t>(i) * 4 + 3] = 255;
    }
    return JZImage::fromRGBA(px.data(), w, h);
}

// 构造 emoji 的 UTF-8 字节序列。
// 注意: **不要**在源码里直接写 "\U0001F44D" —— MSVC 对非 UTF-8(BOM) 源文件里
// 的 \U 转义处理不一致, 可能被静默丢弃。这里显式按字节拼, 与文件编码无关。
std::string utf8Emoji(char32_t cp)
{
    std::string out;
    JZUtf8Iterator::encode(cp, out);
    return out;
}
const std::string kThumb = utf8Emoji(0x1F44D);        // 👍 (4 字节)
const std::string kHeart = utf8Emoji(0x2764) + utf8Emoji(0xFE0F);  // ❤️ (3+3 字节)

// keyPressEvent 是 protected (正常由消息层投递), 测试里用子类开一个口子
class TestTextEdit : public JZTextEdit
{
public:
    explicit TestTextEdit(JZWidget* parent = nullptr) : JZTextEdit(parent) {}

    void sendKey(uint32_t key)
    {
        JZKeyEvent ev(key, 0);
        keyPressEvent(&ev);
    }

    // 在光标处插入一段文字 (走与真实输入相同的链路)
    void insertTextForTest(const std::string& s)
    {
        JZKeyEvent ev(0, 0, s);
        keyPressEvent(&ev);
    }

    // maxLength 是 protected (由 JZLineEdit 转发), 测试里开个口子
    void setMaxLengthForTest(int n)
    {
        setMaxLengthLimit(n);
    }

    // 暴露 protected/private 的测宽与取图入口, 供测试断言
    int xOfIndexForTest(int line, int partCount) const
    {
        return xOfIndex(line, partCount);
    }
    bool segmentImageForTest(const JZAbstractTextEdit::Segment& seg,
                             const JZPixmap*& out, int& w, int& h) const
    {
        return segmentImage(seg, out, w, h);
    }
};

// ---- 1. 纯文本行为不回退 ----
bool plain_text_unchanged()
{
    TestTextEdit e;
    e.setText("abcdef");
    JZ_TEST_EQ(std::string("abcdef"), e.text());
    JZ_TEST_EQ(6, e.cursorPosition());

    e.sendKey(JZKey::Key_Backspace);            // 末尾退格删 1 码点
    JZ_TEST_EQ(std::string("abcde"), e.text());
    JZ_TEST_EQ(5, e.cursorPosition());

    e.setCursorPosition(0);
    e.sendKey(JZKey::Key_Delete);               // 行首 Delete 删 1 码点
    JZ_TEST_EQ(std::string("bcde"), e.text());
    return true;
}

// ---- 2. 插入图片: 文本里出现一个私有域码点 ----
bool append_image_adds_one_codepoint()
{
    TestTextEdit e;
    e.setText("hi");

    const JZImage img = solidImage(8, 8, 255, 0, 0);
    e.appendImage(img, "key_a", 10, 10);

    // 视觉长度 = "hi" (2) + 图片 (1) = 3
    JZ_TEST_EQ(3, e.cursorPosition());
    JZ_TEST_EQ(1, e.inlineImageCount());

    // 文本里确实有一个私有域码点
    const std::string t = e.text();
    JZ_TEST_EQ(3, cpCountText(t));
    JZ_TEST_TRUE(JZTextImageMap::isImageCode(cpAtText(t, 2)));
    JZ_TEST_TRUE(cpAtText(t, 0) == 'h');
    return true;
}

// ---- 3. 图片只占 1 个下标: 左右键一步跨过 ----
bool image_counts_as_one_unit()
{
    TestTextEdit e;
    e.setText("ab");
    e.appendImage(solidImage(8, 8, 0, 255, 0), "key_b", 12, 12);

    // 视觉: a b [img] -> 总长 3
    JZ_TEST_EQ(3, e.cursorPosition());

    e.sendKey(JZKey::Key_Left);                 // 跨过整张图 -> 2
    JZ_TEST_EQ(2, e.cursorPosition());

    e.sendKey(JZKey::Key_Left);                 // 普通字符之间 -> 1
    JZ_TEST_EQ(1, e.cursorPosition());

    e.sendKey(JZKey::Key_Right);                // 再回来 -> 2
    JZ_TEST_EQ(2, e.cursorPosition());
    return true;
}

// ---- 4. 退格整段删掉图片码点 ----
bool backspace_deletes_image()
{
    TestTextEdit e;
    e.setText("ab");
    e.appendImage(solidImage(8, 8, 0, 0, 255), "key_c", 12, 12);
    JZ_TEST_EQ(1, e.inlineImageCount());

    e.sendKey(JZKey::Key_Backspace);            // 一次退格 -> 图片整个消失

    JZ_TEST_EQ(std::string("ab"), e.text());
    JZ_TEST_EQ(0, e.inlineImageCount());
    JZ_TEST_EQ(2, e.cursorPosition());

    e.sendKey(JZKey::Key_Backspace);            // 再退才是普通字符
    JZ_TEST_EQ(std::string("a"), e.text());
    return true;
}

// ---- 5. Delete 整段删掉图片码点 ----
bool delete_removes_image()
{
    TestTextEdit e;
    e.setText("ab");
    e.appendImage(solidImage(8, 8, 0, 255, 255), "key_d", 12, 12);

    e.setCursorPosition(2);                     // 图片之前
    JZ_TEST_EQ(2, e.cursorPosition());
    e.sendKey(JZKey::Key_Delete);

    JZ_TEST_EQ(std::string("ab"), e.text());
    JZ_TEST_EQ(0, e.inlineImageCount());
    return true;
}

// ---- 6. 撤销 / 重做把图片当一步整体还原 ----
bool undo_redo_image()
{
    TestTextEdit e;
    e.setText("ab");
    e.appendImage(solidImage(8, 8, 255, 255, 0), "key_e", 12, 12);
    JZ_TEST_EQ(1, e.inlineImageCount());

    e.sendKey(JZKey::Key_Backspace);            // 删掉整张图
    JZ_TEST_EQ(std::string("ab"), e.text());
    JZ_TEST_EQ(0, e.inlineImageCount());

    e.undo();                                   // 撤销 -> 图回来
    JZ_TEST_EQ(std::string("ab"), e.text().substr(0, 2));
    JZ_TEST_EQ(1, e.inlineImageCount());

    e.redo();                                   // 重做 -> 图再消失
    JZ_TEST_EQ(std::string("ab"), e.text());
    JZ_TEST_EQ(0, e.inlineImageCount());
    return true;
}

// ---- 6b. 多次编辑合并成一步撤销 (UTF-8 存储 + 码点坐标的补丁换算) ----
bool undo_redo_merged_typing_utf8()
{
    TestTextEdit e;
    e.setText("零一二");                        // 3 码点 / 9 字节
    e.setCursorPosition(1);

    e.insertTextForTest("A");                   // 零A一二
    e.insertTextForTest("B");                   // 零AB一二 (5 秒内合并成一步)
    JZ_TEST_EQ(std::string("零AB一二"), e.text());
    JZ_TEST_EQ(3, e.cursorPosition());          // 零(0) A(1) B(2) 一(3) 二(4)

    e.undo();                                   // 一步撤掉两次输入
    JZ_TEST_EQ(std::string("零一二"), e.text());
    JZ_TEST_EQ(3, cpCountText(e.text()));
    JZ_TEST_EQ(1, e.cursorPosition());

    e.redo();                                   // 再重做回来
    JZ_TEST_EQ(std::string("零AB一二"), e.text());
    JZ_TEST_EQ(3, e.cursorPosition());
    return true;
}

// ---- 6c. maxLength 按**码点**算, 不是字节 ----
bool maxlength_counts_codepoints()
{
    TestTextEdit e;
    e.setMaxLengthForTest(3);
    e.setText("零一二三四");                    // 5 码点 / 15 字节
    JZ_TEST_EQ(std::string("零一二"), e.text());
    JZ_TEST_EQ(3, e.cursorPosition());

    e.setCursorPosition(0);
    e.insertTextForTest("甲乙");                // 已满 3 码点 -> 一个都不进
    JZ_TEST_EQ(std::string("零一二"), e.text());
    return true;
}

// ---- 7. 光标可停在图片前后 (每个下标都合法且往返一致) ----
bool cursor_positions_roundtrip()
{
    TestTextEdit e;
    e.setText("ab");
    e.appendImage(solidImage(8, 8, 10, 10, 10), "key_f", 12, 12);

    const int total = e.cursorPosition();
    JZ_TEST_EQ(3, total);

    for (int v = 0; v <= total; ++v) {
        e.setCursorPosition(v);
        JZ_TEST_EQ(v, e.cursorPosition());
    }

    e.setCursorPosition(9999);                  // 越界 -> clamp 到末尾
    JZ_TEST_EQ(total, e.cursorPosition());
    return true;
}

// ---- 8. toPlainText: 图片码点 -> "[图片]" ----
bool plain_text_replaces_image()
{
    TestTextEdit e;
    e.setText("see ");
    e.appendImage(solidImage(8, 8, 0, 0, 0), "key_g", 10, 10);

    const std::string plain = e.toPlainText();
    JZ_TEST_EQ(std::string("see [图片]"), plain);   // 图片恰好一个

    // 含码点的原文本长度 = "see " + 1
    JZ_TEST_EQ(5, cpCountText(e.toMarkedText()));
    return true;
}

// ---- 9. 同一 key 幂等: 二次插入复用同一码点 ----
bool same_key_is_idempotent()
{
    TestTextEdit e;
    e.setText("x");

    const JZImage img = solidImage(8, 8, 1, 2, 3);
    e.appendImage(img, "shared_key", 10, 10);
    const std::string t1 = e.text();
    const char32_t cp1 = cpAtText(t1, 1);

    e.appendImage(img, "shared_key", 10, 10);   // 同 key 再插
    const std::string t2 = e.text();
    JZ_TEST_EQ(3, cpCountText(t2));
    // 两处引用的是**同一**码点
    JZ_TEST_EQ(true, cpAtText(t2, 1) == cp1);
    JZ_TEST_EQ(true, cpAtText(t2, 2) == cp1);
    JZ_TEST_EQ(2, e.inlineImageCount());
    return true;
}

// ---- 10. 中间插入图片: 前后文本不丢 ----
bool insert_image_in_middle()
{
    TestTextEdit e;
    e.setText("abcd");
    e.setCursorPosition(2);
    e.insertImage(solidImage(8, 8, 200, 100, 50), "key_h", 12, 12);

    // 插入后文本结构: a b [img] c d, 光标停在图片之后 (下标 3)
    JZ_TEST_EQ(3, e.cursorPosition());
    const std::string t = e.text();
    JZ_TEST_EQ(5, cpCountText(t));
    JZ_TEST_TRUE(cpAtText(t, 0) == 'a');
    JZ_TEST_TRUE(cpAtText(t, 1) == 'b');
    JZ_TEST_TRUE(JZTextImageMap::isImageCode(cpAtText(t, 2)));
    JZ_TEST_TRUE(cpAtText(t, 3) == 'c');
    JZ_TEST_TRUE(cpAtText(t, 4) == 'd');

    // 光标停在图片之后 (下标 3), 退格整段删图
    e.setCursorPosition(3);
    e.sendKey(JZKey::Key_Backspace);
    JZ_TEST_EQ(std::string("abcd"), e.text());
    return true;
}

// ---- 11. 引用计数: 文本删空后图片可被回收 ----
bool refcount_released_after_removal()
{
    JZTextImageMap& map = JZTextImageMap::instance();

    {
        TestTextEdit e;
        e.setText("z");
        e.appendImage(solidImage(8, 8, 5, 5, 5), "ref_key", 10, 10);

        const char32_t cp = cpAtText(e.text(), 1);
        JZ_TEST_EQ(1, map.refCount(cp));

        // 删掉图片 -> 引用计数归零
        e.setCursorPosition(2);
        e.sendKey(JZKey::Key_Backspace);
        JZ_TEST_EQ(0, map.refCount(cp));
    }
    return true;
}

// ---- 12. 段落切分: 图片单独成段, 连续文字合并为一段 (字节坐标) ----
bool segments_split_text_and_image()
{
    TestTextEdit e;
    e.setText("ab");
    e.appendImage(solidImage(8, 8, 1, 1, 1), "seg_key", 12, 12);   // ab[img]
    e.setCursorPosition(3);
    e.insertTextForTest("cd");                                     // ab[img]cd

    const std::vector<JZAbstractTextEdit::Segment> segs = e.enumerateSegments();
    JZ_TEST_EQ(3, static_cast<int>(segs.size()));

    // [0] 文字 "ab"  (字节 [0,2))
    JZ_TEST_EQ(true, segs[0].type == JZAbstractTextEdit::SegmentType::Text);
    JZ_TEST_EQ(0, segs[0].start);
    JZ_TEST_EQ(2, segs[0].size);
    JZ_TEST_EQ(std::string("ab"), segs[0].text);

    // [1] 图片 (不可分割, 占 4 字节: Plane 15 私有域码点)
    JZ_TEST_EQ(true, segs[1].isImage());
    JZ_TEST_EQ(2, segs[1].start);
    JZ_TEST_EQ(4, segs[1].size);
    JZ_TEST_EQ(false, segs[1].image.isNull());

    // [2] 文字 "cd"  (字节 [6,8))
    JZ_TEST_EQ(true, segs[2].type == JZAbstractTextEdit::SegmentType::Text);
    JZ_TEST_EQ(6, segs[2].start);
    JZ_TEST_EQ(2, segs[2].size);
    JZ_TEST_EQ(std::string("cd"), segs[2].text);

    // 完整覆盖: 首尾相接, 无空洞无重叠
    JZ_TEST_EQ(0, segs.front().start);
    for (size_t k = 1; k < segs.size(); ++k)
        JZ_TEST_EQ(segs[k - 1].start + segs[k - 1].size, segs[k].start);
    JZ_TEST_EQ(8, segs.back().start + segs.back().size);
    return true;
}

// ---- 12b. emoji 单独成段, 且修饰符并入同一段 ----
bool segments_split_emoji()
{
    TestTextEdit e;
    // "a👍b ❤️" —— 👍 4 字节;  ❤️ = U+2764 U+FE0F (3+3 字节)
    e.setText(std::string("a") + kThumb + "b " + kHeart);

    const std::vector<JZAbstractTextEdit::Segment> segs = e.enumerateSegments();

    // 期望: [Text "a"] [Emoji "👍"] [Text "b "] [Emoji "❤️"]
    JZ_TEST_EQ(4, static_cast<int>(segs.size()));

    JZ_TEST_EQ(true, segs[0].type == JZAbstractTextEdit::SegmentType::Text);
    JZ_TEST_EQ(std::string("a"), segs[0].text);

    JZ_TEST_EQ(true, segs[1].isEmoji());
    JZ_TEST_EQ(4, segs[1].size);                       // 👍 单码点 4 字节
    JZ_TEST_EQ(kThumb, segs[1].emoji);

    JZ_TEST_EQ(true, segs[2].type == JZAbstractTextEdit::SegmentType::Text);
    JZ_TEST_EQ(std::string("b "), segs[2].text);

    // ❤️: U+2764 (3 字节) + VS16 U+FE0F (3 字节) 必须并入**同一** emoji 段
    JZ_TEST_EQ(true, segs[3].isEmoji());
    JZ_TEST_EQ(6, segs[3].size);
    JZ_TEST_EQ(kHeart, segs[3].emoji);
    return true;
}

// ---- 12c. 字节坐标与码点坐标互转 ----
bool byte_codepoint_mapping()
{
    TestTextEdit e;
    e.setText("a" + kThumb + "bc");   // a(1B) 👍(4B) b(1B) c(1B)

    // 字节 -> 码点
    JZ_TEST_EQ(0, e.utf8ByteToCodepoint(0));   // 'a'
    JZ_TEST_EQ(1, e.utf8ByteToCodepoint(1));   // 👍
    JZ_TEST_EQ(2, e.utf8ByteToCodepoint(5));   // 'b'
    JZ_TEST_EQ(3, e.utf8ByteToCodepoint(6));   // 'c'
    JZ_TEST_EQ(4, e.utf8ByteToCodepoint(7));   // 末尾

    // 码点 -> 字节
    JZ_TEST_EQ(0, e.codepointToUtf8Byte(0));
    JZ_TEST_EQ(1, e.codepointToUtf8Byte(1));
    JZ_TEST_EQ(5, e.codepointToUtf8Byte(2));
    JZ_TEST_EQ(6, e.codepointToUtf8Byte(3));
    JZ_TEST_EQ(7, e.codepointToUtf8Byte(4));
    return true;
}

// ---- 13. 光标按段落移动: 图片整格跨过 ----
bool move_cursor_by_segment()
{
    TestTextEdit e;
    e.setText("ab");
    e.appendImage(solidImage(8, 8, 2, 2, 2), "seg_key2", 12, 12);  // ab[img]
    e.setCursorPosition(3);
    e.insertTextForTest("cd");                                     // ab[img]cd

    // 停靠点: 0(a) 2(图) 3(c) 5(末尾)
    e.setCursorPosition(5);

    JZ_TEST_TRUE(e.moveCursorBySegment(-1, false));   // -> 3 (cd 起点)
    JZ_TEST_EQ(3, e.cursorPosition());

    JZ_TEST_TRUE(e.moveCursorBySegment(-1, false));   // -> 2 (图片起点, 一步跨过 "ab")
    JZ_TEST_EQ(2, e.cursorPosition());

    JZ_TEST_TRUE(e.moveCursorBySegment(-1, false));   // -> 0 (ab 起点)
    JZ_TEST_EQ(0, e.cursorPosition());

    JZ_TEST_TRUE(!e.moveCursorBySegment(-1, false));  // 已在最前, 不再移动
    JZ_TEST_EQ(0, e.cursorPosition());

    // 向右: 图片一步跨到 3 (而不是停在图片"里面" —— 图片无内部)
    JZ_TEST_TRUE(e.moveCursorBySegment(1, false));    // -> 2
    JZ_TEST_EQ(2, e.cursorPosition());
    JZ_TEST_TRUE(e.moveCursorBySegment(1, false));    // -> 3
    JZ_TEST_EQ(3, e.cursorPosition());
    JZ_TEST_TRUE(e.moveCursorBySegment(1, false));    // -> 5
    JZ_TEST_EQ(5, e.cursorPosition());
    JZ_TEST_TRUE(!e.moveCursorBySegment(1, false));   // 已在末尾
    return true;
}

// ---- 14. 段落序号查询与按序号跳转 ----
bool segment_index_and_jump()
{
    TestTextEdit e;
    e.setText("xy");
    e.appendImage(solidImage(8, 8, 3, 3, 3), "seg_key3", 12, 12);  // xy[img]

    JZ_TEST_EQ(0, e.segmentIndexOfCursor(0));    // "xy" 段
    JZ_TEST_EQ(0, e.segmentIndexOfCursor(1));    // 段内
    JZ_TEST_EQ(1, e.segmentIndexOfCursor(2));    // 图片段
    JZ_TEST_EQ(2, e.segmentIndexOfCursor(3));    // 末尾插入点

    e.moveCursorToSegment(0, false);
    JZ_TEST_EQ(0, e.cursorPosition());
    e.moveCursorToSegment(1, false);
    JZ_TEST_EQ(2, e.cursorPosition());
    e.moveCursorToSegment(2, false);
    JZ_TEST_EQ(3, e.cursorPosition());
    e.moveCursorToSegment(99, false);            // 越界 -> clamp 到末尾
    JZ_TEST_EQ(3, e.cursorPosition());
    return true;
}

// ---- 15. 纯文本: 整段合并为 1 个 Text 段 ----
bool plain_text_single_segment()
{
    TestTextEdit e;
    e.setText("hello world");
    const std::vector<JZAbstractTextEdit::Segment> segs = e.enumerateSegments();
    JZ_TEST_EQ(1, static_cast<int>(segs.size()));
    JZ_TEST_EQ(11, segs[0].size);
    JZ_TEST_EQ(0, segs[0].start);
    JZ_TEST_EQ(true, segs[0].type == JZAbstractTextEdit::SegmentType::Text);

    // 空文本: 无段落, 但仍有 1 个停靠点 (末尾插入点)
    TestTextEdit e2;
    e2.setText("");
    JZ_TEST_EQ(0, static_cast<int>(e2.enumerateSegments().size()));
    return true;
}

// ---- 16. emoji 在光标语义上整体跨过 (一步一个 emoji, 不拆代理对) ----
bool emoji_cursor_whole_segment()
{
    TestTextEdit e;
    e.setText("a" + kThumb + "b");   // a 👍 b -> 码点: 0,1,2

    // 停靠点: 0(a) 1(👍) 2(b) 3(末尾)
    e.setCursorPosition(3);

    JZ_TEST_TRUE(e.moveCursorBySegment(-1, false));   // -> 2 (b)
    JZ_TEST_EQ(2, e.cursorPosition());
    JZ_TEST_TRUE(e.moveCursorBySegment(-1, false));   // -> 1 (👍, 一步跨过整个 emoji)
    JZ_TEST_EQ(1, e.cursorPosition());
    JZ_TEST_TRUE(e.moveCursorBySegment(-1, false));   // -> 0 (a)
    JZ_TEST_EQ(0, e.cursorPosition());
    JZ_TEST_TRUE(!e.moveCursorBySegment(-1, false));

    // 段落序号: 3 个段落 + 末尾哨兵
    JZ_TEST_EQ(0, e.segmentIndexOfCursor(0));
    JZ_TEST_EQ(1, e.segmentIndexOfCursor(1));
    JZ_TEST_EQ(2, e.segmentIndexOfCursor(2));
    JZ_TEST_EQ(3, e.segmentIndexOfCursor(3));
    return true;
}

// ---- 19. emoji 位图: 内置资源能查到并解码 ----
bool emoji_image_available()
{
    // 👍 U+1F44D 一定在常用集里
    const JZImage* img = JZEmojiImageMap::instance().find(kThumb);
    JZ_TEST_TRUE(img != nullptr);
    if (!img)
        return true;                       // 断言已失败, 不继续解引用
    JZ_TEST_TRUE(!img->isNull());
    JZ_TEST_TRUE(img->width() > 0);
    JZ_TEST_TRUE(img->height() > 0);

    // ❤️ (U+2764 U+FE0F) 也应有独立资源
    const JZImage* heart = JZEmojiImageMap::instance().find(kHeart);
    JZ_TEST_TRUE(heart != nullptr && !heart->isNull());
    return true;
}

// ---- 20. emoji 段能产出可绘制图像 (宽度 > 0) ----
bool emoji_segment_has_image()
{
    TestTextEdit e;
    e.setText("a" + kThumb + "b");

    const std::vector<JZAbstractTextEdit::Segment> segs = e.enumerateSegments();
    JZ_TEST_EQ(3, static_cast<int>(segs.size()));
    JZ_TEST_EQ(true, segs[1].isEmoji());

    const JZPixmap* pm = nullptr;
    int w = 0, h = 0;
    const bool ok = e.segmentImageForTest(segs[1], pm, w, h);
    JZ_TEST_TRUE(ok);
    JZ_TEST_TRUE(pm != nullptr && !pm->isNull());
    JZ_TEST_GT(w, 0);
    JZ_TEST_GT(h, 0);
    return true;
}

// ---- 21. emoji 计入行宽, 且大于纯文本情况 ----
bool emoji_contributes_to_width()
{
    TestTextEdit a;
    a.setText("x");

    TestTextEdit b;
    b.setText("x" + kThumb);

    // 含 emoji 的行宽必须更大
    JZ_TEST_GT(b.xOfIndexForTest(0, 2), a.xOfIndexForTest(0, 1));

    // emoji 一格宽 == 其显示宽
    const int wEmoji = b.xOfIndexForTest(0, 2) - b.xOfIndexForTest(0, 1);
    JZ_TEST_GT(wEmoji, 0);
    return true;
}

// ---- 22. 未收录的 emoji: 不崩, 且退回字体绘制 (宽度按字体度量) ----
bool unknown_emoji_is_safe()
{
    TestTextEdit e;
    // U+1FAE8 (🫨) 大概率不在常用集里
    e.setText("a" + utf8Emoji(0x1FAE8) + "b");

    const std::vector<JZAbstractTextEdit::Segment> segs = e.enumerateSegments();
    JZ_TEST_EQ(3, static_cast<int>(segs.size()));
    JZ_TEST_EQ(true, segs[1].isEmoji());

    // 图集里没有 -> segmentImage 返回 false, 但布局与光标必须仍然可用
    const JZPixmap* pm = nullptr;
    int w = 0, h = 0;
    const bool ok = e.segmentImageForTest(segs[1], pm, w, h);
    JZ_TEST_FALSE(ok);

    e.setCursorPosition(3);
    JZ_TEST_TRUE(e.moveCursorBySegment(-1, false));   // 一步跨过未知 emoji
    JZ_TEST_EQ(2, e.cursorPosition());
    return true;
}

// ---- 23. 超大图片按上限等比缩小: 显示尺寸与位图都有界 ----
bool oversized_image_is_clamped()
{
    JZTextImageMap& map = JZTextImageMap::instance();
    const int mw = map.maxDisplayWidth();
    const int mh = map.maxDisplayHeight();
    JZ_TEST_GT(mw, 0);
    JZ_TEST_GT(mh, 0);

    TestTextEdit e;
    e.setText("a");
    e.appendImage(solidImage(8, 8, 9, 9, 9), "max_key", 1000, 500);   // 2:1

    const char32_t cp = cpAtText(e.text(), 1);
    const JZTextImageMap::Entry* entry = map.find(cp);
    JZ_TEST_TRUE(entry != nullptr);
    if (!entry)
        return true;                       // 断言已失败, 不继续解引用

    // 显示尺寸被上限截住, 且保持原始 1000:500 = 2:1 的比例
    JZ_TEST_TRUE(entry->width  <= mw);
    JZ_TEST_TRUE(entry->height <= mh);
    JZ_TEST_EQ(2 * entry->height, entry->width);

    // 入库的位图 = 显示尺寸 (绘制是 1:1 贴图, 不再靠后端缩放)
    JZ_TEST_TRUE(!entry->pixmap.isNull());
    JZ_TEST_EQ(entry->width,  entry->pixmap.width());
    JZ_TEST_EQ(entry->height, entry->pixmap.height());

    // 测宽口径与入库尺寸一致
    const std::vector<JZAbstractTextEdit::Segment> segs = e.enumerateSegments();
    JZ_TEST_EQ(2, static_cast<int>(segs.size()));
    const JZPixmap* pm = nullptr;
    int w = 0, h = 0;
    JZ_TEST_TRUE(e.segmentImageForTest(segs[1], pm, w, h));
    JZ_TEST_TRUE(pm != nullptr && !pm->isNull());
    JZ_TEST_EQ(entry->width, w);
    JZ_TEST_EQ(entry->height, h);
    return true;
}

// ---- 24. emoji 显示位图: 按显示框边长预缩 + 按尺寸缓存 ----
bool emoji_pixmap_is_scaled_and_cached()
{
    JZEmojiImageMap& emoji = JZEmojiImageMap::instance();

    const JZPixmap* pm = emoji.findPixmap(kThumb, 18);
    JZ_TEST_TRUE(pm != nullptr && !pm->isNull());
    if (!pm)
        return true;
    JZ_TEST_EQ(18, pm->width());
    JZ_TEST_EQ(18, pm->height());

    // 同尺寸二次请求命中同一条; 换尺寸另存一条
    JZ_TEST_TRUE(emoji.findPixmap(kThumb, 18) == pm);
    const JZPixmap* pm24 = emoji.findPixmap(kThumb, 24);
    JZ_TEST_TRUE(pm24 != nullptr && !pm24->isNull());
    if (pm24) {
        JZ_TEST_EQ(24, pm24->width());
        JZ_TEST_TRUE(pm24 != pm);
    }
    JZ_TEST_GT(emoji.pixmapCount(), 1);

    // 未收录的 emoji 没有位图 (调用方降级)
    JZ_TEST_TRUE(emoji.findPixmap(utf8Emoji(0x1FAE8), 18) == nullptr);
    return true;
}

static void test_textedit(JZTest* test)
{
    auto suite = std::make_shared<JZTestSuite>("JZTextEditInlineImage");
    test->addSuite(suite);
    suite->addTestCase("plain_text_unchanged",         plain_text_unchanged);
    suite->addTestCase("append_image_adds_one_codepoint", append_image_adds_one_codepoint);
    suite->addTestCase("image_counts_as_one_unit",     image_counts_as_one_unit);
    suite->addTestCase("backspace_deletes_image",      backspace_deletes_image);
    suite->addTestCase("delete_removes_image",         delete_removes_image);
    suite->addTestCase("undo_redo_image",              undo_redo_image);
    suite->addTestCase("undo_redo_merged_typing_utf8", undo_redo_merged_typing_utf8);
    suite->addTestCase("maxlength_counts_codepoints",  maxlength_counts_codepoints);
    suite->addTestCase("cursor_positions_roundtrip",   cursor_positions_roundtrip);
    suite->addTestCase("plain_text_replaces_image",    plain_text_replaces_image);
    suite->addTestCase("same_key_is_idempotent",       same_key_is_idempotent);
    suite->addTestCase("insert_image_in_middle",       insert_image_in_middle);
    suite->addTestCase("refcount_released_after_removal", refcount_released_after_removal);
    suite->addTestCase("segments_split_text_and_image", segments_split_text_and_image);
    suite->addTestCase("segments_split_emoji",         segments_split_emoji);
    suite->addTestCase("byte_codepoint_mapping",       byte_codepoint_mapping);
    suite->addTestCase("move_cursor_by_segment",       move_cursor_by_segment);
    suite->addTestCase("segment_index_and_jump",       segment_index_and_jump);
    suite->addTestCase("plain_text_single_segment",    plain_text_single_segment);
    suite->addTestCase("emoji_cursor_whole_segment",   emoji_cursor_whole_segment);
    suite->addTestCase("emoji_image_available",        emoji_image_available);
    suite->addTestCase("emoji_segment_has_image",      emoji_segment_has_image);
    suite->addTestCase("emoji_contributes_to_width",   emoji_contributes_to_width);
    suite->addTestCase("unknown_emoji_is_safe",        unknown_emoji_is_safe);
    suite->addTestCase("oversized_image_is_clamped",   oversized_image_is_clamped);
    suite->addTestCase("emoji_pixmap_is_scaled_and_cached", emoji_pixmap_is_scaled_and_cached);
}

} // namespace

int main(int argc, char* argv[])
{
    JZApplication app;

    JZTest test;
    test_textedit(&test);
    return test.run(argc, argv);
}
