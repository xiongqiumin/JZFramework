#include "war_unit.h"

#include "JZColor.h"
#include "JZFont.h"
#include "JZPen.h"
#include "JZPainter.h"

#include <cstdio>

namespace {

JZColor warTeamColor(WarTeam team)
{
    return team == WarTeam::Blue
        ? JZColor(90, 170, 255) : JZColor(255, 110, 110);
}

const WarUnit* hudUnit(const JZSprite& sprite)
{
    return static_cast<const WarUnit*>(sprite.parent());
}

// 血条与星级是单位子树的一部分: z 只在兄弟间排序, 整体跟随单位 z。
class WarUnitHpSprite : public JZSprite
{
public:
    WarUnitHpSprite()
    {
        width = 36;
        height = 4;
        y = -26;
        z = 1;
    }

protected:
    void onDraw(JZPainter* p) const override
    {
        const WarUnit* u = hudUnit(*this);
        if (!u || u->dead || u->maxHp <= 0)
            return;
        const int w = (int)width;
        const int h = (int)height;
        p->fillRect(-w / 2, 0, w, h, JZColor(16, 20, 30));
        const double total = u->count > 0 ? (double)(u->count - 1) * u->maxHp + u->hp : 0.0;
        const double full = (double)u->startCount * u->maxHp;
        const int fill = full > 0 ? (int)(w * std::max(0.0, total) / full) : 0;
        if (fill > 0)
            p->fillRect(-w / 2, 0, fill, h, warTeamColor(u->team));
    }
};

class WarUnitStarSprite : public JZSprite
{
public:
    WarUnitStarSprite()
    {
        width = 24;
        height = 5;
        y = -34;
        z = 2;
    }

protected:
    void onDraw(JZPainter* p) const override
    {
        const WarUnit* u = hudUnit(*this);
        if (!u || u->dead)
            return;
        for (int s = 0; s < u->star; ++s)
            p->fillRect(-12 + s * 9, 0, 6, 5, JZColor(255, 220, 90));
    }
};

// 右下小方格: H3 风格的生物数量徽标。
class WarUnitCountSprite : public JZSprite
{
public:
    WarUnitCountSprite()
    {
        width = 22;
        height = 18;
        x = 12;
        y = 10;
        z = 3;
    }

protected:
    void onDraw(JZPainter* p) const override
    {
        const WarUnit* u = hudUnit(*this);
        if (!u || u->dead || u->count <= 0)
            return;
        p->fillRect(0, 0, (int)width, (int)height, JZColor(10, 14, 24, 220));
        p->setPen(JZPen(warTeamColor(u->team), 1));
        p->drawRect(0, 0, (int)width, (int)height);
        JZFont font(12);
        p->setFont(font);
        p->setPen(JZPen(JZColor::White));
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d", u->count);
        p->drawText(3, 3, buf);
    }
};

} // namespace

WarUnit::WarUnit()
{
    createChild<WarUnitHpSprite>();
    createChild<WarUnitStarSprite>();
    createChild<WarUnitCountSprite>();
}

void WarArrow::onDraw(JZPainter* p) const
{
    p->setPen(JZPen(warTeamColor(team), 2));
    p->drawLine(-8, 0, 8, 0);
    p->drawLine(8, 0, 2, -4);
    p->drawLine(8, 0, 2, 4);
}
