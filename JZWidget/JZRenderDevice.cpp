#include "JZRenderDevice.h"
#include "JZDisplayDevice.h"
#include "JZPainter.h"
#include "JZImage.h"
#include "JZPixmap.h"
#include "JZColor.h"

JZRenderDevice::JZRenderDevice() = default;

JZRenderDevice::~JZRenderDevice()
{
    delete m_device;
    m_device = nullptr;
}

JZRenderDevice* JZRenderDevice::instance()
{
    static JZRenderDevice one;
    return &one;
}

bool JZRenderDevice::ensureSize(int w, int h, float scale)
{
    if (w <= 0 || h <= 0 || scale <= 0.0f)
        return false;

    // WIC 位图不可 resize; 只在变大(或首次)时重建, 缩小继续用大画布。
    // scale 变化也要重建: 后端 offscreenScale 决定逻辑->物理换算, 与画布像素解释绑定。
    if (!m_device || w > m_w || h > m_h || scale != m_scale) {
        delete m_device;
        m_device = new JZDisplayDevice();
        m_device->initOffscreen(w, h);
        m_device->setScale(scale);
        m_w = w;
        m_h = h;
        m_scale = scale;
    }
    return m_device != nullptr;
}

bool JZRenderDevice::renderToImage(JZWidget* root, JZImage& out)
{
    out = JZImage();
    if (!m_device || !root)
        return false;

    drawFrame(root);
    return m_device->snapshot(out);
}

bool JZRenderDevice::renderToPixmap(JZWidget* root, JZPixmap& out)
{
    out = JZPixmap();
    if (!m_device || !root)
        return false;
    drawFrame(root);
    return m_device->targetPixmap(out);
}

void JZRenderDevice::drawFrame(JZWidget* root)
{
    // 离屏后端是 SourceOver 增量合成、不主动清屏 (见 JZD2DBackend::renderToImage),
    // 所以每帧先把整块画布铺一层不透明底 (#f0f0f0, 与窗口默认底色一致), 否则会
    // 叠在上一帧上; 控件自己铺了背景就会盖掉它。
    // 铺底: 离屏后端是 SourceOver 增量合成、不主动清屏, 每帧先铺一层不透明底
    // (#f0f0f0, 与窗口默认底色一致), 否则会叠在上一帧上; 控件铺了背景就盖掉它。
    // 离屏 painter 用逻辑坐标, 由设备 scale 换算到物理像素 (与控件那条路同构)。
    {
        const int lw = (int)std::lround(m_w / m_scale);
        const int lh = (int)std::lround(m_h / m_scale);
        JZPainter p(m_device, JZRect(0, 0, lw, lh));
        p.fillRect(0, 0, lw, lh, JZColor(240, 240, 240, 255));
    }

    // 收集 root 子树 (active 期 JZPainter 写到 m_device->layer()) + 长驻后端回放。
    // 坐标口径: 控件 paintEvent 里 m_ox/m_oy 是相对窗口的偏移, 画布尺寸即窗口物理尺寸,
    // 与窗口那条路一致。
    m_device->render(root, JZRect());
}

JZRenderDeviceGuard::JZRenderDeviceGuard()
    : m_device(JZRenderDevice::instance())
{
    m_device->setActive(true);
}

JZRenderDeviceGuard::~JZRenderDeviceGuard()
{
    m_device->setActive(false);
}
