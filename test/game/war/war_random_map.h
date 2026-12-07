#ifndef WAR_RANDOM_MAP_H_
#define WAR_RANDOM_MAP_H_

#include "war_map_config.h"

#include <cstdint>

// 随机地图 = 一张由生成器填好的 WarMapConfig。
// WarScene 之后只读 m_mapConfig 这一条路径: 加载 JSON(固定图) 和这里生成(随机图)
// 对建图 / 出兵 / 胜负判定完全等价。
WarMapConfig generateRandomWarMap(uint32_t seed);

#endif // WAR_RANDOM_MAP_H_
