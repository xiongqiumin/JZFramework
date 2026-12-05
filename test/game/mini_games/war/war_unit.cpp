#include "war_unit.h"

#include "JZColor.h"
#include "JZPen.h"
#include "JZPainter.h"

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
        const int fill = (int)(w * std::max(0.0, u->hp) / u->maxHp);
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

} // namespace

WarUnit::WarUnit()
{
    createChild<WarUnitHpSprite>();
    createChild<WarUnitStarSprite>();
}

void WarArrow::onDraw(JZPainter* p) const
{
    p->setPen(JZPen(warTeamColor(team), 2));
    p->drawLine(-8, 0, 8, 0);
    p->drawLine(8, 0, 2, -4);
    p->drawLine(8, 0, 2, 4);
}
