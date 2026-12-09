#ifndef JZ_MAIN_THREAD_RENDER_BACKEND_H_
#define JZ_MAIN_THREAD_RENDER_BACKEND_H_
#include "JZRenderBackend.h"

#include <string>

// ==================== 业务线程(worker)侧的渲染后端 ====================
//
// 自己不画: 把 JZLayer 交给**浏览器主线程**上的 JZCanvas2DBackend 回放, 并同步等待
// 它画完再返回 (MAIN_THREAD_EM_ASM, 跨线程阻塞调用)。
//
// 为什么这样最省:
//   · 业务线程在 render() 期间阻塞 -> JZLayer 不会被并发改写, **不需要双缓冲/锁**;
//   · 两侧是同一个 wasm 实例(-pthread), 传的是堆上的 shared_ptr, 共享线性内存,
//     **不需要对 drawList 做任何序列化**(所以也没有 JZRecordBackend 这种东西);
//   · 主线程执行的仍是 JZCanvas2DBackend 本身 —— canvas 2D 只能在主线程碰 DOM,
//     而渲染逻辑/命令解释器只有一份。
//
// 前置条件:
//   1) 必须 -sPROXY_TO_PTHREAD(main() 在 worker, 同一实例共享线性内存);
//      两个独立 wasm 实例之间指针无意义;
//   2) JZDisplayDevice 的默认后端在 wasm 下必须是 JZCanvas2DBackend
//      (jzCreateRenderBackend 的 __EMSCRIPTEN__ 分支) —— 主线程就是靠它回放的;
//   3) 主线程不能反过来阻塞等业务线程(主线程只做 DOM + 回放 + 非阻塞转发事件),
//      否则两边互等会死锁。
//
// 代价: 业务线程的帧节奏被主线程的绘制时长绑定(背压), 这是同步方案的固有属性;
//       若主线程当时正忙于长任务, worker 会一起等。
//
// ⚠ 这里的 jzMain* 都是"主线程执行 asm 块 -> 调 wasm 函数"的形状, 不要在那些 wasm 函数里
//   反向再用 worker 侧的代理(如 bridgeReady) —— 在主线程上会自我代理成无限递归。
class JZMainThreadRenderBackend : public JZRenderBackend
{
public:
    explicit JZMainThreadRenderBackend(std::string canvasId);
    ~JZMainThreadRenderBackend() override;

    bool addDrawFunc(JZShaderId id, JZDrawFunc func) override { (void)id; (void)func; return false; }
    void removeDrawFunc(JZShaderId id) override { (void)id; }

    bool init(JZDisplayDevice* device, void* target,
              unsigned physicalW, unsigned physicalH) override;
    void destroy() override;
    void render(JZLayer* layer) override;

    // 立即模式回放只对"本线程独占的渲染目标"有意义; 跨线程场景暂不支持。
    void replayLayerInCurrentStream(JZLayer* layer) override { (void)layer; }

    void resizeSwapChain(unsigned physicalW, unsigned physicalH) override;
    void rebuildFonts() override;
    JZSize targetSize() const override;

    int handle() const { return m_handle; }

private:
    int m_handle = 0;
    std::string m_canvasId;
    unsigned m_w = 0;
    unsigned m_h = 0;
    float m_scale = 1.0f;
    bool m_created = false;
};

#endif // JZ_MAIN_THREAD_RENDER_BACKEND_H_
