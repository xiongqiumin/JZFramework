#include "JZSpriteAction.h"

void JZSpriteActionSet::add(const JZSpriteAction& action)
{
    if (action.name.empty() || !action.clip)
        return;
    for (JZSpriteAction& a : m_actions) {
        if (a.name == action.name) {
            a = action;
            return;
        }
    }
    m_actions.push_back(action);
}

const JZSpriteAction* JZSpriteActionSet::find(const std::string& name) const
{
    for (const JZSpriteAction& a : m_actions)
        if (a.name == name)
            return &a;
    return nullptr;
}

std::vector<std::string> JZSpriteActionSet::names() const
{
    std::vector<std::string> out;
    out.reserve(m_actions.size());
    for (const JZSpriteAction& a : m_actions)
        out.push_back(a.name);
    return out;
}
