#include "JZBehaviorBoard.h"

void JZBehaviorBoard::clear()
{
    m_values.clear();
}

void JZBehaviorBoard::remove(const std::string& key)
{
    m_values.erase(key);
}

bool JZBehaviorBoard::contains(const std::string& key) const
{
    return m_values.find(key) != m_values.end();
}

JZBehaviorBoard::Type JZBehaviorBoard::typeOf(const std::string& key) const
{
    const Value* v = find(key);
    return v ? v->type : Type::None;
}

size_t JZBehaviorBoard::size() const
{
    return m_values.size();
}

std::vector<std::string> JZBehaviorBoard::keys() const
{
    std::vector<std::string> out;
    out.reserve(m_values.size());
    for (const auto& it : m_values)
        out.push_back(it.first);
    return out;
}

void JZBehaviorBoard::setBool(const std::string& key, bool v)
{
    Value* slot = findOrAdd(key);
    slot->type = Type::Bool;
    slot->b = v;
    slot->i = v ? 1 : 0;
    slot->d = v ? 1.0 : 0.0;
}

void JZBehaviorBoard::setInt(const std::string& key, int64_t v)
{
    Value* slot = findOrAdd(key);
    slot->type = Type::Int;
    slot->i = v;
    slot->b = (v != 0);
    slot->d = (double)v;
}

void JZBehaviorBoard::setDouble(const std::string& key, double v)
{
    Value* slot = findOrAdd(key);
    slot->type = Type::Double;
    slot->d = v;
    slot->i = (int64_t)v;
    slot->b = (v != 0.0);
}

void JZBehaviorBoard::setString(const std::string& key, const std::string& v)
{
    Value* slot = findOrAdd(key);
    slot->type = Type::String;
    slot->s = v;
}

bool JZBehaviorBoard::boolValue(const std::string& key, bool def) const
{
    const Value* v = find(key);
    if (!v || v->type == Type::String)
        return def;
    return v->b;
}

int64_t JZBehaviorBoard::intValue(const std::string& key, int64_t def) const
{
    const Value* v = find(key);
    if (!v || v->type == Type::String)
        return def;
    return v->i;
}

double JZBehaviorBoard::doubleValue(const std::string& key, double def) const
{
    const Value* v = find(key);
    if (!v || v->type == Type::String)
        return def;
    return v->d;
}

std::string JZBehaviorBoard::stringValue(const std::string& key,
                                        const std::string& def) const
{
    const Value* v = find(key);
    if (!v || v->type != Type::String)
        return def;
    return v->s;
}

double JZBehaviorBoard::addDouble(const std::string& key, double delta)
{
    const double next = doubleValue(key, 0.0) + delta;
    setDouble(key, next);
    return next;
}

const JZBehaviorBoard::Value* JZBehaviorBoard::find(const std::string& key) const
{
    auto it = m_values.find(key);
    return it == m_values.end() ? nullptr : &it->second;
}

JZBehaviorBoard::Value* JZBehaviorBoard::findOrAdd(const std::string& key)
{
    return &m_values[key];
}
