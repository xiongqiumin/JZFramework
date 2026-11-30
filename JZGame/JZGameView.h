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
// JZGameView: 游戏宿主控件 —— 只负责场景栈切换与输入路由。
//
// 主循环/相机/精灵层/玩法更新全在 JZGameScene 内 (每个场景自己管); 本类把循环参数
// 与状态查询转发给当前场景, 方便调用方不持有场景指针也能操作。
// 场景是 JZGameView 的子控件 (JZWidget 树拥有), 只有栈顶可见/收到输入。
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
    // 场景之上的叠放顺序 (见 pushScene), 位置用 JZSelfLayout 的九宫格锚点摆放,
    // 父控件 resize 时自动跟随。
    void setDebugOverlayEnabled(bool on);
    bool debugOverlayEnabled() const;
    // 面板位置 (九宫格锚点 + 向内缩进), 默认右上角 (12,10)。
    void setDebugOverlayAnchor(JZSelfLayout::Anchor anchor, int dx = 12, int dy = 10);

    // ---- 场景栈 (传入裸指针后挂为 View 子控件, 由控件树拥有) ----
    void pushScene(JZGameScene* scene);
    void popScene();
    void replaceScene(JZGameScene* scene);
    void clearScenes();
    JZGameScene* currentScene() const;
    size_t sceneCount() const { return m_scenes.size(); }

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
    void pauseCurrent();             // 压栈: 停表 + exit + 隐藏栈顶
    void resumeCurrent();            // 出栈: 显示 + enter + 恢复循环
    JZGameScene* detachTop();        // 摘掉栈顶 (停表/exit/隐藏/延迟销毁), 不碰下层

    std::set<uint32_t> m_keys;      // 当前按下的 JZKey 键码 (数值 = Win32 VK_*)
    std::set<uint32_t> m_prevKeys;  // 上一个逻辑步的按键集合
    std::vector<JZGameScene*> m_scenes;   // 由 JZWidget 控件树拥有, 这里只记栈序
    JZWidget* m_debugPanel = nullptr;     // DebugPanel 子控件 (常保持最上层)
};

#endif // !JZ_GAME_VIEW_H_
