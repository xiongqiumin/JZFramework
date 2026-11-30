#ifndef JZ_GAME_BEHAVIOR_BOARD_H_
#define JZ_GAME_BEHAVIOR_BOARD_H_
#pragma once

#include "JZGameGlobal.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// ============================================================================
// JZBehaviorBoard: 行为树的黑板 —— 实体的"世界认知"键值表。
//
// 只存数据, 不解释玩法 —— 键名与含义由玩法层自己约定 (food / enemyId /
// homeCity / pathStep ...)。行为树只负责"控制流", 跨帧的记忆一律放这里:
// 目标 id、路径进度、攻击冷却、上次决策时间、本次要找的资源类型。
//
// 取值一律带默认值: 键不存在或类型不符返回 def, 不抛异常不断言。决策经常在
// "信息还不全"的第一帧就跑起来, 让调用方写兜底比在框架里猜更省事。
//
// 用法:
//   tree.blackboard().setInt("targetCity", 12);
//   const int64_t id = tree.blackboard().intValue("targetCity", -1);
// ============================================================================
class JZGAME_API JZBehaviorBoard
{
public:
    enum class Type { None, Bool, Int, Double, String };

    void clear();
    void remove(const std::string& key);
    bool contains(const std::string& key) const;
    Type typeOf(const std::string& key) const;
    size_t size() const;
    std::vector<std::string> keys() const;

    void setBool(const std::string& key, bool v);
    void setInt(const std::string& key, int64_t v);
    void setDouble(const std::string& key, double v);
    void setString(const std::string& key, const std::string& v);

    // 三个数值取值互相兼容 (Bool 当 0/1, Double 取整), String 不通数值。
    bool        boolValue(const std::string& key, bool def = false) const;
    int64_t     intValue(const std::string& key, int64_t def = 0) const;
    double      doubleValue(const std::string& key, double def = 0.0) const;
    std::string stringValue(const std::string& key,
                            const std::string& def = std::string()) const;

    // 数值累加 (计时/计数): 键不存在按 0 起算, 返回累加后的值。
    double addDouble(const std::string& key, double delta);

private:
    struct Value
    {
        Type type = Type::None;
        bool b = false;
        int64_t i = 0;
        double d = 0.0;
        std::string s;
    };

    const Value* find(const std::string& key) const;
    Value* findOrAdd(const std::string& key);

    std::map<std::string, Value> m_values;
};

#endif // !JZ_GAME_BEHAVIOR_BOARD_H_
