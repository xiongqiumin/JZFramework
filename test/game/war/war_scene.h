#ifndef WAR_SCENE_H_
#define WAR_SCENE_H_

#include "JZGameScene.h"
#include "JZGameResourceManager.h"
#include "JZCore/JZEvent.h"
#include "JZCore/JZEventLoop.h"
#include "JZJson/JZJson.h"
#include "JZSprite.h"
#include "JZParticle.h"
#include "JZAnimatedSprite.h"
#include "JZSpriteLayer.h"
#include "JZSpriteAction.h"
#include "JZBehaviorTree.h"
#include "JZUtilityAI.h"
#include "JZTileMap.h"
#include "JZTilePathFinder.h"
#include "JZPixmap.h"

#include "unit_local_path.h"   // 局部寻路 (与 test_game_path_cross 共用同一份实现)
#include "war_castle.h"
#include "war_skills.h"
#include "war_stats.h"        // 玩法数据: CSV 兵种/技能/升星 + Buff
#include "war_unit.h"         // 兵种类型 + 运行时单位实体
#include "war_map_config.h"
#include "war_player.h"
#include "war_unit_types.h"
#include "war_command.h"
#include "check/war_path_check.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

class JZMouseEvent;
struct JZSceneMouseEvent;
class WarEnvServer;
class WarUnitAi;
class WarUnitStrategy;
class WarStatusHud;
class WarRecruitHud;
class WarMinimapHud;
class WarOverlayHud;

// 网络线程 post 给 WarScene 的自定义事件 (type >= JZEvent_user 才进 customEvent)。
// 只作跨线程传输载体: customEvent 里把内容拷到普通结构体, 框架随后 delete 事件对象。
enum { WarEnvEvent_Type = JZEvent_user + 30 };

class WarEnvEvent : public JZEvent
{
public:
    enum Kind { Start, Reset, State, Policy, End };
    WarEnvEvent(Kind kind, int seq, unsigned int seed = 0);
    void setData(const Json::Value& d) { data = d; }

    Kind kind;
    int seq;
    unsigned int seed;
    Json::Value data;
    Json::Value* result = nullptr;   // 游戏线程处理后填入 reply, 网络线程 postEventAndWait 后统一发出
};

// ============================================================================
// 方格冒险沙盘 (H3 大地图形制, 演示用最小闭环):
//   * 地图统一由 WarMapConfig 描述: 不给 JSON 时由 war_random_map 生成一张随机图,
//     语义/城堡/单位/胜负走同一条路径 (河/桥/道路/金矿每局重生成, 城堡固定)
//   * 语义图 (草/路/河) 经 JZTileAutoTiler 按四邻掩码自动选砖; 素材取自 H3 DEF
//   * 双方城堡 + 4 座金矿资源建筑 (相邻占领, 每秒产出)
//   * 出兵要钱: Z/X/C/V/B 或点底部按钮招募 (扣金), 红方 AI 自动招募
//   * 命令参考星际: M 移动(不攻击) / A 进攻移动(沿途打, 没敌继续走) /
//     P 巡逻(沿途打, 没敌继续巡逻) / G 待机(打附近, 超范围回原位) /
//     H 原地不动(不移动, 只打射程内) / 点敌人=攻击指定目标 / 点敌城=A 过去
//   * 单位 = war_unit.* 的实体/数据/行为; 城堡 = war_castle.* 的状态/规则/渲染;
//     行为树按 order 选择目标, WarScene 只负责精灵生命周期、输入、渲染与结算。
// ============================================================================
class WarScene : public JZGameScene
{
public:
    // 兵种/阵营/指令与运行时单位定义见 war_unit.h / war_unit_types.h。


    WarScene();     // 构造不做重活; 素材由 WarLoadingScene 分步 loadNextStep()

    // ---- 分步加载 (WarLoadingScene 驱动) ----
    // 每步之间回到事件循环, 让加载画面能绘制进度; 全部完成返回 true。
    static int loadStepCount() { return 4; }
    static const char* loadStepName(int step);
    bool loadNextStep();                     // true=本步成功, false=致命错误
    bool loadFinished() const { return m_loadStep >= loadStepCount(); }

    // --auto 启动时自动开托管 (和 MarioScene::setAutoMode 同一个约定)
    void setAutoMode(bool on) { m_autoPilot = on; }
    // --test 启动: 跑 war/check 下的寻路用例, 跑完打印 PASS/FAIL 并退出程序。
    // caseFilter 为逗号分隔的通配符, 对应 check/cases.jsonl 里的 name。
    void setCheckMode(bool on, const std::string& caseFilter = std::string())
    {
        m_checkMode = on;
        m_checkCaseFilter = caseFilter;
    }
    // 概念层 API (不接 HUD): 合兵/分兵。
    bool mergeStacks(int targetId, int sourceId);
    bool splitStack(int unitId);
    // 冒烟验证: 跑到 ~2s 时抓一帧落盘 (与 mario/fruit 同一约定)
    void setShotPath(const std::string& path) { m_shotPath = path; }
    // 不给路径 = 随机地图; 给 JSON = 固定地图。
    void setMapConfigPath(const std::string& path) { m_mapConfigPath = path; }
    // RL 环境服务: 启动后场景时间由 step 命令推进, 键盘输入不再生效。
    void setEnvServer(bool on, int port = 8765, int waitMs = 30000);

    void onShow() override;
    void onHide() override;
    void update(double dt) override;
    void renderBackground(JZPainter* p) override;
    void renderWorld(JZPainter* p) override;
    void renderHud(JZPainter* p) override;
    std::string debugText() const override;

    // 点地命令由按住的修饰键决定: A=AttackMove / M=Move / P=Patrol。
    enum class PointCommand { None, Move, AttackMove, Patrol };
    PointCommand heldPointCommand() const;

    // 统一命令入口: 键鼠/HUD/AI/环境服务/固定图都把 WarCommand 交给这里,
    // 由场景按 typeName 分发到具体的 orderXxx / recruit / merge 等操作。
    bool executeCommand(const WarCommand& cmd, std::string* error = nullptr);
    // 格坐标 -> 世界坐标 (格左上角), 下发方用它在命令里描述点目标。
    WarWorldPoint cellToWorld(WarCell cell) const;

protected:
    void sceneMousePressEvent(JZSceneMouseEvent* event) override;
    void sceneMouseMoveEvent(JZSceneMouseEvent* event) override;
    void sceneMouseReleaseEvent(JZSceneMouseEvent* event) override;
    void customEvent(JZEvent* event) override;   // RL: 游戏线程收网络命令
    void resizeEvent(JZResizeEvent* event) override;

private:
    void setSelection(const std::vector<int>& ids, int primary = -1);
    void playSelectEffect(const WarUnit& u);
    void selectUnit(WarUnit* u, bool additive);
    void selectSameKindNear(WarUnit* u);
    void selectInRect(const JZRectF& rect, bool additive);
    bool isSelected(int id) const;
    std::vector<WarUnit*> selectedUnits();
    // ---- 迷雾: 只影响显示与玩家点击; 寻路/AI 仍按真实地图工作 ----
    bool fogEnabled() const { return m_fogEnabled; }
    bool isExplored(int col, int row) const;
    bool isWorldExplored(double wx, double wy) const;
    bool canOrderAt(double wx, double wy) const
    {
        return !m_fogEnabled || isWorldExplored(wx, wy);
    }
    void updateFog();
    void drawFog(JZPainter* p, const JZRectF& view);

    bool validControlGroup(const std::vector<int>& ids) const;
    void assignControlGroup(int index);
    void selectControlGroup(int index);
    void focusSelection();

    friend class WarEnvServer;
    friend class WarUnitAi;       // 直接查询场景状态
    friend class WarUnitStrategy; // 直接查询城堡/单位与招募
    friend class WarPathCheck;    // --test: 直接驱动私有寻路 API
    friend class WarStatusHud;    // HUD 控件只读场景状态
    friend class WarRecruitHud;
    friend class WarMinimapHud;
    friend class WarOverlayHud;


    struct Mine {
        WarCell cell{0, 0};
        int owner = -1;             // -1 中立, 0 蓝, 1 红
        double capture = 0;         // 占领读条
    };

    // ---- 初始化 ----
    // seed=0 表示沿用旧的随机种子行为; RL 通过 reset(seed) 传入固定值。
    // 随机图在这里生成成一张 WarMapConfig, 之后和 JSON 固定图共用同一条建图路径。
    void loadMapConfig(uint32_t seed);
    void buildMap(uint32_t seed = 0);
    void buildMapFromConfig();         // 后半段: 只读 m_mapConfig 建地形/城堡/矿
    void resetBattle(uint32_t seed = 0);
    void resetBattleState();           // resetBattle 里除 buildMap 之外的部分
    void prepareCheckMap(const WarMapConfig& cfg);  // --test: 直接喂一张配置图

    // ---- 查询 ----
    JZRectF mapExtent() const;
    bool inMap(int c, int r) const;
    bool walkableAt(int c, int r) const;
    bool castleOccupies(int c, int r) const;
    const WarCastle* castleAt(WarCell cell) const;
    int castleIndexAt(WarCell cell) const;    // -1 = 该格不是城堡
    bool mineOccupies(int c, int r) const;
    int mineIndexAt(int c, int r) const;   // -1 = 该格不是矿
    std::vector<WarCell> footprint(int anchorC, int anchorR) const;
    WarCell spawnCell(const WarCastle& c) const;
    WarCell castleApproach(const WarCastle& c, const WarUnit& u) const;
    WarUnit* findUnit(int id);
    WarUnit* unitAt(double x, double y, int team = -1, double radius = 28.0);
    WarUnit* nearestEnemy(const WarUnit& u, double maxDist);
    int unitCount(WarTeam team) const;
    int mineOwnerAt(int c, int r) const;
    void castleCenter(const WarCastle& c, double& x, double& y) const;

    // ---- 单位行为 ----
    void setAction(WarUnit& u, const std::string& name);
    void repathTo(WarUnit& u, WarCell goal);
    bool moveTo(WarUnit& u, WarCell goal, double dt);     // true = 已到
    bool moveToWorld(WarUnit& u, const WarWorldPoint& goal, double dt);
    bool reachedMoveTarget(const WarUnit& u, WarCell goal) const;  // 按目标碰撞体积判到达
    WarCell movePathGoal(const WarUnit& u, WarCell goal) const;        // 实心目标改走到邻格
    WarWorldPoint snapWorldGoal(const WarUnit& u, const WarWorldPoint& goal) const;
    WarCell cellOfWorld(const WarWorldPoint& p) const;
    void faceTo(WarUnit& u, double tx);
    bool inAttackRange(const WarUnit& u, const WarUnit& v) const;
    // 直接朝一个点走 (贴身追击): 与 moveTo 同一套碰撞/滑动/卡住处理, 不走格子路径
    void stepToward(WarUnit& u, double tx, double ty, double dt);
    bool canStand(const WarUnit& u, double x, double y) const;
    // 只查地形 (瓦片 + 城堡/金矿)、不含单位: 局部寻路的"硬障碍"口径。
    bool canStandTerrain(const WarUnit& u, double x, double y) const;
    // 局部寻路: 算法在 test/game/unit_local_path.cpp (与 test_game_path_cross 共用),
    // 这里只把 WarUnit 的情况翻译成它的输入, 结果写进 u.localPath。
    bool planLocal(WarUnit& u);
    bool randomWalk(WarUnit& u);       // 顶死时随机挪一步 (打散对称僵局)
    void makeLocalInput(const WarUnit& u, UnitLocalPath::Input& in);
    void collectBlockers(const WarUnit& u, std::vector<UnitLocalPath::Blocker>& out) const;
    bool anyUnitNear(const WarUnit& u, double radius) const;
    WarCell approachCellFor(const WarUnit& u, const WarUnit& target) const;
    void attackUnit(WarUnit& u, WarUnit& v);
    void attackCastle(WarUnit& u, int castleIndex);
    void updateHeroAuras();             // 按半径刷新四维/技能光环
    bool nearCastle(const WarUnit& u, const WarCastle& c) const;
    void orderMove(WarUnit& u, WarCell goal);
    void orderAttackMove(WarUnit& u, WarCell goal);
    void orderMoveWorld(WarUnit& u, const WarWorldPoint& goal, WarCell semanticGoal = WarCell(-1, -1));
    void orderAttackMoveWorld(WarUnit& u, const WarWorldPoint& goal, WarCell semanticGoal = WarCell(-1, -1));
    void orderAttackUnit(WarUnit& u, int targetId);
    void orderPatrol(WarUnit& u, const std::vector<WarCell>& points);
    void orderPatrolWorld(WarUnit& u, const std::vector<WarWorldPoint>& points);
    void orderFollow(WarUnit& u, int targetId);
    void orderGather(WarUnit& u, int mineIndex);
    void orderGuard(WarUnit& u);
    void orderHold(WarUnit& u);
    // 小地图世界点 -> 单位命令 (A/M/P 待命时按待命命令, 否则普通移动)。
    void orderAtWorldPoint(const JZPoint& world, PointCommand cmd);

    // ---- 战略层 (效用决策, player 级) ----
    // 每个 player 一棵战略树; 只决定"造什么兵/攒钱", 不下发单位指令。
    void attachStrategy();
    void updateStrategy(double dt);
    WarPlayer* playerForTeam(WarTeam team);
    const WarPlayer* playerForTeam(WarTeam team) const;

    // ---- 电脑方 AI (行为树) ----
    // 一个单位一棵树: 节点里带 Running 位置记忆, 所以结构不能跨单位共享;
    // 但"怎么搭"是同一个函数, 差异全在参数与黑板里。
    void attachAi(WarUnit& u);
    void attachOrders(WarUnit& u);
    WarCell aiMineApproach(const Mine& m, const WarUnit& u) const;
    const Mine* aiNearestFreeMine(const WarUnit& u, double maxDist) const;

    // ---- 系统 ----
    void updateEconomy(double dt);
    void checkVictory();
    void updateSpawning(double dt);
    void updateHealing(double dt);      // 在自家城堡范围内回血
    void updateBuffs(double dt);        // 技能 Buff 计时与周期效果 (牧师治疗)
    void updateUnits(double dt);
    void updateCameraControl(double dt);
    bool recruit(WarTeam team, WarUnitKind kind, bool free = false);
    bool recruit(WarCastle& castle, WarUnitKind kind, bool free = false);
    bool buildUnitBuilding(WarTeam team, WarUnitKind kind);
    WarUnit* spawnUnitAt(WarTeam team, WarUnitKind kind, WarCell cell,
                         const WarWorldPoint* exact = nullptr, int forcedId = -1);
    void spawnStackAt(WarTeam team, WarUnitKind kind, WarCell cell, int count);
    void spawnConfiguredUnits();
    void applyUnitCommand(WarUnit& u, const WarMapUnitCommand& cmd,
                          const std::vector<WarUnit*>& spawned);
    void onUnitEvent(int id, const std::string& event);
    void onUnitFinished(int id, const std::string& action);
    void damageUnit(WarUnit& victim, double amount, WarUnit* attacker,
                    const std::string& effect = "basic", bool applyArmor = true);
    void damageHero(WarUnit& hero, double amount, WarUnit* attacker,
                    const std::string& effect);
    void healUnit(WarUnit& u, double amount);              // 先补当前生物, 再复活整只
    // ---- 音频 (素材缺失时静默跳过) ----
    void initAudio();
    void updateAudio();
    void stopBattleLayer(int fadeMs);
    void playSelectSound();
    void playHitSound(const WarUnit& victim);
    void addXp(WarUnit& u, double amount);
    // 组合式效果执行: 一个效果按 type 分派, 修改 ctx (可被多个效果串起来)
    void executeEffect(const WarSkillEffectDef& fx, WarEffectContext& ctx);
    // 触发单位身上匹配 trigger 的所有技能, 依次执行其效果列表
    void fireTriggers(WarUnit& u, WarTrigger trigger, WarEffectContext& ctx);
    // Buff 修饰: 先加后乘两段式 (遍历单位 buffs 累加)
    WarStatMod buffDamageMod(const WarUnit& u) const;
    WarStatMod buffMoveMod(const WarUnit& u) const;
    void applyBuff(WarUnit& u, const WarBuffDef& def, int applierId = -1);
    void consumeHitBuffs(WarUnit& u);
    void tickBuff(WarUnit& u, WarBuffInstance& b, double dt);
    void finishBattle(WarTeam winner, const char* reason);
    void damageCastle(int index, double amount, WarTeam byTeam);
    void spawnArrows(WarUnit& u, int shots, double spread, double scale, double baseDamage);
    void updateArrows(double dt);
    void resolveArrowHit(WarArrow& a);
    void burstAt(double x, double y, int count, int frame, double size, double gravity);
    // 按 effects.csv 的 key 生成粒子特效 (技能表现与规则分离)。
    void effectBurst(const std::string& key, double x, double y);

    // ---- 托管 (蓝方交给 AI) ----
    void setAutoPilot(bool on);
    bool autoPilot() const { return m_autoPilot; }

    // ---- HUD / 小地图 ----
    JZRect unitButtonRect(int index) const;
    JZRect autopilotRect() const;
    JZRect minimapRect() const;
    JZPoint minimapToWorld(const JZPoint& screen) const;
    void drawMinimap(JZPainter* p);
    void drawMine(JZPainter* p, const Mine& m) const;
    void outline(JZPainter* p, int col, int row,
                 const JZColor& color, int width) const;

    JZGameResourceManager m_res;        // 本场景自己持有, 不再用全局单例
    int m_loadStep = 0;                 // 分步加载进度 (0..loadStepCount)
    int m_loadKind = 0;
    // terrain.json 的自动选砖表 (替代生成的 terrain_tiles.height())
    int m_grassBase = 0, m_grassCount = 0;
    int m_roadBase = 0, m_seaBase = 0, m_seaWater = 0;
    std::vector<int> m_roadByMask;
    std::vector<int> m_seaByMask;
    JZPixmap m_atlas;
    JZTileset m_tileset;
    JZTileMap m_map;                // 草地渲染层 (H3 GRASTL)
    JZTileMap m_roadMap;            // 道路叠加层 (H3 dirtrd)
    JZTileMap m_seaMap;             // 海面层 (H3 Watrtl, 自带海岸过渡)
    JZTileMap m_terrain;            // 语义层: 0 草 / 1 路 / 2 河, 碰撞只查这层
    bool m_fogEnabled = false;
    int m_fogVision = 6;
    std::vector<uint8_t> m_fogExplored;  // 1 = 探索过, 永久打开
    // 寻路器整个场景复用一个: 工作缓冲跟着地图走 (buildMap 里重建 + prepare),
    // 每帧重寻路只换 Options, 不再分配。
    std::unique_ptr<JZTilePathFinder> m_finder;
    JZPixmap m_mineArt;             // H3 金矿
    uint32_t m_seed = 0;
    uint32_t m_rngState = 1;                              // 局部寻路的确定性随机
    int m_hitTotal = 0;                                   // 动画 hit 帧次数 (诊断近战)
    int m_meleeHits = 0;                                  // 其中近战 (非弓箭) 的次数
    int m_hitOrphan = 0;                                  // 其中目标已失效的次数
    int m_swings = 0;                                     // 出手次数 (atkCd 到期的一次) (诊断)
    std::vector<UnitLocalPath::Blocker> m_localBlockers;   // 复用缓冲 (每次规划重填)
    std::vector<int> m_bridgeRows;
    int m_riverCenter = 0;
    int m_riverWidth = 0;
    WarCastleRenderer m_castleRenderer;
    WarStatusHud* m_statusHud = nullptr;
    WarRecruitHud* m_recruitHud = nullptr;
    WarMinimapHud* m_minimapHud = nullptr;
    WarOverlayHud* m_overlayHud = nullptr;
    std::vector<WarPlayer> m_players;   // 战略/经济归 player, 不归城堡
    JZPixmap m_unitIcons[(int)WarUnitKind::Count];
    const JZSpriteActionSet* m_unitActions[2][(int)WarUnitKind::Count] = {};

    JZSpriteLayer m_units;
    JZSpriteLayer m_arrows;
    JZParticleSystem m_particles;
    WarCastleState m_castles;
    std::vector<Mine> m_mines;
    int m_selectedId = -1;          // 主选中单位 (RL/单单位详情沿用)
    std::vector<int> m_selectedIds; // 多选集合
    std::array<std::vector<int>, 9> m_controlGroups;  // Ctrl+1..9 编组
    std::array<std::chrono::steady_clock::time_point, 9> m_groupTapTime;
    int m_lastGroupTap = -1;

    bool m_dragSelecting = false;
    bool m_mouseSeen = false;       // 鼠标至少动过一次才启用边缘滚屏
    JZPoint m_dragStartScreen;
    JZPoint m_dragCurrentScreen;
    JZPoint m_dragStartScene;
    JZPoint m_dragCurrentScene;

    std::chrono::steady_clock::time_point m_lastClickTime;
    JZPoint m_lastClickScreen;
    int m_lastClickKind = -1;

    bool m_autoPilot = false;       // 托管: 蓝方也交给行为树 (--auto 自动开)
    bool m_checkMode = false;              // --test: 跑寻路用例, 不进正常对局
    std::string m_checkCaseFilter;         // --case: 逗号分隔通配符
    std::unique_ptr<WarPathCheck> m_check; // 场景生命周期内逐图推进
    WarTeam m_winner = WarTeam::Blue;
    bool m_finished = false;
    int m_nextId = 1;
    double m_elapsed = 0;
    int m_lastIncomeDay = 0;        // 已结算收入的游戏日
    int m_gameWeek = 1;             // 7 天一周
    int m_gameDay = 1;
    int m_gameMonth = 1;            // 4 周一个月
    bool m_weekNew = false;         // 本帧刚跨周: AI 本周只出一次兵
    int m_selectedCastle = -1;      // 选中的己方城堡; -1 = 未选
    std::string m_shotPath;
    bool m_shotDone = false;
    std::string m_mapConfigPath;
    WarMapConfig m_mapConfig;     // 固定图 = 从 JSON 读; 随机图 = 生成器填 (见 war_random_map)
    WarMapVictoryConfig m_victory;
    int m_cols = 40;
    int m_rows = 26;
    WarBattleStats m_stats;         // 调参统计: 队伍/兵种/效果三维聚合
    bool m_minimapDrag = false;

    // ---- 音频: 文件不存在就当静音, 不刷警告 ----
    bool m_hasBgm = false;
    bool m_hasBattle = false;
    bool m_hasSelect = false;
    bool m_hasHit[3] = { false, false, false };
    int m_battleVoice = 0;
    bool m_battleLayerOn = false;
    double m_combatUntil = 0;       // 最后一次伤害后保留战斗层的时长
    double m_lastHitSound = -1.0;   // 命中音节流 (避免连击刷屏)
    int m_hitSoundSeq = 0;          // 命中音变体轮播 (与玩法随机状态隔离)

    // ---- RL 环境: 回合逻辑与事件处理都在 WarScene, WarEnvServer 只做网络层 ----
    std::unique_ptr<WarEnvServer> m_envServer;
    bool m_envStarted = false;
    JZEventLoop* m_envWaitLoop = nullptr;
    int m_roundSeq = 0;
    int m_envTick = 0;
    bool beginRlRound();              // update 顶部调用: 发 round_begin / 等事件 / 分发
    void doReset(unsigned int seed, bool starting);

    double m_envDamageEnemyCastle = 0; // 自上一个 step 起累计的事件增量
    double m_envDamageOwnCastle = 0;
    int m_envKills = 0;
    int m_envDeaths = 0;
    int m_envMinesGained = 0;
    int m_envMinesLost = 0;
};

#endif // WAR_SCENE_H_
