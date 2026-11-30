#ifndef HEX_SCENE_H_
#define HEX_SCENE_H_

#include "JZGameScene.h"
#include "JZSprite.h"
#include "JZAnimatedSprite.h"
#include "JZSpriteLayer.h"
#include "JZSpriteAction.h"
#include "JZTileMap.h"
#include "JZTilePathFinder.h"
#include "JZPixmap.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

class JZMouseEvent;
struct JZSceneMouseEvent;

// ============================================================================
// 六边形"率土-like"沙盘 (演示用最小闭环):
//   * 40x26 大地图 + 相机滚动 (WASD/方向键) + 右上角小地图 (点击跳转)
//   * 双方城堡 + 4 座金矿资源建筑 (相邻占领, 每秒产出)
//   * 出兵要钱: 1/2/3 或点底部按钮招募 (扣金), 红方 AI 自动招募
//   * 鼠标选中自己的部队后下发指令: 点地面=移动, 点敌人=攻击, 点敌城=攻城
//   * 部队默认原地驻守: 警戒范围内有敌人就追上去打, 打完回到守卫点
//   * 单位 = 逻辑实体 (id/hp/cell/path/order) + JZSprite 表现; 决策仍在 updateUnits
// 注意: 这是"玩法示例", 逻辑实体结构写在本文件里, 不往 JZGame 加通用实体基类。
// ============================================================================
class HexScene : public JZGameScene
{
public:
    enum class Team { Blue = 0, Red = 1 };
    enum class UnitKind { Sword, Archer, Knight, Count };
    enum class Order { Guard, Move, AttackUnit, AttackCastle };

    HexScene() = default;

    void enter(JZGameView* view) override;
    void update(double dt) override;
    void renderBackground(JZPainter* p) override;
    void renderWorld(JZPainter* p) override;
    void renderHud(JZPainter* p) override;
    std::string debugText() const override;

protected:
    void sceneMousePressEvent(JZSceneMouseEvent* event) override;
    void sceneMouseMoveEvent(JZSceneMouseEvent* event) override;

private:
    using Cell = std::pair<int, int>;

    struct Unit : public JZAnimatedSprite {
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
    };

    struct Castle {
        Team team = Team::Blue;
        std::vector<Cell> cells;
        int hp = 300;
        int maxHp = 300;
        double gold = 0;
        double spawnTimer = 0;
        JZPixmap art;
    };

    struct Mine {
        Cell cell{0, 0};
        int owner = -1;             // -1 中立, 0 蓝, 1 红
        double capture = 0;         // 占领读条
    };

    // ---- 初始化 ----
    void buildAtlas();
    void buildMap();
    void loadResources();
    void resetBattle();

    // ---- 查询 ----
    JZBody mapExtent() const;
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

    // ---- 单位行为 ----
    void setAction(Unit& u, const std::string& name);
    void repathTo(Unit& u, Cell goal);
    bool moveTo(Unit& u, Cell goal, double dt);     // true = 已到
    void faceTo(Unit& u, double tx);
    bool inAttackRange(const Unit& u, const Unit& v) const;
    void attackUnit(Unit& u, Unit& v);
    void attackCastle(Unit& u, int castleIndex);
    bool nearCastle(const Unit& u, const Castle& c) const;
    void orderMove(Unit& u, Cell goal);
    void orderAttackUnit(Unit& u, int targetId);
    void orderAttackCastle(Unit& u, int castleIndex);

    // ---- 系统 ----
    void updateEconomy(double dt);
    void updateSpawning(double dt);
    void updateUnits(double dt);
    void updateCameraControl(double dt);
    bool recruit(Team team, UnitKind kind, bool free = false);
    Unit* spawnUnitAt(Team team, UnitKind kind, Cell cell);
    void spawnInitialGuards();
    void onUnitEvent(int id, const std::string& event);
    void onUnitFinished(int id, const std::string& action);

    // ---- HUD / 小地图 ----
    JZRect unitButtonRect(int index) const;
    JZRect minimapRect() const;
    JZPoint minimapToWorld(const JZPoint& screen) const;
    void drawMinimap(JZPainter* p);
    void drawCastle(JZPainter* p, const Castle& c) const;
    void drawMine(JZPainter* p, const Mine& m) const;
    void outline(JZPainter* p, int col, int row,
                 const JZColor& color, int width) const;

    JZPixmap m_atlas;
    JZTileset m_tileset;
    JZTileMap m_map;
    JZPixmap m_castleArt[2];
    JZPixmap m_unitIcons[3];
    std::shared_ptr<const JZSpriteActionSet> m_unitActions[2][3];

    JZSpriteLayer m_units;
    std::vector<Castle> m_castles;
    std::vector<Mine> m_mines;
    int m_selectedId = -1;          // 选中的自己部队 (0 = 无)
    Team m_winner = Team::Blue;
    bool m_finished = false;
    int m_nextId = 1;
    double m_elapsed = 0;
    bool m_minimapDrag = false;
};

#endif // HEX_SCENE_H_
