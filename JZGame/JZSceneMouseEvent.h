#ifndef JZ_GAME_SCENE_MOUSE_EVENT_H_
#define JZ_GAME_SCENE_MOUSE_EVENT_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZMouseEvent.h"   // JZMouseEvent::Button 等常量
#include "JZPoint.h"

#include <cstdint>

// ============================================================================
// JZSceneMouseEvent: 场景坐标的鼠标事件 (等价 Qt 的 QGraphicsSceneMouseEvent)。
//
// JZGameScene 把控件级的 JZMouseEvent 经相机换算后, 用它交给 sceneMouseXxxEvent():
//   * scenePos / lastScenePos —— **场景(世界)坐标**, 玩法命中用它 (QGraphicsSceneMouseEvent::scenePos)
//   * screenPos / lastScreenPos —— 控件本地(屏幕)坐标, HUD 命中用它 (::screenPos)
//   * buttons —— 当前按住的按钮位掩码 (1 << JZMouseEvent::Button), 与 button(触发本事件的按钮) 区分
//   * source —— 原始控件事件; 只有它才能 accept()/ignore() (影响是否继续向父控件冒泡)
//
// 只放数据: 不用继承 JZEvent, 因为派发入口仍是控件级的 mousePressEvent(JZMouseEvent*),
// 这里的对象只是"换算结果 + 只读快照"。
// ============================================================================
struct JZGAME_API JZSceneMouseEvent
{
    JZPoint scenePos;        // 场景(世界)坐标
    JZPoint screenPos;       // 控件本地(屏幕)坐标
    JZPoint lastScenePos;    // 上一个事件的场景坐标 (拖拽算增量用)
    JZPoint lastScreenPos;

    int button = 0;              // 触发本事件的按钮 (JZMouseEvent::Button)
    uint32_t buttons = 0;        // 当前按住的按钮位掩码 (1 << Button)
    int wheelDelta = 0;          // 本次滚轮增量 (120 = 一格)
    uint32_t modifiers = 0;      // JZKeyEvent::Modifier 位组合

    JZMouseEvent* source = nullptr;   // 原始控件事件 (accept()/ignore() 用它)
};

#endif // !JZ_GAME_SCENE_MOUSE_EVENT_H_
