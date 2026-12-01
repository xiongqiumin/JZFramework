#ifndef JZ_GAME_VIEW_H_
#define JZ_GAME_VIEW_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZWidget.h"
#include "JZKeyEvent.h"
#include "JZShowEvent.h"
#include "JZGameScene.h"

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

// ============================================================================
// JZGameView: 游戏宿主控件 —— 负责场景页表/返回栈切换与输入路由。
//
// 主循环/相机/精灵层/玩法更新全在 JZGameScene 内 (每个场景自己管); 本类把循环参数
// 与状态查询转发给当前场景, 方便调用方不持有场景指针也能操作。
// 场景是 JZGameView 的子控件 (JZWidget 树拥有), 页表像 JZStackedWidget, 只有当前页可见/收到输入。
// ============================================================================
class JZGAME_API JZGameView : public JZWidget
{
public:
    explicit JZGameView(JZWidget* parent = nullptr);
    ~JZGameView() override;

    JZ_DISABLE_COPY(JZGameView)

    // ---- 转发到当前场景 ----
    void startLoop();
    void setLogicInterval(int ms);
    int  logicInterval() const;
    void setMaxCatchUp(int frames);
    int  maxCatchUp() const;
    void setMaxFramesPerWake(int frames);   // 补帧分批: 单次唤醒最多补几帧 (默认 4)
    int  maxFramesPerWake() const;
    void setRenderInterval(int ms);
    int  renderInterval() const;
    // false = 窗口目标 IMMEDIATELY, 主循环不再等 60Hz 刷新 (可能撕裂)。
    void setVSyncEnabled(bool enabled);
    void restartLogic();
    void stopLogic();
    bool logicActive() const;
    const std::string& errorMessage() const;
    double animTime() const;
    double animDelta() const;
    float fps() const;
    float peakFps() const;

    // ---- Debug overlay (一个子控件, 默认关闭) ----
    // 文本来自当前场景 debugText()。面板是 View 的一个子控件, 靠 raise() 保持在
    // 场景之上的叠放顺序 (见 showScene), 位置用 JZSelfLayout 的九宫格锚点摆放,
    // 父控件 resize 时自动跟随。
    void setDebugOverlayEnabled(bool on);
    bool debugOverlayEnabled() const;
    // 面板位置 (九宫格锚点 + 向内缩进), 默认右上角 (12,10)。
    void setDebugOverlayAnchor(JZSelfLayout::Anchor anchor, int dx = 12, int dy = 10);

    // ---- 场景页 (对齐 JZStackedWidget: 页面归 View 所有, 同一时刻只显示 currentScene) ----
    // addScene: 只注册并接管所有权, **不显示、不 enter**; 显示由 push/switchTo 决定。
    // 同一指针重复 add 视为失败 (忽略), 不会注册两份。
    void addScene(JZGameScene* scene);
    // removeScene: 从页表和返回栈移除, pause+exit 后 deleteLater (唯一会销毁页面的入口)。
    // 删的是当前页时, 自动显示返回栈顶; 返回栈为空则显示相邻页。
    void removeScene(JZGameScene* scene);
    void removeScene(int index);

    // push: 打开并压入返回栈。
    //   · 未注册 -> 先 addScene
    //   · 已在返回栈 -> 不允许 push (忽略; 用 switchTo 回到它)
    //   · 已注册但不在栈 (被 pop 的常驻页) -> 重新压栈, 复用原实例
    void pushScene(JZGameScene* scene);
    // pop: 弹出返回栈顶并显示下一层。栈顶场景 retainOnPop()==true 时只 pause/hide,
    // 否则 pause+exit+从页表移除+deleteLater。返回栈只剩一页时 public pop 无操作。
    void popScene();

    // switchTo: 目标是返回栈里的页 -> 连续 pop 到它 (中间页按 pop 的保留规则处理);
    // 目标不在栈里 -> 先 pop 当前栈顶, 再 push 目标 (未注册则先 add)。会修改返回栈。
    void switchTo(JZGameScene* scene);
    void switchTo(int index);

    // 兼容旧接口: add + push 新页, 再把旧当前页 removeScene (旧页延迟销毁)。
    void replaceScene(JZGameScene* scene);
    void clearScenes();

    JZGameScene* currentScene() const;
    int currentIndex() const { return m_current; }        // 页表下标, -1 = 无
    JZGameScene* scene(int index) const;
    int indexOfScene(JZGameScene* scene) const;
    size_t sceneCount() const { return m_scenes.size(); }  // 已注册页数 (同 QStackedWidget::count)
    size_t stackCount() const { return m_stack.size(); }   // 返回栈深度
    bool canPopScene() const { return m_stack.size() > 1; }

    // ---- 输入 (本类持有键集合, 场景经 view() 查询) ----
    bool isKeyDown(uint32_t key) const;
    const std::set<uint32_t>& keysDown() const { return m_keys; }
    bool justPressed(uint32_t key) const;
    bool justReleased(uint32_t key) const;
    void snapshotKeys() { m_prevKeys = m_keys; }   // 由场景在逻辑步末调用

protected:
    virtual void resetGame() {}
    void showEvent(JZShowEvent* event) override;
    void resizeEvent(JZResizeEvent* event) override;
    void keyPressEvent(JZKeyEvent* event) override;
    void keyReleaseEvent(JZKeyEvent* event) override;
    void focusOutEvent(JZEvent* event) override;   // 失焦清键, 避免按键卡住

private:
    void showScene(JZGameScene* scene, bool resumeExisting);  // 显示 + 首次 enter / 之后 resume
    void hideScene(JZGameScene* scene);                       // pause + 隐藏 (不 exit)
    void removeFromStack(JZGameScene* scene);
    int stackIndexOf(JZGameScene* scene) const;
    // 弹掉返回栈顶 (不负责显示下一层): force=false 时栈底不弹;
    // 按 retainOnPop 决定保留还是 destroy (pause+exit+remove+deleteLater)。
    void dropStackTop(bool force);

    std::set<uint32_t> m_keys;      // 当前按下的 JZKey 键码 (数值 = Win32 VK_*)
    std::set<uint32_t> m_prevKeys;  // 上一个逻辑步的按键集合
    std::vector<JZGameScene*> m_scenes;   // 页表: 顺序固定, 不因 push/pop 删除 (QStackedWidget pages)
    std::vector<JZGameScene*> m_stack;    // 返回栈: push/pop 只改这里; 页面实例复用 (Android back stack)
    std::set<JZGameScene*> m_entered;     // enter() 只调一次, pop/switchTo 回来只 resume
    int m_current = -1;                   // 当前显示页在 m_scenes 的下标
    JZWidget* m_debugPanel = nullptr;     // DebugPanel 子控件 (常保持最上层)
};

#endif // !JZ_GAME_VIEW_H_
