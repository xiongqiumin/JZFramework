#ifndef JZ_ANDROID_RENDER_SYNC_H_
#define JZ_ANDROID_RENDER_SYNC_H_

class JZLayer;

// ==================== 业务线程 <-> UI 线程的渲染同步 ====================
//
// 对称 wasm 的 JZMainThreadRenderBackend.cpp 的 extern "C" C 函数(jzMainCreate/
// jzMainRender/...), 但带 handle(多窗口): 业务线程提交某窗口的一帧, UI 线程
// 按 handle 取对应 Surface 回放, 同步等待。
//
// 实现在 JZAndroidJniNative.cpp(与 JNI 入口同一处, 便于共享同步原语)。
//
// 状态: 已在 Android 构建(NDK)里验证过; 本机 E:\libs\android-min 只有 SDK(打包/签名/adb), 没有 NDK —— 改这里需在带 NDK 的环境复核。

// 业务线程: 提交 handle 窗口的一帧, 阻塞直到 UI 线程回放完。
void jzAndroidSubmitFrame(int handle, JZLayer* layer);

// UI 线程(nativeFrame): 取走 pending {handle, layer} 并回放。
// 回放经 JZAndroidRenderBackend -> JNI -> Java JZCanvas2D(按 handle lock Surface)。
void jzAndroidReplayOnUiThread(void* jniEnv, int handle, JZLayer* layer);

#endif // JZ_ANDROID_RENDER_SYNC_H_
