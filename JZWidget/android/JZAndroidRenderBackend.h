#ifndef JZ_ANDROID_RENDER_BACKEND_H_
#define JZ_ANDROID_RENDER_BACKEND_H_
#include "JZRenderBackend.h"
#include "JZMatrix2D.h"
#include <jni.h>

#include <cstdint>
#include <map>
#include <vector>

// ==================== Android 渲染后端 (UI 线程, JZDrawTask -> Canvas2D) ====================
//
// 对称 browser/JZCanvas2DBackend: 把 JZDrawTask 回放到 Canvas 2D, 只把"怎么调 Canvas"
// 从 emscripten::val 换成 JNI(见 JZAndroidJni.cpp 的 jzAndroidCanvas* 函数)。
//
// 只跑在 **UI 线程**(由 nativeFrame() 间接调用), 业务线程用 JZAndroidMainThreadRenderBackend
// 把 layer 交给它。JZCanvas2D 的方法也只在 UI 线程调, 无线程同步问题。
//
// 已知取舍(对齐 JZCanvas2DBackend):
//   · 纹理上传把 JZImageData 的 RGBA8888 转成 Android ARGB_8888(见 Java 侧 toArgb);
//   · 渐变支持线性/径向, 纹理画刷退化成兜底色;
//   · 文本布局是近似实现(对齐/换行), 不追求 DirectWrite 的精确规则。
//
// 状态: 已在 Android 构建(NDK)里验证过; 本机 鏈満 Android SDK 鐜 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。
class JZAndroidRenderBackend : public JZRenderBackend
{
public:
    JZAndroidRenderBackend();
    ~JZAndroidRenderBackend() override;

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

    // 帧缓冲读回: Android Canvas 侧暂不支持, 返回 false。
    bool snapshot(JZImage& out) override { (void)out; return false; }

    void setHandle(int h) { m_handle = h; }
    int handle() const { return m_handle; }

private:
    int m_handle = 0;   // 对应 JZWindow 的 handle, beginFrame 用它取 Surface
    struct StreamState
    {
        JZPen   pen;
        JZBrush brush;
        JZFont  font;
        JZRect  clip;
        JZMatrix2D matrix;   // 世界变换(逻辑坐标), 与 JZCanvas2DBackend 的 StreamState 同款
        int  ox = 0;
        int  oy = 0;
        bool smooth = true;
    };

    void resetState();
    void applyOpacity(JNIEnv* e, uint8_t opacity, uint8_t taskAlpha);
    void replayTask(JNIEnv* e, const std::shared_ptr<JZDrawTask>& t);
    void setPen(JNIEnv* e);
    void applyWorldTransform(JNIEnv* e);
    void applyClipAndTransform(JNIEnv* e, bool isPush);
    void pushStreamState(const JZDrawPushTask* t);
    void popStreamState();
    int  textureFor(JNIEnv* e, const JZImageData* data);
    int  textureFor(JNIEnv* e, const JZPixmapData* data);

    JZDisplayDevice* m_device = nullptr;
    unsigned m_w = 0;
    unsigned m_h = 0;
    float m_scale = 1.0f;

    StreamState m_state;
    std::vector<StreamState> m_stateStack;
    int m_changeSaves = 0;

    // 贴图缓存: JZPixmap 那一份带内容版本号 —— 帧缓冲型 pixmap 每帧被重画, 只按指针
    // 缓存会一直贴第一帧(见 textureFor 的说明)。
    struct PixmapTexture
    {
        int id = 0;
        uint64_t revision = 0;
    };

    std::map<const JZImageData*,  int> m_imageTextures;
    std::map<const JZPixmapData*, PixmapTexture> m_pixmapTextures;
    uint64_t m_imageRevision = 0;

    bool m_inReplay = false;
    bool m_nestedReplay = false;
    std::map<JZShaderId, JZDrawFunc> m_drawFuncs;
};

// UI 线程入口: nativeFrame() 经 JZAndroidRenderSync 调到这里, env 是 UI 线程的 JNIEnv。
// handle 用于 beginFrame 时按窗口取 Surface; 每窗口一个静态 backend(device)以保纹理缓存。
void jzAndroidRenderLayer(JNIEnv* e, int handle, JZLayer* layer);

// 窗口销毁时清掉它的 UI 渲染目标(纹理缓存)。
void jzAndroidReleaseRenderTarget(int handle);

#endif // JZ_ANDROID_RENDER_BACKEND_H_
