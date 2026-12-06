#include "war_hud.h"

#include "../war_scene.h"
#include "JZColor.h"
#include "JZFont.h"
#include "JZMouseEvent.h"
#include "JZPen.h"
#include "JZPainter.h"

#include <algorithm>
#include <cstdio>

namespace {

const char* const kRecruitKeys = "ZXCVB";

JZColor teamColor(WarTeam team)
{
    return team == WarTeam::Blue
        ? JZColor(90, 170, 255) : JZColor(255, 110, 110);
}

} // namespace

WarHudWidget::WarHudWidget(WarScene* scene, JZWidget* parent)
    : JZWidget(parent), m_scene(scene)
{
}

void WarHudWidget::forwardMouse(JZMouseEvent* event)
{
    if (!event || !m_scene)
        return;
    event->setLocalPos(mapTo(m_scene, event->localPos()));
    m_scene->event(event);
}

void WarHudWidget::mousePressEvent(JZMouseEvent* event) { forwardMouse(event); }
void WarHudWidget::mouseMoveEvent(JZMouseEvent* event) { forwardMouse(event); }
void WarHudWidget::mouseReleaseEvent(JZMouseEvent* event) { forwardMouse(event); }
void WarHudWidget::wheelEvent(JZMouseEvent* event) { forwardMouse(event); }

void WarStatusHud::paintEvent(JZPainterEvent*)
{
    if (!scene())
        return;
    WarScene* s = scene();
    JZPainter p(this);
    JZFont small(14);
    JZFont title(18);
    char buf[160];

    p.fillRoundRect(12, 10, 372, 104, 8, JZColor(12, 18, 30, 218));
    p.setPen(JZPen(JZColor(64, 86, 120), 1));
    p.drawRoundRect(12, 10, 372, 104, 8);

    std::snprintf(buf, sizeof(buf), "Tile War - %s  seed %u",
                  s->m_mapConfig.name.empty() ? "custom" : s->m_mapConfig.name.c_str(),
                  s->m_seed);
    p.setFont(title);
    p.setPen(JZPen(JZColor(232, 240, 255)));
    p.drawText(26, 18, buf);
    char timeBuf[64];
    std::snprintf(timeBuf, sizeof(timeBuf), "M%d W%d D%d/7",
                  s->m_gameMonth, s->m_gameWeek, s->m_gameDay);
    p.setFont(small);
    p.setPen(JZPen(JZColor(180, 210, 240)));
    p.drawText(268, 18, timeBuf);

    const size_t blue = (size_t)s->unitCount(WarTeam::Blue);
    const size_t red = (size_t)s->unitCount(WarTeam::Red);
    const WarPlayer* bluePlayer = s->playerForTeam(WarTeam::Blue);
    const WarPlayer* redPlayer = s->playerForTeam(WarTeam::Red);
    std::snprintf(buf, sizeof(buf), "BLUE  gold %4d  units %2zu  ai:%s",
                  bluePlayer ? (int)bluePlayer->gold : 0, blue,
                  bluePlayer ? bluePlayer->strategyChoice.c_str() : "-");
    p.setPen(JZPen(teamColor(WarTeam::Blue)));
    p.drawText(26, 44, buf);
    if (redPlayer) {
        std::snprintf(buf, sizeof(buf), "RED   gold %4d  units %2zu  ai:%s",
                      (int)redPlayer->gold, red, redPlayer->strategyChoice.c_str());
        p.setPen(JZPen(teamColor(WarTeam::Red)));
        p.drawText(26, 64, buf);
    } else {
        p.setPen(JZPen(JZColor(120, 130, 150)));
        p.drawText(26, 64, "RED   none");
    }

    {
        char goal[160];
        const char* teamName = WarUnitType::teamName(s->m_victory.team);
        switch (s->m_victory.type) {
        case WarMapVictoryConfig::Type::DestroyBuilding:
            std::snprintf(goal, sizeof(goal), "GOAL %s: destroy castle %d",
                          teamName, s->m_victory.building);
            break;
        case WarMapVictoryConfig::Type::EliminateAll:
            std::snprintf(goal, sizeof(goal), "GOAL %s: eliminate all enemies", teamName);
            break;
        case WarMapVictoryConfig::Type::ReachPoint:
            std::snprintf(goal, sizeof(goal), "GOAL %s: reach (%.1f,%.1f) r%.1f",
                          teamName, s->m_victory.goal.first, s->m_victory.goal.second,
                          s->m_victory.radius);
            break;
        case WarMapVictoryConfig::Type::SurviveTime:
            std::snprintf(goal, sizeof(goal), "GOAL %s: survive %.0fs  (%.0f/%.0f)",
                          teamName, s->m_victory.seconds,
                          std::min(s->m_elapsed, s->m_victory.seconds), s->m_victory.seconds);
            break;
        }
        p.setPen(JZPen(JZColor(240, 215, 130)));
        p.drawText(26, 84, goal);
    }

    if (s->m_selectedIds.size() > 1) {
        std::snprintf(buf, sizeof(buf), "%zu units selected  (drag box / Shift click / double click)",
                      s->m_selectedIds.size());
    } else if (WarUnit* sel = s->findUnit(s->m_selectedId)) {
        std::snprintf(buf, sizeof(buf),
                      "%s  x%d  HP %d/%d  order %s  path %zu/%zu  star %d xp %.0f",
                      WarUnitType::name(sel->kind), sel->count,
                      (int)std::max(0.0, sel->hp), (int)sel->maxHp,
                      WarUnitType::orderName(sel->order),
                      sel->commandPath.empty() ? 0 : sel->commandIndex + 1,
                      sel->commandPath.size(), sel->star, sel->xp);
    } else {
        std::snprintf(buf, sizeof(buf), "no unit selected");
    }
    p.setPen(JZPen(JZColor(255, 225, 120)));
    p.drawText(26, 102, buf);
}

void WarRecruitHud::paintEvent(JZPainterEvent*)
{
    if (!scene())
        return;
    WarScene* s = scene();
    JZPainter p(this);
    JZFont small(14);

    p.setPen(JZPen(JZColor(150, 175, 210)));
    p.drawText(12, s->height() - 106,
               "R new map   Z/X/C/V/B recruit   T autopilot   left: select/drag/Shift/dblclick   "
               "edge scroll");
    p.drawText(12, s->height() - 88,
               "right: ground move / enemy attack / friend follow / mine gather   "
               "hold A/M/P + left: attack-move / move / patrol   H hold   G guard");

    p.fillRoundRect(16, s->height() - 94, s->width() - 32, 88, 10, JZColor(18, 24, 38));
    if (s->m_selectedCastle >= 0 && s->m_castles[s->m_selectedCastle].team == WarTeam::Blue) {
        const WarCastle& castle = s->m_castles[s->m_selectedCastle];
        const WarPlayer* owner = s->playerForTeam(WarTeam::Blue);
        for (int i = 0; i < (int)WarUnitKind::Hero; ++i) {
            const WarUnitKind kind = (WarUnitKind)i;
            const JZRect r = s->unitButtonRect(i);
            const int stock = castle.weekStock[i];
            const int batch = WarUnitType::growth(kind);
            const int cost = batch * WarUnitType::cost(kind);
            const bool built = WarCastleRules::hasUnitBuilding(castle, kind);
            const bool afford = built && stock >= batch && owner && owner->gold >= cost;
            p.fillRect(r.x(), r.y(), r.width(), r.height(),
                       afford ? JZColor(30, 44, 68) : JZColor(26, 30, 40));
            p.setPen(JZPen(afford ? JZColor(96, 140, 200) : JZColor(60, 66, 80), 1));
            p.drawRect(r.x(), r.y(), r.width(), r.height());
            if (!s->m_unitIcons[i].isNull())
                p.drawPixmap(s->m_unitIcons[i], r.x() + 4, r.y() + 6, 54, 54);
            p.setFont(small);
            p.setPen(JZPen(afford ? JZColor::White : JZColor(120, 128, 145)));
            p.drawText(r.x() + 64, r.y() + 14, WarUnitType::name(kind));
            char tip[64];
            if (!built)
                std::snprintf(tip, sizeof(tip), "building required");
            else
                std::snprintf(tip, sizeof(tip), "stock %d  +%d/click  %dg  key %c",
                              stock, batch, cost, kRecruitKeys[i]);
            p.setPen(JZPen(afford ? JZColor(235, 205, 120) : JZColor(110, 110, 120)));
            p.drawText(r.x() + 64, r.y() + 40, tip);
        }
    } else {
        p.setPen(JZPen(JZColor(120, 140, 170)));
        p.drawText(28, s->height() - 66, "click your castle to recruit this week's growth");
    }

    {
        const JZRect r = s->autopilotRect();
        p.fillRect(r.x(), r.y(), r.width(), r.height(),
                   s->m_autoPilot ? JZColor(30, 84, 56) : JZColor(30, 38, 52));
        p.setPen(JZPen(s->m_autoPilot ? JZColor(96, 220, 140) : JZColor(90, 100, 120), 1));
        p.drawRect(r.x(), r.y(), r.width(), r.height());
        p.setFont(small);
        p.setPen(JZPen(s->m_autoPilot ? JZColor(150, 240, 180) : JZColor::White));
        p.drawText(r.x() + 16, r.y() + 16, s->m_autoPilot ? "AUTOPILOT ON" : "AUTOPILOT OFF");
        p.setPen(JZPen(JZColor(150, 170, 200)));
        p.drawText(r.x() + 16, r.y() + 42, "delegate blue to AI   key T");
    }
}

void WarMinimapHud::paintEvent(JZPainterEvent*)
{
    if (!scene())
        return;
    JZPainter p(this);
    scene()->drawMinimap(&p);
}

void WarOverlayHud::paintEvent(JZPainterEvent*)
{
    if (!scene())
        return;
    WarScene* s = scene();
    JZPainter p(this);
    if (s->m_dragSelecting) {
        const int x0 = std::min(s->m_dragStartScreen.x(), s->m_dragCurrentScreen.x());
        const int y0 = std::min(s->m_dragStartScreen.y(), s->m_dragCurrentScreen.y());
        const int x1 = std::max(s->m_dragStartScreen.x(), s->m_dragCurrentScreen.x());
        const int y1 = std::max(s->m_dragStartScreen.y(), s->m_dragCurrentScreen.y());
        p.fillRect(x0, y0, x1 - x0, y1 - y0, JZColor(120, 190, 255, 40));
        p.setPen(JZPen(JZColor(120, 190, 255), 1));
        p.drawRect(x0, y0, x1 - x0, y1 - y0);
    }
    if (s->m_finished) {
        p.fillRect(s->width() / 2 - 180, s->height() / 2 - 46, 360, 92,
                   JZColor(8, 12, 22, 220));
        p.setPen(JZPen(teamColor(s->m_winner), 2));
        p.drawRect(s->width() / 2 - 180, s->height() / 2 - 46, 360, 92);
        JZFont big(28);
        p.setFont(big);
        p.setPen(JZPen(JZColor::White));
        char win[64];
        std::snprintf(win, sizeof(win), "%s VICTORY", WarUnitType::teamName(s->m_winner));
        p.drawText(s->width() / 2 - 120, s->height() / 2 - 22, win);
        JZFont small(14);
        p.setFont(small);
        p.drawText(s->width() / 2 - 120, s->height() / 2 + 14, "Press R to restart");
    }
}
