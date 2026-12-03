#ifndef JZ_DISPLAY_DEVICE_H_
#define JZ_DISPLAY_DEVICE_H_
#include "JZLayer.h"
#include "JZRect.h"
#include "JZMouseEvent.h"

#include <functional>
#include <string>
#include <vector>

class JZWidget;
class JZRenderBackend;
class JZImage;
class JZPixmap;
class JZPixmapData;
class JZWindow;

// 显示设备: 纯渲染调度器 (非控件, 不在控件树中)。
// 职责:
//   - render(root, rc): 以 root 为渲染树根遍历子树 (含剔除), 调用各控件
//     paintEvent 收集 JZDrawTask 到 JZLayer;
//   - 交给渲染后端 (JZRenderBackend; 默认 JZGdiBackend) 回放并提交 (渲染后端只负责绘图);
//   - 由 JZWindow::doPaint 调用 (root 传窗口自身), 依赖方向保持 window -> device。
//
// 多后端: 后端可经 setRenderBackend 替换 (GDI+ / GPU / 离屏虚拟后端同一接口);
// 后端 target 允许为空 => 离屏渲染 (无窗口), 见 initOffscreen。
//
// 控件树/绘制任务均为逻辑像素, m_scale (DPI 缩放) 负责逻辑 <-> 物理换算。
class JZFRAMEWORK_API JZDisplayDevice
{
public:
    JZDisplayDevice();
    virtual ~JZDisplayDevice();

    // 绑定平台窗口 (Win32: hwnd 即 HWND) + 建帧缓冲; 默认后端。
    void init(void* hwnd, int width, int height);
    // 离屏初始化: 不绑定任何窗口, 只建自己的帧缓冲 (取帧见 snapshot)。
    void initOffscreen(int width, int height);

    // 替换渲染后端 (接管所有权; 传 nullptr = 恢复默认后端)。须在 init 之前调用。
    void setRenderBackend(JZRenderBackend* backend);
    JZRenderBackend* renderBackend() const { return m_backend; }

    // 把当前帧缓冲拷成 JZImage (RGBA8888); 后端不支持时返回 false。
    bool snapshot(JZImage& out);

    JZLayer* layer();

    // 本轮重绘的脏区 (全局坐标), JZPainter 构造时以此 ∩ 控件 rect 为裁剪
    void setDirtyRect(const JZRect& rc) { m_dirty = rc; }
    const JZRect& dirtyRect() const { return m_dirty; }

    float scale() const;                   // DPI 缩放 (逻辑 -> 物理像素)
    void setScale(float scale);            // DPI 变化 (重建字体)

    // 窗口目标是否等垂直刷新。默认 true (60Hz 地板)。false 会重建窗口目标并使用
    // D2D1_PRESENT_OPTIONS_IMMEDIATELY, 让主循环不被 EndDraw/Present 的刷新等待卡住;
    // 可能有撕裂, 且 GPU 队列满时仍可能阻塞。离屏设备忽略。
    void setVSyncEnabled(bool enabled);

    // 遍历渲染树 (含剔除) -> 各控件 paintEvent -> backend 渲染并 Present
    void render(JZWidget* root, const JZRect& rc);

    // 直接把**一份现成的绘制流**回放到本设备的帧缓冲 (不过控件树)。
    // 用途: ①"画布型"离屏设备 (initOffscreen) —— 调用方自建 JZPainter(device, canvas)
    //          把任务写进 device->layer(), 再由这里一次性回放;
    //       ②wasm 主线程回放业务线程交来的帧。
    void renderLayer(JZLayer* layer);

    // 本设备帧缓冲的**零拷贝**显示位图 (内容只读; 后端不支持原生像素时返回 false)。
    // 于是"在这个设备上画, 在别的设备上贴"不需要任何 RGBA 转换:
    // 例如虚拟桌面的合成图 (在桌面自己的离屏设备上画) 直接被显示控件贴出来。
    bool targetPixmap(JZPixmap& out) const;

    // 原生窗口尺寸变化 (WM_SIZE): 同步后端交换链尺寸 (物理像素)
    void resize(int width, int height);

private:
    // 遍历控件树派发 paintEvent, 把绘制任务收进 m_layer (render/renderToImage 共用)
    bool collectPaintTasks(JZWidget* root);

    // ancClip: 祖先 setClipChildren 控件收窄后的可绘制区 (窗口坐标), 参与剔除判定
    // (否则视口内被剪裁的超大子控件会错误覆盖掉它身后的兄弟控件, 如滚动条)
    void collectFrontToBack(JZWidget* w, const JZRect& area,
                            std::vector<JZRect>& coverage, std::vector<JZWidget*>& out,
                            const JZRect& ancClip);

    JZRenderBackend* m_backend = nullptr;
    // 后端是否由 jzCreateRenderBackend 选出 (而非使用者 setRenderBackend 指定)。
    // GDI 后端已移除, 现在只用于诊断: 区分"框架默认后端"与"调用方指定的后端"。
    bool m_backendFromFactory = true;
    JZLayer m_layer;
    float m_scale = 1.0f;
    JZRect m_dirty;   // 本轮重绘脏区 (render 时更新)

    // targetPixmap 的零拷贝位图: 同一块缓冲复用同一个 data 对象 (只 bump 版本号),
    // 否则每帧新建对象会把后端的纹理缓存冲爆。
    mutable std::shared_ptr<JZPixmapData> m_targetData;
    mutable const uint8_t* m_targetBase = nullptr;
};

#endif
