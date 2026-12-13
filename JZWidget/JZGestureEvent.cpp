#include "JZGestureEvent.h"

JZGestureEvent::JZGestureEvent(GestureType type, const JZPoint& globalPos,
                               GestureState state, int pointerCount)
    : JZEvent(JZEvent_gesture)
    , m_gestureType(type)
    , m_state(state)
    , m_pointerCount(pointerCount)
    , m_globalPos(globalPos)
{
    // 与键盘/IME 同一约定: 默认"没人处理", 控件处理了才 accept —— 于是没人接的手势
    // 会继续沿父链向上(外层滚动区等), 而不是被第一个命中的控件静默吃掉。
    ignore();
}
