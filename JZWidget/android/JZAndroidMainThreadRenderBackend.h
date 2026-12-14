#ifndef JZ_ANDROID_MAIN_THREAD_RENDER_BACKEND_H_
#define JZ_ANDROID_MAIN_THREAD_RENDER_BACKEND_H_
#include "JZRenderBackend.h"

// ==================== 业务线程侧的渲染后端 (Android) ====================
//
// 完全对称 browser/JZMainThreadRenderBackend: 自己不画, 把 JZLayer 交给 **UI 线程**
// 的 JZAndroidRenderBackend 回放, 并**同步等待**它画完。
//
// 为什么这样最省(与 wasm 一致):
//   · 业务线程在 render() 期间阻塞 -> JZLayer 不会被并发改写, 不需要双缓冲/锁;
//   · 两侧是同一个进程, 传的是 JZLayer* 堆指针, 不需要对 drawList 序列化;
//   · UI 线程只做 Canvas 回放 + 输入, 不跑事件循环 —— 与浏览器主线程同款。
//
// 代价: 业务线程帧节奏被 UI 线程的绘制时长绑定(背压), 这是同步方案的固有属性。
//
// 状态: 已在 Android 构建(NDK)里验证过; 本机 鏈満 Android SDK 鐜 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。
class JZAndroidMainThreadRenderBackend : public JZRenderBackend
{
public:
    JZAndroidMainThreadRenderBackend();
    ~JZAndroidMainThreadRenderBackend() override;

    bool addDrawFunc(JZShaderId id, JZDrawFunc func) override { (void)id; (void)func; return false; }
    void removeDrawFunc(JZShaderId id) override { (void)id; }

    bool init(JZDisplayDevice* device, void* target,
              unsigned physicalW, unsigned physicalH) override;
    void destroy() override;
    void render(JZLayer* layer) override;
    void replayLayerInCurrentStream(JZLayer* layer) override { (void)layer; }

    void resizeSwapChain(unsigned physicalW, unsigned physicalH) override;
    void rebuildFonts() override;
    JZSize targetSize() const override;

    void setHandle(int h) { m_handle = h; }
    int handle() const { return m_handle; }

private:
    int m_handle = 0;
    unsigned m_w = 0;
    unsigned m_h = 0;
    float m_scale = 1.0f;
    bool m_created = false;
};

#endif // JZ_ANDROID_MAIN_THREAD_RENDER_BACKEND_H_
