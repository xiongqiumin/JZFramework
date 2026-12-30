#ifndef JZ_REGEXP_H_
#define JZ_REGEXP_H_
#include <vector>
#include <string>
#include <memory>
#include <cstdint>
#include "JZGlobal.h"

// JZRegExpMatch
// 匹配结果。坐标一律是 subject 的 UTF-8 **字节**下标 (可直接 substr),
// 不再是码点下标 —— 对外统一 UTF-8 是这套 API 的唯一口径。
class JZFRAMEWORK_API JZRegExpMatch
{
public:
    JZRegExpMatch();

    // 取第 index 个捕获组 (0 = 整体); 该组未参与匹配时返回空串
    std::string captured(const std::string& subject, int index = 0) const;

    bool matched;
    int start;      // UTF-8 字节下标 (不含 end)
    int end;
    std::vector<std::pair<int, int>> captures;   // 字节下标; {-1,-1} = 未参与匹配
};

// JZRegExp
// 内部引擎是 QuickJS 的 libregexp (u8 版: 字符缓冲就是 UTF-8 字节, 但匹配
// 仍按**码点**语义 —— 一个汉字算一个字符), 对外只暴露 UTF-8 std::string。
// pattern / subject 都原样(UTF-8 字节)交给引擎, 不再每次调用转成 u32string;
// 执行时逐码点解码(ASCII 走单字节快路径), 捕获到的指针天然就是 UTF-8 字节
// 下标, 所以 start/end/captures 直接可 substr。非法字节按 U+FFFD 兜底
// (不返回空串) —— GBK/二进制文件里的行不能因为编码不合法就"永不匹配"。
class JZFRAMEWORK_API JZRegExp
{
public:
    enum Flag {
        Global     = 1 << 0,
        IgnoreCase = 1 << 1,
        MultiLine  = 1 << 2,
        DotAll     = 1 << 3,
        Unicode    = 1 << 4,
        Sticky     = 1 << 5,
    };

    JZRegExp();
    explicit JZRegExp(const std::string& pattern, int flags = 0);
    ~JZRegExp();

    bool compile(const std::string& pattern, int flags = 0);
    bool isValid() const;
    int captureCount() const;
    const std::string& errorString() const;

    bool test(const std::string& input) const;
    // startIndex 是**字节**下标 (必须落在码点边界上, 否则向下取到该码点起点)
    JZRegExpMatch exec(const std::string& input, int startIndex = 0) const;

private:
    void clear();

    std::string m_error;
    std::shared_ptr<uint8_t> m_byteCode;
};

#endif // JZ_REGEXP_H_
