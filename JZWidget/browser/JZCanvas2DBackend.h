#ifndef JZ_CANVAS2D_BACKEND_H_
#define JZ_CANVAS2D_BACKEND_H_

#include "JZRenderBackend.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

// ==================== 浏览器 Canvas2D 渲染后端（原型，未接入 CMake） ====================
//
// 目标: 在不改动 JZWidget / JZPainter / JZLayer 的前提下，把 JZDrawTask 流回放
//       到浏览器的 CanvasRenderingContext2D 上。
//
// 使用方式（后续接入时）:
//   JZDisplayDevice* dev = ...;
//   dev->setRenderBackend(new JZCanvas2DBackend());   // 必须在 init 之前
//   dev->init((void*)"myCanvas", w, h);               // target = canvas 的 DOM id
//                                                   // target == nullptr => OffscreenCanvas
//
// JS 侧桥接对象: JZCanvas2D（见同目录 jz_canvas2d_bridge.js）。
// C++ 侧用 emscripten::val 调用它，因此编译时需要 --bind；原型阶段不接构建。
//
// 已知取舍（原型）:
//   - 纹理上传时会把 JZPixmap 的 32bppPARGB(BGRA 预乘) 转成 RGBA 直 alpha；
//   - 渐变支持线性/径向，纹理画刷退化成兜底色；
//   - JZShaderTask 走通用 JZDrawFunc 回调（不再绑定 D2D）；
//   - Canvas2D 的字形度量与 DirectWrite 不完全一致，文字对齐是近似值。
//
// 注意: 本文件刻意没有 JZFRAMEWORK_API —— 它不进 JZFramework.dll。
class JZCanvas2DBackend : public JZRenderBackend
{
public:
    JZCanvas2DBackend();
    ~JZCanvas2DBackend() override;

    bool init(JZDisplayDevice* device, void* target,
              unsigned physicalW, unsigned physicalH) override;
    void destroy() override;
    void render(JZLayer* layer) override;
    void replayLayerInCurrentStream(JZLayer* layer) override;
    void resizeSwapChain(unsigned physicalW, unsigned physicalH) override;
    void rebuildFonts() override;
    JZSize targetSize() const override;

    bool snapshot(JZImage& out) override;
    // 离屏帧缓冲 -> 显示位图(零拷贝; 只有 m_offscreen 才有)
    bool targetPixmap(JZPixmap& out) const override;
    bool renderToImage(JZImage& image, JZLayer* layer, float scale) override;

    bool addDrawFunc(JZShaderId id, JZDrawFunc func) override;
    void removeDrawFunc(JZShaderId id) override;

private:
    struct StreamState
    {
        JZPen   pen;
        JZBrush brush;
        JZFont  font;
        JZRect  clip;
        JZMatrix2D matrix;
        int  ox = 0;
        int  oy = 0;
        bool smooth = true;
    };

    struct TextureEntry
    {
        int      id = 0;
        uint64_t revision = 0;
    };

    void resetState();
    void applyOpacity(uint8_t opacity);
    void replayTask(const std::shared_ptr<JZDrawTask>& t);
    void pushStreamState(const JZDrawPushTask* t);
    void popStreamState();
    void applyWorldTransform();
    void applyClipAndTransform(bool isPush);
    void syncFramePixels();
    int  textureFor(const JZImageData* data);
    int  textureFor(const JZPixmapData* data);

    JZDisplayDevice* m_device = nullptr;
    std::string  m_canvasId;
    unsigned     m_w = 0;
    unsigned     m_h = 0;
    bool         m_offscreen = false;
    float        m_scale = 1.0f;

    JZLayer*     m_currentLayer = nullptr;
    StreamState  m_state;
    std::vector<StreamState> m_stateStack;
    int          m_changeSaves = 0;

    std::map<const JZImageData*,  TextureEntry> m_imageTextures;
    std::map<const JZPixmapData*, TextureEntry> m_pixmapTextures;
    mutable std::vector<uint8_t> m_framePixels;
    // targetPixmap 的零拷贝位图: 同一块缓冲复用同一个 data 对象(只 bump 版本号)
    mutable std::shared_ptr<JZPixmapData> m_targetData;
    mutable const uint8_t* m_targetBase = nullptr;
    int m_nextCanvasId = 0;

    bool m_inReplay = false;
    bool m_nestedReplay = false;
    std::map<JZShaderId, JZDrawFunc> m_drawFuncs;
};

#endif // JZ_CANVAS2D_BACKEND_H_
