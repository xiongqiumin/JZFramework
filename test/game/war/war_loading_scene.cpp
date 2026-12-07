#include "war_loading_scene.h"
#include "war_scene.h"

#include "JZColor.h"
#include "JZFont.h"
#include "JZGameView.h"
#include "JZPainter.h"
#include "JZPen.h"
#include "JZRect.h"
#include "JZTimer.h"

#include <algorithm>
#include <string>

namespace {
// 两步之间隔 30ms: 渲染定时器约 16ms 一帧, 进度条能真正画出来,
// 又不会把 4 步加载拖成几秒。
const int kStepDelayMs = 30;
const int kFinishDelayMs = 80;
}

WarLoadingScene::WarLoadingScene(std::function<WarScene*()> factory)
    : m_factory(std::move(factory))
{
}

WarLoadingScene::~WarLoadingScene()
{
    // 正常完成前 m_war 已交给 JZGameView; 中途退出/隐藏则由这里回收。
    delete m_war;
}

void WarLoadingScene::onShow()
{
    m_step = 0;
    m_elapsed = 0;
    m_done = false;
    setFocus();

    if (!m_war && m_factory)
        m_war = m_factory();
    JZTimer::singleShot(kStepDelayMs, this, [this] { loadNext(); });
}

void WarLoadingScene::loadNext()
{
    if (m_done || !m_war)
        return;

    // 单步可能阻塞几百 ms; 停掉本场景定时器, 免得恢复时被算成逻辑落后。
    pause();
    const bool ok = m_war->loadNextStep();
    resume();
    if (!ok) {
        m_done = true;      // 致命错误已由 WarScene 报出并请求退出
        return;
    }
    ++m_step;

    if (m_war->loadFinished()) {
        m_done = true;
        JZGameView* v = view();
        WarScene* war = m_war;
        m_war = nullptr;    // 所有权交给 view, 析构里不能再删
        JZTimer::singleShot(kFinishDelayMs, v, [v, war]() {
            v->replaceScene(war);
        });
        return;
    }
    JZTimer::singleShot(kStepDelayMs, this, [this] { loadNext(); });
}

void WarLoadingScene::update(double dt)
{
    m_elapsed += dt;
}

void WarLoadingScene::renderBackground(JZPainter* p)
{
    const int w = width(), h = height();
    p->fillRect(0, 0, w, h, JZColor(14, 18, 30));

    JZFont title(34);
    p->setFont(title);
    p->setPen(JZPen(JZColor::White));
    p->drawText(w / 2 - 150, h / 2 - 86, "Tile War");

    const std::string dots(1 + ((int)(m_elapsed * 2) % 3), '.');
    JZFont sub(16);
    p->setFont(sub);
    p->setPen(JZPen(JZColor(150, 190, 235)));
    p->drawText(w / 2 - 150, h / 2 - 48,
                (std::string("Loading resources") + dots).c_str());

    const int barX = w / 2 - 180, barY = h / 2, barW = 360, barH = 14;
    p->fillRect(JZRect(barX, barY, barW, barH), JZColor(32, 40, 58));
    const int filled = barW * std::min(m_step, WarScene::loadStepCount()) /
                       WarScene::loadStepCount();
    if (filled > 0)
        p->fillRect(JZRect(barX, barY, filled, barH), JZColor(90, 170, 255));
    p->setPen(JZPen(JZColor(80, 100, 130), 1));
    p->drawRect(barX, barY, barW, barH);

    JZFont small(14);
    p->setFont(small);
    p->setPen(JZPen(JZColor(175, 190, 215)));
    const char* label = m_step < WarScene::loadStepCount()
        ? WarScene::loadStepName(m_step) : "完成";
    p->drawText(barX, barY + 30, label);
}
