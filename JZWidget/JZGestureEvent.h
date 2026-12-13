#ifndef JZ_GESTURE_EVENT_H_
#define JZ_GESTURE_EVENT_H_
#include "JZEvent.h"
#include "JZPoint.h"
#include "JZPointF.h"   // 位移/速度用浮点: 高密度屏上一次 onScroll 的增量常 < 1 像素,
                        // 取整会被抹成 0(拖动"动不动跑")

// 挂在 JZEvent_user 之后, 不占用 JZCore 的预定义枚举 (与 JZImeEvent 同一约定)
enum {
    JZEvent_gesture = JZEvent_user + 4,
};

// ==================== 手势事件 (等价 Qt 的 QGestureEvent / Qt::GestureType) ====================
// 由**平台识别器**产出 (Android = GestureDetector + ScaleGestureDetector; 将来 Win32 可以是
// WM_GESTURE, iOS 是 UIGestureRecognizer), 经 JZWindow::dispatchGesture 按位置命中控件后
// 投递给控件树 —— 与鼠标事件同一个分发语义 (命中测试 + 父链冒泡), 但**不抢焦点、不改悬停态**。
//
// 为什么是 JZEvent 而不是 JZWidget::nativeEvent:
//   nativeEvent 是"**未翻译的原生消息**"入口, 只能在拥有平台窗口的那个线程上同步调用
//   (返回值 = 平台要不要继续处理)。而手势是识别之后的**高层语义**:
//     · 它要跨线程投递 (Android 在 UI 线程识别, 控件状态在逻辑线程);
//     · 它要能被控件重写 / 事件过滤器拦截 / 沿父链冒泡 —— 那正是 event() 这条链的职责。
//   把 GestureDetector 的回调硬塞进 nativeEvent, 等于把语义当原始消息: 异步投递之后
//   "返回 true 表示已处理"这半个契约直接失效。
//
// 坐标口径与鼠标事件一致: globalPos = 屏幕逻辑坐标 (Android 后端的 deviceScale 恒为 1,
// 所以就是 View 的物理像素); localPos 在命中分发时回填为相对目标控件左上角。
//
// 表态 (同键盘/IME): 构造时默认 **ignore**, 控件处理了才 accept; 没人 accept 就继续沿
// 父链向上, 让外层容器 (如滚动区) 接。
class JZFRAMEWORK_API JZGestureEvent : public JZEvent
{
public:
    // 手势种类 (Qt 的 Qt::GestureType 子集; 平台能识别多少就报多少)
    enum GestureType {
        Tap,          // 单击确认 (抬手后确认不是双击)
        DoubleTap,    // 双击
        LongPress,    // 长按
        Pan,          // 拖动中 (连续事件; translation 是相对上一次的增量)
        Fling,        // 甩动结束 (translation = 整段位移, velocity = 抬手速度)
        Pinch,        // 双指缩放 (scale = 相对手势开始的累计倍数, 1.0 = 未缩放)
    };

    // 手势阶段 (同 Qt 的 Qt::GestureState)。Tap/DoubleTap/LongPress/Fling 是一次性手势,
    // 一律只报 Finished; Pan/Pinch 会先 Started, 中间若干 Updated, 最后 Finished。
    enum GestureState {
        Started,
        Updated,
        Finished,
        Cancelled,
    };

    // state 默认 Finished: 一次性手势只报一个状态
    JZGestureEvent(GestureType type, const JZPoint& globalPos,
                   GestureState state = Finished, int pointerCount = 1);

    GestureType gestureType() const { return m_gestureType; }
    GestureState state() const { return m_state; }
    int pointerCount() const { return m_pointerCount; }   // 按下手指数 (Pinch 至少 2)

    const JZPoint& globalPos() const { return m_globalPos; }
    const JZPoint& localPos() const { return m_localPos; }
    void setLocalPos(const JZPoint& p) { m_localPos = p; }   // 分发层命中测试后回填

    // 位移 (逻辑像素): Pan = 本段增量, Fling = 整段位移; 其余手势为 (0,0)。
    // 用浮点是必须的 —— 高密度屏上一次 onScroll 的增量常小于 1 像素, 取整会被抹成 0。
    const JZPointF& translation() const { return m_translation; }
    void setTranslation(const JZPointF& v) { m_translation = v; }

    // 抬手速度 (逻辑像素/秒), 只有 Fling 有意义
    const JZPointF& velocity() const { return m_velocity; }
    void setVelocity(const JZPointF& v) { m_velocity = v; }

    // 缩放倍数 (1.0 = 未缩放), 只有 Pinch 有意义
    float scale() const { return m_scale; }
    void setScale(float v) { m_scale = v; }

    // 旋转角度 (度, 顺时针为正)。Android 没有内置的旋转识别器(RotationGestureDetector 要自己写),
    // 所以 Android 后端不产出; 保留字段给将来 Win32 WM_GESTURE / iOS UIRotationGestureRecognizer。
    float rotation() const { return m_rotation; }
    void setRotation(float deg) { m_rotation = deg; }

private:
    GestureType m_gestureType;
    GestureState m_state;
    int m_pointerCount = 1;
    JZPoint m_globalPos;
    JZPoint m_localPos;
    JZPointF m_translation;
    JZPointF m_velocity;
    float m_scale = 1.0f;
    float m_rotation = 0.0f;
};

#endif // JZ_GESTURE_EVENT_H_
