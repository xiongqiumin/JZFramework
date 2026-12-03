#ifndef JZ_RENDER_DEVICE_H_
#define JZ_RENDER_DEVICE_H_
#include "JZGlobal.h"
#include "JZRect.h"

class JZDisplayDevice;
class JZWidget;
class JZImage;
class JZPixmap;

// 共享的离屏渲染设备 (参考 Qt QWidget::render 的绘制目标):
//   - 内部持有一台**离屏** JZDisplayDevice (WIC 位图帧缓冲, CPU 内存), 不绑任何窗口;
//   - 全局单例, 所有 JZWidget::render() 共用, 避免每次取帧重建 D2D/WIC 工厂和位图;
//   - active 期间 (JZWidget::render 调用期), JZPainter(JZWidget*) 把绘制任务写进
//     本设备的 layer 而非窗口设备的 layer —— 于是取帧不依赖窗口上屏/paint task,
//     后台模式、窗口不可见、被遮挡时同样能画出内容。
//
// 尺寸只增不减: ensureSize() 只在需要更大画布时重建离屏设备 (WIC 位图不可 resize,
// 见 JZD2DBackend::resizeSwapChain), 缩小不回收 —— 反复取帧时避免反复分配整屏位图。
class JZFRAMEWORK_API JZRenderDevice
{
public:
    static JZRenderDevice* instance();

    // 是否处于取帧绘制期 (JZPainter 据此选择绘制目标 layer)
    bool isActive() const { return m_active; }

    // 内部离屏设备 (active 时 JZPainter 的任务写到它的 layer)
    JZDisplayDevice* device() const { return m_device; }

    // 保证离屏画布至少能容纳 w×h 物理像素; 只在变大时重建, 返回是否可用。
    // scale 取自调用方窗口, 使逻辑坐标 -> 物理像素换算与窗口那条路一致。
    bool ensureSize(int w, int h, float scale);

    // 重绘 root 子树到离屏画布并拷出 RGBA (物理像素)。调用方须先 ensureSize 且
    // 处于 active (JZPainter 才会把任务写进本设备的 layer)。失败返回空图。
    // 复用长驻离屏后端 (D2D/WIC 工厂与位图只建一次), 不再每次临时构造后端。
    bool renderToImage(JZWidget* root, JZImage& out);

    // 与 renderToImage 同款重绘, 但**零拷贝**取帧: 返回的 JZPixmap 直接引用离屏
    // 帧缓冲 (32bppPARGB = B,G,R,A 预乘, stride=w*4)。不反预乘、不拷像素;
    // 内容在下次 render 前有效 (同一块缓冲被复用)。用于推流/编码: 不透明画面
    // 的前 3 字节就是 BGR, 可直接喂 OpenCV VideoWriter。
    bool renderToPixmap(JZWidget* root, JZPixmap& out);

    // 绘制期开关 (仅供 JZWidget::render 成对调用; 用 RAII 更安全)
    void setActive(bool on) { m_active = on; }

private:
    JZRenderDevice();
    ~JZRenderDevice();

    // 铺底 + 收集 root 子树 + 长驻后端回放 (两个取帧入口共用)
    void drawFrame(JZWidget* root);

    JZDisplayDevice* m_device = nullptr;   // lazy: 首次 ensureSize 才创建
    int m_w = 0, m_h = 0;                  // 当前画布物理尺寸 (只增)
    float m_scale = 1.0f;
    bool m_active = false;
};

// 成对开关: 构造 setActive(true), 析构 setActive(false)。
class JZFRAMEWORK_API JZRenderDeviceGuard
{
public:
    JZRenderDeviceGuard();
    ~JZRenderDeviceGuard();
private:
    JZRenderDevice* m_device;
};

#endif // JZ_RENDER_DEVICE_H_
