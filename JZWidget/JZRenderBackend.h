#ifndef JZ_RENDER_BACKEND_H_
#define JZ_RENDER_BACKEND_H_
#include "JZGlobal.h"
#include "JZDrawTask.h"
#include "JZSize.h"

class JZDisplayDevice;
class JZLayer;
class JZImage;
class JZRenderBackend;

// 自定义绘制回调: 拿到抽象后端 (可在其中构造 JZPainter(backend) 立即模式绘制),
// 不接触任何原生 RT。替代旧的 JZShaderFunc(ID2D1RenderTarget*, ...)。
using JZDrawFunc = void (*)(JZRenderBackend* backend, const void* input, int size);

// ==================== 渲染后端接口 ====================
// 只做一件事: 把 JZLayer 里的绘制任务回放到目标并提交。
//   - target 非空: 平台窗口 (Win32 即 HWND), 回放后提交上屏;
//   - target 为空: **离屏** —— 只维护自己的帧缓冲, 不提交 (取帧走 snapshot)。
//
// 现有实现: JZD2DBackend (窗口 HwndRenderTarget / 离屏 WicBitmapRenderTarget)。
// 后续纯软光栅 / 虚拟设备后端按同一接口接入 JZDisplayDevice 即可,
// 控件树、JZPainter、JZLayer 均不需改动 (绘制调用只产生任务, 不直接写屏)。
class JZFRAMEWORK_API JZRenderBackend
{
public:
    virtual ~JZRenderBackend() {}

    // 外部绘制回调注册（替代旧 JZD2DBackend::addShader）。
    // 回调拿到 JZRenderBackend*（不是原生 RT），可构造 JZPainter(backend) 立即模式绘制。
    // id 必须 > JZShaderTexture；内置 shader 不可覆盖。
    virtual bool addDrawFunc(JZShaderId id, JZDrawFunc func) = 0;
    virtual void removeDrawFunc(JZShaderId id) = 0;

    // 绑定目标 + 建帧缓冲 (尺寸为物理像素)。
    // target == nullptr 表示离屏: 实现自建与窗口无关的 CPU 帧缓冲 (D2D 用 WIC 位图)。
    virtual bool init(JZDisplayDevice* device, void* target,
                      unsigned physicalW, unsigned physicalH) = 0;
    virtual void destroy() = 0;

    // 回放本帧绘制任务并提交; 结束后清空任务列表。
    virtual void render(JZLayer* layer) = 0;

    // 把一份现成的绘制流回放到**当前**回放流（不 Begin/EndDraw、不重建状态）。
    // 供 JZPainter(backend) 立即模式在 endPaint/析构时一次性提交。
    virtual void replayLayerInCurrentStream(JZLayer* layer) = 0;

    // 离屏目标在每帧开始时是否清空: true = 全量重绘, false = 保留上一帧 (增量合成)。
    // 窗口目标忽略本设置。默认 true。
    virtual void setClearOnRender(bool clear) { (void)clear; }

    // 目标尺寸变化 (重建帧缓冲)。
    virtual void resizeSwapChain(unsigned physicalW, unsigned physicalH) = 0;

    // DPI/字号变化钩子 (按任务即时创建字体的后端可为空实现)。
    virtual void rebuildFonts() = 0;

    // 目标画布的逻辑尺寸（物理像素 / DPI 缩放）。立即模式 JZPainter 用它设 screen 做粗剔除。
    virtual JZSize targetSize() const = 0;

    // 把当前帧缓冲拷成 JZImage (RGBA8888)。后端不支持时返回 false。
    virtual bool snapshot(JZImage& out) { (void)out; return false; }

    // 帧缓冲像素的**零拷贝**视图 (32bppPARGB, stride = w*4; 返回 nullptr = 不支持)。
    // 用途: 后端已经把画布画在自己的原生缓冲上了, 再拷一份成 JZImage 纯属浪费 ——
    // 显示侧直接引用这块缓冲即可 (见 JZDisplayDevice::targetPixmap)。
    // ⚠ 返回的指针在使用期间必须有效 (缓冲随 resize/析构重建)。
    virtual const uint8_t* targetPixels(int& w, int& h, int& stride) const
    {
        (void)w; (void)h; (void)stride;
        return nullptr;
    }

    // 把绘制任务**合成**到调用方给的 JZImage 上 (保留其已有内容, SourceOver)。
    // 语义对齐 QPainter 作用于 QImage: 坐标系为 image 像素 (scale 把逻辑单位换算成像素)。
    // 用于 JZPainter(JZImage&) 的离屏绘制; 返回 false = 不支持或目标无效。
    virtual bool renderToImage(JZImage& image, JZLayer* layer, float scale)
    {
        (void)image; (void)layer; (void)scale;
        return false;
    }
};

// 创建默认渲染后端 (JZD2DBackend)。窗口和离屏用同一个后端:
// 窗口是 HwndRenderTarget (GPU), 离屏是 WicBitmapRenderTarget (CPU 位图, 零拷贝取帧)。
// 调用方接管所有权; D2D 不可用时 init 失败, 由调用方自行决定如何降级。
JZFRAMEWORK_API JZRenderBackend* jzCreateRenderBackend();

// 把绘制任务合成到 image (JZPainter(JZImage&) 的离屏路径)。
// 内部用离屏后端完成, 调用方不必关心具体后端。
JZFRAMEWORK_API bool jzRenderLayerToImage(JZImage& image, JZLayer* layer, float scale);

#endif // JZ_RENDER_BACKEND_H_
