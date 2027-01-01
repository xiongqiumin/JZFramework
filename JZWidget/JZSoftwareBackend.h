#ifndef JZ_SOFTWARE_BACKEND_H_
#define JZ_SOFTWARE_BACKEND_H_

#include "JZRenderBackend.h"
#include "JZFontMetrics.h"

#include <cstdint>
#include <memory>
#include <string>

struct JZPixmapData;      // JZPixmap.h 里是 class; 这里只当前置声明用, 不参与比较


// ==================== 纯软件渲染后端 (CPU 光栅化) ====================
// 只实现 JZRenderBackend 一件事: 把 JZLayer 的绘制任务回放到一块
// 32bppPARGB (内存字节序 B,G,R,A, R/G/B 预乘 alpha) 的 CPU 帧缓冲。
// 不做窗口系统、不做输入法 —— 与平台 API 完全无关, 离屏/虚拟设备可直接用。
//
// 自研光栅核心 (无需任何外部图形库):
//   - 扫描线多边形填充 + 每像素 4 个水平子采样抗锯齿 (nonzero/evenodd 规则);
//   - 折线描边: miter/bevel/round 连接 + flat/square/round 端点 + D2D 同款虚线;
//   - 三次/二次贝塞尔自适应展平 (路径/椭圆);
//   - 线性/径向渐变、纹理平铺、双线性贴图 (图像/图集/字形共用一条贴图路径);
//   - 顶点批三角形光栅化 (JZShaderSolid, 与 Windows 端 jzRasterTriangle 同算法);
//   - SourceOver 预乘合成 + 裁剪 + 仿射变换 (世界变换 = Scale(s)·Translate(ox,oy)·matrix)。
//
// 唯一的外部依赖是 vendored stb_truetype.h (stb/ 目录), 仅用于字形栅格化与
// 字体度量; 使用它的理由与取舍分析见 JZSoftwareBackend.cpp 文件头注释。
class JZFRAMEWORK_API JZSoftwareBackend : public JZRenderBackend
{
public:
    JZSoftwareBackend();
    ~JZSoftwareBackend() override;

    bool addDrawFunc(JZShaderId id, JZDrawFunc func) override;
    void removeDrawFunc(JZShaderId id) override;
    bool init(JZDisplayDevice* device, void* target,
              unsigned physicalW, unsigned physicalH) override;
    void destroy() override;
    void render(JZLayer* layer) override;
    void replayLayerInCurrentStream(JZLayer* layer) override;
    void resizeSwapChain(unsigned physicalW, unsigned physicalH) override;
    void rebuildFonts() override;
    JZSize targetSize() const override;
    bool snapshot(JZImage& out) override;
    const uint8_t* targetPixels(int& w, int& h, int& stride) const;   // 内部: 帧缓冲裸指针
    bool targetPixmap(JZPixmap& out) const override;
    bool renderToImage(JZImage& image, JZLayer* layer, float scale) override;

private:
    struct Impl;
    // 一次回放的全部状态与光栅原语 (见 .cpp): 多边形填充/描边/渐变/贴图/文本/三角形。
    // ⚠ 必须与 .cpp 里的定义同访问级别 (都 private), 否则"no declaration matches"。
    struct Rasterizer;

    bool replayLayer(Impl& d, JZLayer* layer);
    bool replayIntoImage(Impl& d, JZImage& image, JZLayer* layer);

    Impl* m_d;

    // targetPixmap 的零拷贝位图: 同一块缓冲复用同一个 data 对象(只 bump 版本号),
    // 否则每帧新建对象会把显示侧的位图缓存冲爆 (与 JZD2DBackend 同款)。
    mutable std::shared_ptr<JZPixmapData> m_targetData;
    mutable const uint8_t* m_targetBase = nullptr;
};

// 创建纯软件渲染后端 (调用方接管所有权)。
JZFRAMEWORK_API JZRenderBackend* jzCreateSoftwareRenderBackend();

// ==================== 字体度量 + 字形栅格化引擎 ====================
// 基于 stb_truetype 读磁盘字体文件 (Linux: /usr/share/fonts 等递归扫 *.ttf/*.otf)。
// 控件测量 (JZFontMetrics 注册) 与后端文本绘制共用同一实例, 保证测宽与画字一致。
// 度量 API 与 JZFontEngine 的兜底估算同口径: textHeight = ascent + descent。
class JZFRAMEWORK_API JZSoftwareFontEngine : public JZFontEngine
{
public:
    JZSoftwareFontEngine();
    ~JZSoftwareFontEngine() override;

    int textWidth(const std::string& text, const JZFont& font) override;
    int textHeight(const JZFont& font) override;
    int ascent(const JZFont& font) override;
    int descent(const JZFont& font) override;
    int internalLeading(const JZFont& font) override;

    // ---- 后端文本栅格化专用 (stb_truetype 类型藏在实现里, 不外泄) ----
    // 解析 JZFont -> 栅格化缩放 + 行度量 (像素)。返回 false = 无可用字体 (文本退化为占位)。
    bool beginText(const JZFont& font, float* scale, int* asc, int* desc, int* lineHeight);
    // 码点度量: 步进宽 adv + 字形位图相对笔原点的偏移框 (ix0..ix1, iy0..iy1)。
    bool glyphBox(const JZFont& font, int codepoint, int* adv,
                  int* ix0, int* iy0, int* ix1, int* iy1);
    // 栅格化到调用方缓冲: 8-bit 覆盖率 (stb 灰度抗锯齿), 尺寸 w×h, 行步长 stride。
    bool rasterizeGlyph(const JZFont& font, int codepoint, uint8_t* buf, int w, int h, int stride);

    // 是否真的扫到可用字体 (没有时文本绘制退化: 用占位框, 与 JZFontMetrics 估算一致)。
    bool hasFonts() const;

    // 后端画字用的码点字形索引 (与测宽同一份字体表; 0 = 该字体没有这个字形)
    int glyphIndexFor(int codepoint, const JZFont& font) const;
    // 字距调整 (kerning) 的像素值: g1/g2 是字形索引, scale 是栅格化缩放。
    // 按 JZFont 选字体表 (不能固定取表里第一个字体, 否则换成 fallback 字体后
    // 字形索引与 kerning 表不是同一套字体)。
    int kerningFor(const JZFont& font, int g1, int g2, float scale) const;

    // 进程级字体引擎的申请/释放 (对称 JZD2DBackend::acquireFontEngine):
    // JZDriver 在任何 UI 构造之前调用, 保证首次布局就有真实测宽。引用计数,
    // 窗口存活时不提前注销; 首次创建即注册进 JZFontMetrics。
    static bool acquireFontEngine();
    static void releaseFontEngine();

private:
    struct Impl;
    Impl* m_d;

    // ⚠ 字体表的元素类型 FontFile (stb_truetype 的 fontinfo + 字节缓冲) 只存在于
    //   .cpp 的匿名 namespace 里, 所以这几个私有成员不把它写进签名。
    void scanFonts() const;
    bool lineMetrics(const JZFont& font, int* asc, int* desc) const;
};

#endif // JZ_SOFTWARE_BACKEND_H_
