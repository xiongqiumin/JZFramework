#ifndef HEX_SCENE_H_
#define HEX_SCENE_H_

#include "JZGameScene.h"
#include "JZSprite.h"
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

// 六边形自动战棋: 左下蓝方 / 右上红方城堡(各占多个格子),
// 底部选择兵种, 双方自动出兵、自动寻路、自动战斗。
// 单位用 JZSprite + 命名播放项: move/attack/die, 伤害挂在 attack 的 "hit" 帧事件。
class HexScene : public JZGameScene
{
public:
    enum class Team { Blue, Red };
    enum class UnitKind { Sword, Archer, Knight, Count };

    HexScene() = default;

    void enter(JZGameView* view) override;
    void update(double dt) override;
    void renderBackground(JZPainter* p) override;
    void renderWorld(JZPainter* p) override;
    void renderHud(JZPainter* p) override;
    std::string debugText() const override;

protected:
    void mousePressEvent(JZMouseEvent* event) override;

private:
    using Cell = std::pair<int, int>;

    struct Unit : public JZSprite {
        int id = 0;
        Team team = Team::Blue;
        UnitKind kind = UnitKind::Sword;
        double hp = 100;
        double maxHp = 100;
        Cell cell{0, 0};
        std::vector<Cell> path;
        size_t pathIndex = 0;
        double repathCd = 0;
        double atkCd = 0;
        std::string action;
        bool faceLeft = false;   // 朝向左; 绘制时接到 JZSprite::flipX
        bool dead = false;
        bool remove = false;
        int targetId = -1;       // attack 命中时对哪个单位造成伤害
        int targetCastle = -1;   // 或攻击哪座城堡 (0/1)
    };

    struct Castle {
        Team team = Team::Blue;
        std::vector<Cell> cells;
        int hp = 300;
        int maxHp = 300;
        double spawnTimer = 0;
        JZPixmap art;
    };

    void buildAtlas();
    void buildMap();
    void loadResources();
    void resetBattle();

    JZBody mapExtent() const;
    void outline(JZPainter* p, int col, int row,
                 const JZColor& color, int width) const;
    void drawCastle(JZPainter* p, const Castle& c) const;

    bool walkableAt(int col, int row) const;
    bool castleOccupies(int col, int row) const;
    std::vector<Cell> footprint(int anchorC, int anchorR) const;
    Cell spawnCell(const Castle& c) const;
    Cell targetCell(const Castle& enemy) const;

    void spawnUnit(Team team, UnitKind kind);
    void setAction(Unit& u, const std::string& name);
    Unit* findUnit(int id);
    void onUnitEvent(int id, const std::string& event);
    void onUnitFinished(int id, const std::string& action);
    void updateSpawning(double dt);
    void updateUnits(double dt);
    void repath(Unit& u);

    JZRect unitButtonRect(int index) const;

    JZPixmap m_atlas;
    JZTileset m_tileset;
    JZTileMap m_map;
    JZPixmap m_castleArt[2];
    JZPixmap m_unitIcons[3];
    // [队伍 0=蓝 1=红][兵种]: 红队是同一套图集按色相染色得到的副本
    std::shared_ptr<const JZSpriteActionSet> m_unitActions[2][3];

    JZSpriteLayer m_units;
    std::vector<Castle> m_castles;
    UnitKind m_selected = UnitKind::Sword;
    Team m_winner = Team::Blue;
    bool m_finished = false;
    int m_nextId = 1;
    double m_elapsed = 0;

    int m_originX = 0;
    int m_originY = 0;
};

#endif // HEX_SCENE_H_
