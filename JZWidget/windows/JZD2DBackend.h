#ifndef JZ_D2D_BACKEND_H_
#define JZ_D2D_BACKEND_H_
#include "JZGlobal.h"
#include "JZRenderBackend.h"
#include "JZDrawTask.h"

#include <memory>

class JZDisplayDevice;
class JZLayer;
class JZImage;
struct ID2D1RenderTarget;

// ============================================================================
// JZD2DBackend: Direct2D 渲染后端 (GPU)
//
// 为什么是 D2D 而不是 OpenGL (完整对比见 .cpp 头部): 本框架的绘制任务是
// "矩形/圆角/线/弧/路径/文本/预乘位图 + 仿射变换 + 轴对齐裁剪", 恰好都是 D2D 的
// 原生图元; OpenGL 则要自己写着色器、三角化、字形图集, 还要与 GDI 的双缓冲/窗口
// 抢所有权。更关键的是像素布局: JZPixmap 已是 **32bppPARGB (BGRA 预乘)**,
// 与 D2D 的 DXGI_FORMAT_B8G8R8A8_UNORM + D2D1_ALPHA_MODE_PREMULTIPLIED 完全一致,
// 贴图上传零转换。
//
// 目标:
//   * target != nullptr (窗口): ID2D1HwndRenderTarget, 硬件加速 (D3D11/DXGI), EndDraw 提交;
//   * target == nullptr (离屏): ID2D1WicBitmapRenderTarget 绑一张 WIC 位图 (32bppPBGRA),
//     像素本来就在 CPU 内存里, targetPixels 加锁取指针即零拷贝。
//
// 绘制口径 (沿用旧 GDI+ 后端, 控件尺寸/视觉不变):
//   世界变换 = Scale(dpi) * Translate(ox,oy) * matrix; 几何以控件本地坐标提交;
//   裁剪 = **显示坐标**的轴对齐矩形 (在 identity 变换下 PushAxisAlignedClip);
//   描边内缩半笔宽、圆角半径同步减半笔宽 (Qt/GDI+ 的 drawRect 语义)。
// ============================================================================
class JZFRAMEWORK_API JZD2DBackend : public JZRenderBackend
{
public:
    JZD2DBackend();
    ~JZD2DBackend() override;

    bool init(JZDisplayDevice* device, void* target,
              unsigned physicalW, unsigned physicalH) override;
    void destroy() override;

    void render(JZLayer* layer) override;
    void replayLayerInCurrentStream(JZLayer* layer) override;
    void resizeSwapChain(unsigned physicalW, unsigned physicalH) override;
    void rebuildFonts() override;
    JZSize targetSize() const override;

    // 窗口目标是否等垂直刷新。false -> D2D1_PRESENT_OPTIONS_IMMEDIATELY,
    // EndDraw/Present 不再按 60Hz 等待 (可能撕裂; GPU 队列满时仍可能阻塞)。
    // 必须在 render 之外调用; 会重建窗口目标。
    //
    // 垂直同步实测结论 (D2D1.0 / Windows):
    //   * true (PRESENT_OPTIONS_NONE): EndDraw 在刷新点提交, 但**不是每次固定等
    //     一个 vblank**; 只有提交速度快于刷新率、交换链队列满时才产生背压。
    //   * false (IMMEDIATELY): 不等刷新, 可高于 60Hz, 可能撕裂; GPU 队列满时
    //     EndDraw 仍可能阻塞, 并不是"绝不阻塞"。
    //   * 实测 update -> sleep 100ms -> doPaint: vsync=1 时 doPaint p50 0.65ms,
    //     相邻 doPaint 间隔 p50 105.7ms, 没有额外 +16.6ms; 只有紧循环空帧才会
    //     被限到 ~16.6ms。10 窗口 + 5ms update: vsync=1 painter 间隔 p50 16.65ms,
    //     no-vsync p50 4.98ms。
    //   * 因此 vsync 是"生产快于刷新时的背压", 不是每帧固定延迟; 上层按 60Hz
    //     限流即可, 不需要为等待 vsync 单独开渲染线程。
    void setVSyncEnabled(bool enabled);

    // 取帧: 离屏目标直接从 WIC 位图拷 (逐像素一致的帧); 窗口目标没有 CPU 回读,
    // 退化为 PrintWindow 抓客户区 (与 JZWidget::grab 同一条路; ms 级, 不进渲染循环)。
    bool snapshot(JZImage& out) override;

    // 帧缓冲 -> 显示位图 (零拷贝): 仅离屏目标有。
    // 像素缓冲由后端自己持有 (WIC FromMemory), 地址在 init 到 resize/destroy 之间**恒定**,
    // 所以这里复用同一个 JZPixmapData 对象、只 bump 版本号 (上层纹理缓存才不会每帧重建)。
    bool targetPixmap(JZPixmap& out) const override;

    // 合成到已有 JZImage (JZPainter(JZImage&) 的离屏路径): 内部开一个临时离屏后端,
    // 按 image 尺寸建 DIB, 把 image 内容写进去 -> 回放 -> 反写回 image。
    bool renderToImage(JZImage& image, JZLayer* layer, float scale) override;

    // ---- 外部绘制回调注册（后端无关签名） ----
    bool addDrawFunc(JZShaderId id, JZDrawFunc func) override;
    void removeDrawFunc(JZShaderId id) override;

    // 进程里 D2D 是否可用 (老系统/被策略禁用时 false)
    static bool available();

    // 字体度量引擎 (DirectWrite) 的进程级申请/释放, 与窗口无关、可独立调用。
    // JZDriver 在任何 UI 构造之前调用 acquireFontEngine(), 否则首次布局会走
    // JZFontMetrics 的字符宽度估算 (ASCII 仅 0.55em), 控件系统性偏窄。
    static bool acquireFontEngine();
    static void releaseFontEngine();

private:
    struct Impl;
    // 任务回放 (状态机 + 图元); rt 是窗口目标或离屏 DC 目标, 两者同属 ID2D1RenderTarget
    void replay(JZLayer* layer, ID2D1RenderTarget* rt);
    // 离屏合成的实现体: this 必须是**已 init 成 image 同尺寸**的离屏后端。
    // 供 renderToImage (窗口实例上的旁路) 与 jzRenderLayerToImage (线程级复用后端) 共用。
    bool renderLayerIntoImage(JZImage& image, JZLayer* layer, float scale);
    // 帧缓冲的裸指针 (BGRA 预乘, stride = w*4); 仅本类内部用, 对外只给 JZPixmap
    const uint8_t* targetMemory(int& w, int& h, int& stride) const;
    std::unique_ptr<Impl> m_d;

    // targetPixmap 的零拷贝位图: 同一块缓冲复用同一个 data 对象(只 bump 版本号),
    // 否则每帧新建对象会把位图缓存冲爆。
    mutable std::shared_ptr<JZPixmapData> m_targetData;
    mutable const uint8_t* m_targetBase = nullptr;
};

#endif // !JZ_D2D_BACKEND_H_
