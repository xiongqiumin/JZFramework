#ifndef WAR_HUD_H_
#define WAR_HUD_H_

#include "JZWidget.h"

class JZMouseEvent;
class JZPainterEvent;
class WarScene;

// HUD 控件基类: 鼠标事件转发给 WarScene, 保持原来的场景输入语义。
class WarHudWidget : public JZWidget
{
public:
    WarHudWidget(WarScene* scene, JZWidget* parent);

protected:
    WarScene* scene() const { return m_scene; }
    void forwardMouse(JZMouseEvent* event);

    void mousePressEvent(JZMouseEvent* event) override;
    void mouseMoveEvent(JZMouseEvent* event) override;
    void mouseReleaseEvent(JZMouseEvent* event) override;
    void wheelEvent(JZMouseEvent* event) override;

private:
    WarScene* m_scene = nullptr;
};

class WarStatusHud : public WarHudWidget
{
public:
    using WarHudWidget::WarHudWidget;
protected:
    void paintEvent(JZPainterEvent* event) override;
};

class WarRecruitHud : public WarHudWidget
{
public:
    using WarHudWidget::WarHudWidget;
protected:
    void paintEvent(JZPainterEvent* event) override;
};

class WarMinimapHud : public WarHudWidget
{
public:
    using WarHudWidget::WarHudWidget;
protected:
    void paintEvent(JZPainterEvent* event) override;
};

class WarOverlayHud : public WarHudWidget
{
public:
    using WarHudWidget::WarHudWidget;
protected:
    void paintEvent(JZPainterEvent* event) override;
};

#endif // WAR_HUD_H_
