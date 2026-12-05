#ifndef JZ_GAME_SPRITE_ACTION_H_
#define JZ_GAME_SPRITE_ACTION_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZAnimClip.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

// 命名播放项: 玩法用名字("attack")代替直接持有 clip 指针。
// 只描述播放参数与帧事件, 不含"能否被打断/播完切什么"——那些是玩法策略。
struct JZGAME_API JZSpriteAction
{
    std::string name;
    const JZAnimClip* clip = nullptr;   // 借用: 由 JZGameResourceManager 持有
    bool loop = false;   // 缺省不循环: 一次性动作忘了设 loop 会被当成循环, 永远播不完
    double speed = 1.0;
    std::map<int, std::string> events;   // 帧号 -> 事件名 (如攻击命中帧)
};

// 命名 clip 表; 由 JZGameResourceManager 统一持有, 精灵只借用裸指针。
class JZGAME_API JZSpriteActionSet
{
public:
    void add(const JZSpriteAction& action);
    const JZSpriteAction* find(const std::string& name) const;
    std::vector<std::string> names() const;
    bool isEmpty() const { return m_actions.empty(); }

private:
    std::vector<JZSpriteAction> m_actions;
};

#endif // JZ_GAME_SPRITE_ACTION_H_
