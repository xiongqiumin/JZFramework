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
#include "war_skills.h"
#include "war_stats.h"        // 玩法数据: CSV 兵种/技能/升星 + Buff

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

class JZMouseEvent;
struct JZSceneMouseEvent;
class WarEnvServer;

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
//   * 40x26 随机大地图 (河/桥/道路/金矿每局重生成, 城堡固定) + 相机滚动 + 小地图
//   * 语义图 (草/路/河) 经 JZTileAutoTiler 按四邻掩码自动选砖; 素材取自 H3 DEF
//   * 双方城堡 + 4 座金矿资源建筑 (相邻占领, 每秒产出)
//   * 出兵要钱: 1/2/3 或点底部按钮招募 (扣金), 红方 AI 自动招募
//   * 鼠标选中自己的部队后下发指令: 点地面=移动, 点敌人=攻击, 点敌城=攻城
//   * 部队默认原地驻守: 警戒范围内有敌人就追上去打, 打完回到守卫点
//   * 单位 = 逻辑实体 (id/hp/cell/path/order) + JZSprite 表现; 决策仍在 updateUnits
// 注意: 这是"玩法示例", 逻辑实体结构写在本文件里, 不往 JZGame 加通用实体基类。
// ============================================================================
class WarScene : public JZGameScene
{
public:
    enum class Team { Blue = 0, Red = 1 };
    // 顺序与 units.csv 一致 (Sword/Archer/Knight/Mage/Priest), Count = 数量。
    enum class UnitKind { Sword, Archer, Knight, Mage, Priest, Count };
    enum class Order { Guard, Move, AttackUnit, AttackCastle };

    WarScene();     // 构造不做重活; 素材由 WarLoadingScene 分步 loadNextStep()

    // ---- 分步加载 (WarLoadingScene 驱动) ----
    // 每步之间回到事件循环, 让加载画面能绘制进度; 全部完成返回 true。
    static int loadStepCount() { return 4; }
    static const char* loadStepName(int step);
    bool loadNextStep();                     // true=本步成功, false=致命错误
    bool loadFinished() const { return m_loadStep >= loadStepCount(); }

    // --auto 启动时自动开托管 (和 MarioScene::setAutoMode 同一个约定)
    void setAutoMode(bool on) { m_autoPilot = on; }
    // 冒烟验证: 跑到 ~2s 时抓一帧落盘 (与 mario/fruit 同一约定)
    void setShotPath(const std::string& path) { m_shotPath = path; }
    // RL 环境服务: 启动后场景时间由 step 命令推进, 键盘输入不再生效。
    void setEnvServer(bool on, int port = 8765, int waitMs = 30000);

    void onShow() override;
    void onHide() override;
    void update(double dt) override;
    void renderBackground(JZPainter* p) override;
    void renderWorld(JZPainter* p) override;
    void renderHud(JZPainter* p) override;
    std::string debugText() const override;

protected:
    void sceneMousePressEvent(JZSceneMouseEvent* event) override;
    void sceneMouseMoveEvent(JZSceneMouseEvent* event) override;
    void customEvent(JZEvent* event) override;   // RL: 游戏线程收网络命令

private:
    friend class WarEnvServer;
    using Cell = std::pair<int, int>;

    struct Unit : public JZAnimatedSprite {
        // width/height 只管显示; 碰撞由 shapeWorld() 用 hitRadius 单独定义。
        JZShape2D shapeWorld() const override
        {
            return JZShape2D::circle(x, y, hitRadius > 0 ? hitRadius : 12.0);
        }

        int id = 0;
        Team team = Team::Blue;
        UnitKind kind = UnitKind::Sword;
        double hp = 100;
        double maxHp = 100;
        Cell cell{0, 0};
        std::vector<Cell> path;
        Cell pathGoal{-1, -1};      // path 是奔着哪一格算的 (目标变了就重算)
        size_t pathIndex = 0;
        double repathCd = 0;
        double atkCd = 0;
        double hitRadius = 12;          // 小范围像素碰撞半径 (寻路仍用 64px 大格)
        bool blocked = false;           // 本帧候选位置碰撞
        double stuckTimer = 0;          // 连续受阻时间 -> 重跑局部规划
        // 局部绕路: planLocal() 算出的几格长微路径 (连续世界坐标点, 已贴边松弛)。
        // 走完就丢掉、回到全局路径 —— 它的终点是"全局路径前面某格", 不会倒回。
        std::vector<std::pair<double, double>> localPath;
        size_t localIndex = 0;
        double localRepathCd = 0;
        int localSide = 0;              // 上次让路选了哪边 (+1 右 / -1 左), 给下次当惯性
        double localWait = 0;           // >0: 被彻底围住, 原地等一下再重算 (别硬顶)
        std::string action;
        bool faceLeft = false;
        bool dead = false;
        bool remove = false;
        int targetId = -1;          // attack 命中帧结算用
        int targetCastle = -1;

        Order order = Order::Guard;
        Cell guardCell{0, 0};       // 驻守点 (打完回到这里)
        Cell moveTarget{0, 0};      // Order::Move 的目标
        int chaseId = -1;           // Order::AttackUnit 的目标
        bool hold = false;          // 站桩: 不回击、不追人 (回城疗伤时用)
        // 成长 / 技能 / Buff (组合式: 技能实例 + Buff 实例, 都引用数据表定义)
        double xp = 0;              // 累计经验 (击杀 + 命中)
        int star = 0;               // 星数 0..3 (见 stars.csv)
        std::vector<WarSkillInstance> skills;
        std::vector<WarBuffInstance> buffs;
        // 电脑方: 每个红方单位自己一棵树 (节点里带 Running 记忆, 不能跨单位共享)
        std::unique_ptr<JZBehaviorTree> ai;
    };

    struct Castle {
        Team team = Team::Blue;
        std::vector<Cell> cells;
        int hp = 300;
        int maxHp = 300;
        double gold = 0;
        double spawnTimer = 0;
        int spawnCount = 0;         // 已造兵数 (兵种轮换用, 见 updateSpawning)
        JZPixmap art;
        // 战略层: 城堡自己决定造什么兵/攒钱 (效用决策); 单位层行为树不受影响。
        std::unique_ptr<JZUtilityAI> strategy;
        std::string strategyChoice;  // 最近一次决策名 (HUD/调试)
        double strategyScore = 0;
    };

    struct Mine {
        Cell cell{0, 0};
        int owner = -1;             // -1 中立, 0 蓝, 1 红
        double capture = 0;         // 占领读条
    };

    // 箭矢: 二次贝塞尔弧线 + 有限范围追踪。p0=出弦点, p2=瞄准点, p1=抬高的控制点。
    // 目标离开追踪范围后停止更新 p2, 箭沿当前轨迹飞完; 落点不在目标判定内就不结算伤害。
    // 效果执行上下文: 由触发器创建, 依次流过技能的每个效果。
    struct WarEffectContext {
        Unit* source = nullptr;     // 施法者
        Unit* target = nullptr;     // 主目标 (可能空, 如 onAttack)
        double value = 0;           // 伤害/治疗量, 可被 rollMul 等效果修改
        double x = 0, y = 0;        // 效果焦点 (范围/特效用)
    };

    struct Arrow : public JZSprite {
        Team team = Team::Blue;
        double damage = 0;
        int ownerId = -1;           // 射手 id (经验归属)
        UnitKind kind = UnitKind::Archer;  // 射手兵种: 命中时可再走效果链
        int targetId = -1;
        int targetCastle = -1;
        double p0x = 0, p0y = 0;
        double p1x = 0, p1y = 0;
        double p2x = 0, p2y = 0;
        double arcHeight = 0;
        double progress = 0;
        double duration = 1;
        bool dead = false;

        void onDraw(JZPainter* painter) const override;
    };

    // ---- 初始化 ----
    // seed=0 表示沿用旧的随机种子行为; RL 通过 reset(seed) 传入固定值。
    void buildMap(uint32_t seed = 0);
    void resetBattle(uint32_t seed = 0);

    // ---- 查询 ----
    JZRectF mapExtent() const;
    bool inMap(int c, int r) const;
    bool walkableAt(int c, int r) const;
    bool castleOccupies(int c, int r) const;
    bool mineOccupies(int c, int r) const;
    std::vector<Cell> footprint(int anchorC, int anchorR) const;
    Cell spawnCell(const Castle& c) const;
    Cell castleApproach(const Castle& c, const Unit& u) const;
    Unit* findUnit(int id);
    Unit* unitAt(double x, double y, int team = -1);
    Unit* nearestEnemy(const Unit& u, double maxDist);
    int unitCount(Team team) const;
    int mineOwnerAt(int c, int r) const;
    void castleCenter(const Castle& c, double& x, double& y) const;

    // ---- 单位行为 ----
    void setAction(Unit& u, const std::string& name);
    void repathTo(Unit& u, Cell goal);
    bool moveTo(Unit& u, Cell goal, double dt);     // true = 已到
    void faceTo(Unit& u, double tx);
    bool inAttackRange(const Unit& u, const Unit& v) const;
    // 直接朝一个点走 (贴身追击): 与 moveTo 同一套碰撞/滑动/卡住处理, 不走格子路径
    void stepToward(Unit& u, double tx, double ty, double dt);
    bool canStand(const Unit& u, double x, double y) const;
    // 只查地形 (瓦片 + 城堡/金矿)、不含单位: 局部寻路的"硬障碍"口径。
    bool canStandTerrain(const Unit& u, double x, double y) const;
    // 局部寻路: 算法在 test/game/unit_local_path.cpp (与 test_game_path_cross 共用),
    // 这里只把 Unit 的情况翻译成它的输入, 结果写进 u.localPath。
    bool planLocal(Unit& u);
    bool randomWalk(Unit& u);       // 顶死时随机挪一步 (打散对称僵局)
    void makeLocalInput(const Unit& u, UnitLocalPath::Input& in);
    void collectBlockers(const Unit& u, std::vector<UnitLocalPath::Blocker>& out) const;
    bool anyUnitNear(const Unit& u, double radius) const;
    Cell approachCellFor(const Unit& u, const Unit& target) const;
    void attackUnit(Unit& u, Unit& v);
    void attackCastle(Unit& u, int castleIndex);
    bool nearCastle(const Unit& u, const Castle& c) const;
    void orderMove(Unit& u, Cell goal);
    void orderAttackUnit(Unit& u, int targetId);
    void orderAttackCastle(Unit& u, int castleIndex);

    // ---- 战略层 (效用决策, 城堡级) ----
    // 只决定"造什么兵/攒钱", 不下发单位指令 —— 单位层仍是各自的行为树。
    void attachStrategy(Castle& c);
    void updateStrategy(double dt);

    // ---- 电脑方 AI (行为树) ----
    // 一个单位一棵树: 节点里带 Running 位置记忆, 所以结构不能跨单位共享;
    // 但"怎么搭"是同一个函数, 差异全在参数与黑板里。
    void attachAi(Unit& u);
    bool aiIsHurt(const Unit& u) const;
    Cell aiMineApproach(const Mine& m, const Unit& u) const;
    const Mine* aiNearestFreeMine(const Unit& u, double maxDist) const;

    // ---- 系统 ----
    void updateEconomy(double dt);
    void updateSpawning(double dt);
    void updateHealing(double dt);      // 在自家城堡范围内回血
    void updateBuffs(double dt);        // 技能 Buff 计时与周期效果 (牧师治疗)
    void updateUnits(double dt);
    void updateCameraControl(double dt);
    bool recruit(Team team, UnitKind kind, bool free = false);
    Unit* spawnUnitAt(Team team, UnitKind kind, Cell cell);
    void spawnInitialGuards();
    void onUnitEvent(int id, const std::string& event);
    void onUnitFinished(int id, const std::string& action);
    void damageUnit(Unit& victim, double amount, Unit* attacker,
                    const std::string& effect = "basic");  // 统一伤害结算 (经验/统计归属)
    // ---- 音频 (素材缺失时静默跳过) ----
    void initAudio();
    void updateAudio();
    void stopBattleLayer(int fadeMs);
    void playSelectSound();
    void playHitSound(const Unit& victim);
    void addXp(Unit& u, double amount);
    // 组合式效果执行: 一个效果按 type 分派, 修改 ctx (可被多个效果串起来)
    void executeEffect(const WarSkillEffectDef& fx, WarEffectContext& ctx);
    // 触发单位身上匹配 trigger 的所有技能, 依次执行其效果列表
    void fireTriggers(Unit& u, WarTrigger trigger, WarEffectContext& ctx);
    // Buff 修饰: 先加后乘两段式 (遍历单位 buffs 累加)
    WarStatMod buffDamageMod(const Unit& u) const;
    WarStatMod buffMoveMod(const Unit& u) const;
    void applyBuff(Unit& u, const WarBuffDef& def, int applierId = -1);
    void consumeHitBuffs(Unit& u);
    void tickBuff(Unit& u, WarBuffInstance& b, double dt);
    void damageCastle(int index, double amount, Team byTeam);
    void spawnArrows(Unit& u, int shots, double spread, double scale, double baseDamage);
    void updateArrows(double dt);
    void resolveArrowHit(Arrow& a);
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
    void drawCastle(JZPainter* p, const Castle& c) const;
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
    std::vector<Cell> m_blueGuards;
    std::vector<Cell> m_redGuards;
    std::vector<int> m_bridgeRows;
    int m_riverCenter = 0;
    int m_riverWidth = 0;
    JZPixmap m_castleArt[2];
    JZPixmap m_unitIcons[(int)UnitKind::Count];
    std::shared_ptr<const JZSpriteActionSet> m_unitActions[2][(int)UnitKind::Count];

    JZSpriteLayer m_units;
    JZSpriteLayer m_arrows;
    JZParticleSystem m_particles;
    std::vector<Castle> m_castles;
    std::vector<Mine> m_mines;
    int m_selectedId = -1;          // 选中的自己部队 (0 = 无)
    bool m_autoPilot = false;       // 托管: 蓝方也交给行为树 (--auto 自动开)
    Team m_winner = Team::Blue;
    bool m_finished = false;
    int m_nextId = 1;
    double m_elapsed = 0;
    std::string m_shotPath;
    bool m_shotDone = false;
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
