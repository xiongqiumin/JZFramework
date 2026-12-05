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

} // namespace

void WarArrow::onDraw(JZPainter* p) const
{
    p->setPen(JZPen(warTeamColor(team), 2));
    p->drawLine(-8, 0, 8, 0);
    p->drawLine(8, 0, 2, -4);
    p->drawLine(8, 0, 2, 4);
}
