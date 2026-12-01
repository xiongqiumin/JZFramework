#ifndef JZ_SVG_H_
#define JZ_SVG_H_

#include "JZGlobal.h"
#include "JZColor.h"
#include "JZImage.h"
#include "JZPixmap.h"

#include <map>
#include <memory>
#include <set>
#include <string>

class JZPainter;
class JZRect;

// 自包含的 SVG Tiny 子集解码器 (不依赖 JZXml / 第三方 SVG 库)。
//
// 路线: 解析 XML -> 把 path/基础图形翻译成 JZPainterPath -> 用 JZPainter 在
// 离屏 JZImage 上渲染 -> 走既有 JZPixmap::fromImage 管线。也就是说 SVG 最终
// 变成一张位图, 之后 drawPixmap / 动画帧 / 染色全部沿用旧逻辑。
//
// 支持: svg/viewBox/preserveAspectRatio、g、defs、use、path (M/L/H/V/C/S/Q/T/A/Z
// 含相对命令)、rect/circle/ellipse/line/polyline/polygon、fill/stroke/
// stroke-width/stroke-dasharray/stroke-linecap/stroke-linejoin/opacity/
// fill-opacity/stroke-opacity/fill-rule、transform (matrix/translate/scale/
// rotate/skewX/skewY)、linearGradient/radialGradient/stop/color/rgb/rgba/hex。
// 不支持: clipPath/mask/filter/图案填充/路径文字/CSS 选择器/外部引用。
//
// 目标尺寸必须给出 (SVG 本身没有固定像素尺寸); w/h 传 0 时用 root 的
// width/height 或 viewBox 尺寸, 仍没有则用 SVG 默认 300x150。
class JZFRAMEWORK_API JZSvg
{
public:
    // 嗅探数据头 (允许前导空白/XML 声明), 不解析全文。
    static bool isSvgData(const void* data, int len);
    // 只取 root 声明的自然尺寸; 成功返回 true。
    static bool naturalSize(const void* data, int len, int& w, int& h);

    bool loadData(const void* data, int len, std::string* error = nullptr);
    bool loadFile(const std::string& path, std::string* error = nullptr);

    bool isValid() const;
    // 只清解析结果, 保留外部颜色覆盖 (可先 setColor 再 loadData)。
    void clear();

    // 标准 CSS 自定义属性: SVG 里写 style="--line-color:#f00; --line-width:4px"
    // 或对任意属性写 var(--line-color) / var(--line-width, 8px) 即按 CSS 规则替换。
    // 自定义属性继承; 子元素可覆盖父元素; 外部注入的值等价于根节点上的样式。
    void setVariable(const std::string& name, const std::string& value);
    void setVariables(const std::string& declarations);  // "--a:1; --b:2"
    void clearVariables();

    // 外部颜色注入: SVG 里写 fill="currentColor"/stroke="currentColor" 取 setColor 的值;
    // 写 fill="var(--team)"/$team 取 setColorOverride("team", c)。渐变 stop-color 同样生效。
    void setColor(const JZColor& color);
    void setColorOverride(const std::string& name, const JZColor& color);
    void clearColorOverrides();

    // 0 表示取自然尺寸。
    bool size(int& w, int& h) const;
    JZImage toImage(int w = 0, int h = 0) const;
    JZPixmap toPixmap(int w = 0, int h = 0) const;

    // 直接把 SVG 画进已有 painter 的 target 矩形 (逻辑坐标, 调用方负责 save/restore)。
    void render(JZPainter* painter, const JZRect& target) const;

private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
    JZColor m_currentColor;
    bool m_hasCurrentColor = false;
    std::map<std::string, JZColor> m_colorOverrides;
    std::map<std::string, std::string> m_variables;
    std::set<std::string> m_colorVarNames;
};

#endif // JZ_SVG_H_
