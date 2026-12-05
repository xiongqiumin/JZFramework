#include "war_scene.h"

#include "JZTileAutoTiler.h"
#include "rect_map_gen.h"
#include "war_env_server.h"
#include "war_unit_ai.h"
#include "war_unit_behavior.h"
#include "war_unit_types.h"

#include "JZApplication.h"
#include "JZBrush.h"
#include "JZColor.h"
#include "JZFont.h"
#include "JZGameAudio.h"
#include "JZGameResourceManager.h"
#include "JZImage.h"
#include "JZKeyEvent.h"
#include "JZMouseEvent.h"
#include "JZPainter.h"
#include "JZPainterPath.h"
#include "JZPen.h"
#include "JZSceneMouseEvent.h"
#include "../particle_art.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
const int kTile = 64;          // H3 原砖 32x32, 放大 2 倍
const int kCols = 40;
const int kRows = 26;
// 语义: 0 草 / 1 路 / 2 海; 图集布局与掩码表来自 terrain/terrain.json
const int kSemGrass = rectmap::Grass;
const int kSemRoad = rectmap::Road;
const int kSemSea = rectmap::River;
const int kRectNeighbors[8][2] = {
    {1, 0}, {1, -1}, {0, -1}, {-1, -1},
    {-1, 0}, {-1, 1}, {0, 1}, {1, 1}
};
const int kCastleHp = 300;
const int kMaxUnits = 20;
const double kAggro = 5.0 * kTile;     // 警戒半径 (世界像素)
const double kBaseIncome = 4.0;       // 城堡基础收入 /秒
const double kMineIncome = 2.5;       // 每座金矿 /秒
const double kStartGold = 150.0;
const double kRedSpawnInterval = 2.2;

const int kCostSword = 30;
const int kCostArcher = 45;
const int kCostKnight = 70;

// ---- 音频: 素材不存在就是静音 (路径与 gen_placeholder_assets.py 一致) ----
const char* const kAudioBgm = "audio/bgm.wav";
const char* const kAudioBattle = "audio/battle.wav";
const char* const kAudioSelect = "audio/select.wav";
const char* const kAudioHits[3] = {
    "audio/hit1.wav",
    "audio/hit2.wav",
    "audio/hit3.wav",
};
const double kHitSoundGap = 0.12;   // 最多约 8 次/秒, 免得群殴时变成噪声
const double kCombatTail = 2.0;     // 最后一次伤害后战斗层继续响 2s

bool audioFileExists(JZGameResourceManager* res, const char* rel)
{
    std::string bytes;
    return res && res->readFile(rel, bytes);
}

// ---- 电脑方 AI 参数已拆到 war_unit_ai.cpp ----

// 城堡范围内回血 (双方通用); 判定半径直接复用 nearCastle
const double kHealRate = 9.0;         // 每秒回多少血 (剑士 120 血约 13s 满)

// 箭矢: 出弦后按二次贝塞尔弧线飞; 目标在 kArrowHomingRange 内才持续修正瞄准点,
// 离开范围就冻结 p2, 沿当前轨迹飞完; 落点不在目标判定内不结算伤害。
const double kArrowSpeed = 300.0;          // 世界像素/秒
const double kArrowArcHeight = 42.0;        // 弧线最高抬升 (屏幕 y 向上)
const double kArrowHomingRange = kTile * 3.6;
const double kArrowHomingRate = 5.0;        // 每秒向目标修正的比例
const double kArrowHitRadius = 22.0;
const double kArrowMinDuration = 0.25;

// 单位移动: 寻路用 64px 大格, 实际占位只查 12px 小圆; 连续受阻超过阈值就重跑局部规划。
const double kStuckDetourTime = 0.10;
// 分轴滑动里"这个轴到底动没动"的判定阈值 (见 moveTo)
const double kMoveEps = 1e-9;

// ---- 局部寻路 ----
// 算法本体与参数在 test/game/unit_local_path.cpp / unit_local_path.h:
// 细网格 (格子 = 一个身位) + 两遍 A* (偏左/偏右) 加权随机。测试台与这里共用同一份。
// 下面两个只管"什么时候跑":
const double kLocalRepathTime = 0.12;          // 微路径复算间隔 (秒)
const double kLocalNearRadius = kTile * 3.0;   // 附近没单位就不跑局部规划
const double kLocalWaitTime = 0.12;            // 被彻底围住时原地等这么久再重算
// 用共享实现的默认参数 (和 test_game_path_cross 完全一致)
const UnitLocalPath::Params kLocalParams;

double dist2(double ax, double ay, double bx, double by)
{
    const double dx = bx - ax, dy = by - ay;
    return dx * dx + dy * dy;
}

JZColor teamColor(WarScene::Team team)
{
    return team == WarScene::Team::Blue
        ? JZColor(90, 170, 255) : JZColor(255, 110, 110);
}

const char* teamName(WarScene::Team team)
{
    return team == WarScene::Team::Blue ? "BLUE" : "RED";
}

// 兵种属性实现已拆到 war_unit_types.cpp; 这里保留短名, 场景调用点不用大改。
const char* unitName(WarScene::UnitKind kind) { return WarUnitType::name(kind); }
const char* unitResName(WarScene::UnitKind kind) { return WarUnitType::resName(kind); }
int unitCost(WarScene::UnitKind kind) { return WarUnitType::cost(kind); }
double unitHp(WarScene::UnitKind kind) { return WarUnitType::hp(kind); }
double unitDamage(WarScene::UnitKind kind) { return WarUnitType::damage(kind); }
double unitRange(WarScene::UnitKind kind) { return WarUnitType::range(kind); }
double unitSpeed(WarScene::UnitKind kind) { return WarUnitType::speed(kind); }
int unitIndex(WarScene::UnitKind kind) { return WarUnitType::index(kind); }

const char* orderName(WarScene::Order order)
{
    switch (order) {
    case WarScene::Order::Move:         return "Move";
    case WarScene::Order::AttackMove:   return "AttackMove";
    case WarScene::Order::AttackUnit:   return "AttackTarget";
    case WarScene::Order::AttackCastle: return "Siege";
    case WarScene::Order::Patrol:       return "Patrol";
    case WarScene::Order::Hold:         return "Hold";
    case WarScene::Order::Follow:       return "Follow";
    case WarScene::Order::Gather:       return "Gather";
    case WarScene::Order::Guard:
    default:                            return "Guard";
    }
}

const char* pendingCommandName(WarScene::PendingCommand cmd)
{
    switch (cmd) {
    case WarScene::PendingCommand::Move:       return "Move: click ground";
    case WarScene::PendingCommand::AttackMove: return "AttackMove: click ground/target";
    case WarScene::PendingCommand::Patrol:     return "Patrol: click points (P/right-click done)";
    case WarScene::PendingCommand::None:
    default:                                   return "None";
    }
}

} // namespace

WarScene::WarScene()
{
    // 素材由 WarLoadingScene 分步加载; 构造保持轻量, 避免卡住加载画面。
}

void WarScene::onShow()
{
    // 建一局完整的初始状态供渲染/相机用。RL 模式下这局不算"开始":
    // update 会因 sessionActive()==false 挂起逻辑, 真正开局由 start 命令触发。
    setFocus();
    resetBattle();
    camera().setWorldBounds(mapExtent());
    camera().setZoom(1.0);

    if (!m_envServer) {
        JZGameAudio* audio = JZGameAudio::instance();
        audio->init();                 // 没设备时 play 全是空操作
        if (m_hasBgm)
            audio->playMusic(kAudioBgm, true, 400);
    }
}

void WarScene::onHide()
{
    JZGameAudio* audio = JZGameAudio::instance();
    audio->stopAllSounds(100);
    audio->stopMusic(200);
    m_battleVoice = 0;
    m_battleLayerOn = false;
}

JZRectF WarScene::mapExtent() const
{
    return JZRectF(0, 0, kCols * kTile, kRows * kTile);
}

bool WarScene::inMap(int c, int r) const
{
    return c >= 0 && r >= 0 && c < kCols && r < kRows;
}

std::vector<WarScene::Cell> WarScene::footprint(int anchorC, int anchorR) const
{
    static const int kShape[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    std::vector<Cell> out;
    for (const auto& d : kShape) {
        const int c = anchorC + d[0];
        const int r = anchorR + d[1];
        if (inMap(c, r))
            out.emplace_back(c, r);
    }
    return out;
}

void WarScene::buildMap(uint32_t seed)
{
    // seed=0 保留旧的"每局随机"语义; RL 的 reset(seed) 传非 0 值保证可复现。
    const rectmap::Result gen = rectmap::generate(
        kCols, kRows, seed ? seed : rectmap::randomSeed());
    m_seed = gen.seed;
    m_rngState = m_seed ? m_seed : 1u;   // 同一张地图 -> 同一串局部让路选择 (可复现)
    m_bridgeRows = gen.bridgeRows;
    m_riverCenter = gen.riverCenter;
    m_riverWidth = gen.riverWidth;
    m_blueGuards = gen.blueGuards;
    m_redGuards = gen.redGuards;

    // 语义层: 玩法碰撞只看这张图; 三张渲染层由自动选砖器从语义图生成。
    m_terrain.setTileset(m_tileset);
    m_terrain.setGrid(JZTileMap::Grid::Rect);
    // setTileset 默认把所有 id 标成实心, 草地/道路必须显式解除。
    m_terrain.setSolid(kSemGrass, false);
    m_terrain.setSolid(kSemRoad, false);
    m_terrain.setSolid(kSemSea, true);
    m_terrain.setTiles(kCols, kRows, gen.tiles);

    // 寻路工作缓冲跟着地图走: 地图定了就分配一次, 之后每次重寻路只换 Options。
    m_finder.reset(new JZTilePathFinder(m_terrain));
    m_finder->prepare();

    // 草地只有一种地貌, 16 张是同质贴图 -> 走变体池, 按格子 hash 挑, 不参与掩码。
    std::vector<int> grassPool;
    for (int i = 0; i < m_grassCount; ++i)
        grassPool.push_back(m_grassBase + i);
    JZTileAutoTiler grass;
    grass.setTerrainId(kSemGrass);
    grass.setNeighbors(JZTileAutoTiler::Neighbors::Four);
    grass.setOtherTile(m_grassBase);
    grass.setVariantPool(grassPool);
    grass.setOutOfBounds(JZTileAutoTiler::OutOfBounds::Same);
    // 道路: 4 邻 16 掩码, 朝向已在导出期烘焙好。
    JZTileAutoTiler road;
    road.setTerrainId(kSemRoad);
    road.setNeighbors(JZTileAutoTiler::Neighbors::Four);
    road.setOtherTile(-1);
    road.setTable(m_roadByMask);
    road.setFallback(m_roadByMask[0xF]);
    road.setOutOfBounds(JZTileAutoTiler::OutOfBounds::Same);
    // 海面: 八邻 + 角位归并 = blob47; 47 个掩码在导出期按象限合成好了岸线,
    // 台阶海岸也不会再落到"最近砖"上。
    JZTileAutoTiler sea;
    sea.setTerrainId(kSemSea);
    sea.setNeighbors(JZTileAutoTiler::Neighbors::Eight);
    sea.setCornerMerge(true);
    sea.setOtherTile(-1);
    sea.setTable(m_seaByMask);
    sea.setFallback(m_seaWater);
    sea.setOutOfBounds(JZTileAutoTiler::OutOfBounds::Same);

    for (JZTileMap* layer : {&m_map, &m_roadMap, &m_seaMap}) {
        layer->setTileset(m_tileset);
        layer->setGrid(JZTileMap::Grid::Rect);
    }
    grass.apply(m_terrain, m_map);
    road.apply(m_terrain, m_roadMap);
    sea.apply(m_terrain, m_seaMap);

    // 城堡位置固定 (各占 2x2 格); 随机生成器已保证城堡及其外圈是草地。
    m_castles.clear();
    // Castle 含 unique_ptr<JZUtilityAI>, 不可拷贝 → 就地构造, 不用临时对象 push_back 拷贝。
    m_castles.emplace_back();
    m_castles.back().team = Team::Blue;
    m_castles.back().cells = rectmap::castleCells(kCols, kRows, 0);
    m_castles.back().art = m_castleArt[(int)Team::Blue];
    m_castles.emplace_back();
    m_castles.back().team = Team::Red;
    m_castles.back().cells = rectmap::castleCells(kCols, kRows, 1);
    m_castles.back().art = m_castleArt[(int)Team::Red];

    // 金矿: 中心对称的 4 座, 谁先派兵站到旁边归谁。
    m_mines.clear();
    for (const rectmap::Cell& mc : gen.mines) {
        Mine m;
        m.cell = mc;
        m.owner = -1;
        m.capture = 0;
        m_mines.push_back(m);
    }

    std::printf("[war] map seed %u  bridges %zu (", m_seed, m_bridgeRows.size());
    for (size_t i = 0; i < m_bridgeRows.size(); ++i) {
        // 堤道是 3 格宽 (中心行 ±1), 这里打出来方便核对
        std::printf("%s%d-%d", i ? ", " : "",
                    m_bridgeRows[i] - 1, m_bridgeRows[i] + 1);
    }
    std::printf(")  mines %zu  guards %zu/%zu\n",
                m_mines.size(), m_blueGuards.size(), m_redGuards.size());
    std::fflush(stdout);
}

const char* WarScene::loadStepName(int step)
{
    static const char* const names[] = {
        "读取资源清单 / 检查音频",
        "加载地形 / 城堡图集",
        "加载蓝方兵种动画",
        "加载红方兵种动画",
    };
    return step >= 0 && step < loadStepCount() ? names[step] : "完成";
}

bool WarScene::loadNextStep()
{
    JZGameResourceManager* res = &m_res;
    switch (m_loadStep) {
    case 0: {
        const MiniParticleArt& art = miniParticleArt();
        m_particles.setTexture(art.atlas, art.frames);
        m_particles.setCapacity(384);

        const std::string manifest = std::string(jzApp->applicationDirPath()) +
                                     "/war_assets/manifest.json";
        const bool hasManifest = res->loadManifest(manifest);
        WarSkills::instance().setResourceManager(res);
        JZGameAudio::instance()->setResourceManager(res);
        initAudio();   // 只探测一次, 缺文件后续完全静音 (不打 warning)
        // 无素材直接报错退出 (不再运行时生成 SVG): 素材由 tools/gen_placeholder_assets.py
        // 或 tools/export_assets.py 离线生成。退出码非 0 让脚本能区分"跑完 vs 缺素材"。
        const bool terrainOk = hasManifest && !res->pixmap("terrain").isNull();
        const bool mineOk = hasManifest && !res->pixmap("gold_mine").isNull();
        if (!hasManifest || !terrainOk || !mineOk) {
            std::printf("[war] FATAL: manifest=%d terrain=%d gold_mine=%d. "
                        "Run tools/gen_placeholder_assets.py or tools/export_assets.py first.\n",
                        (int)hasManifest, (int)terrainOk, (int)mineOk);
            std::fflush(stdout);
            if (jzApp) jzApp->exit(2);
            return false;
        }
        break;
    }
    case 1: {
        m_atlas = res->pixmap("terrain");
        m_tileset = JZTileset(m_atlas, kTile, kTile);
        m_mineArt = res->pixmap("gold_mine");
        m_castleArt[0] = res->pixmap("castle_blue");
        m_castleArt[1] = res->pixmap("castle_red");

        // 掩码表从 terrain.json 读, manifest 只给路径; 不再有生成的 C++ 头。
        auto readIntArray = [](const Json::Value& v, std::vector<int>& out) {
            out.clear();
            if (!v.isArray())
                return false;
            for (const Json::Value& item : v)
                out.push_back(item.asInt());
            return true;
        };
        std::string terrainText;
        const std::string terrainPath = res->terrainPath();
        Json::Value terrain;
        Json::Reader reader;
        const bool ok = !terrainPath.empty() &&
                        res->readFile(terrainPath, terrainText) &&
                        reader.parse(terrainText, terrain) &&
                        readIntArray(terrain["road"]["byMask"], m_roadByMask) &&
                        readIntArray(terrain["sea"]["byMask"], m_seaByMask);
        if (ok) {
            m_grassBase = terrain["grass"]["base"].asInt();
            m_grassCount = terrain["grass"]["count"].asInt();
            m_roadBase = terrain["road"]["base"].asInt();
            m_seaBase = terrain["sea"]["base"].asInt();
            m_seaWater = terrain["sea"]["water"].asInt();
        }
        if (!ok || m_roadByMask.size() != 16 || m_seaByMask.size() != 256) {
            std::printf("[war] FATAL: terrain def missing/bad: %s\n",
                        terrainPath.c_str());
            std::fflush(stdout);
            if (jzApp) jzApp->exit(2);
            return false;
        }
        break;
    }
    case 2:
    case 3: {
        const Team team = (m_loadStep == 2) ? Team::Blue : Team::Red;
        const char* suffix = team == Team::Blue ? "_blue" : "_red";
        const int t = (int)team;
        const int kinds = std::min((int)UnitKind::Count, WarSkills::instance().unitCount());
        for (; m_loadKind < kinds; ++m_loadKind) {
            const char* name = unitResName((UnitKind)m_loadKind);
            const std::string setName = std::string(name) + suffix;
            if (team == Team::Blue)
                m_unitIcons[m_loadKind] = res->pixmap(std::string("unit_") + name);
            m_unitActions[t][m_loadKind] = res->actions(setName);
            if (!m_unitActions[t][m_loadKind]) {
                std::printf("[war] FATAL: missing actionSet '%s' in manifest\n", setName.c_str());
                std::fflush(stdout);
                if (jzApp) jzApp->exit(2);
                return false;
            }
        }
        m_loadKind = 0;   // 下一队从头开始
        break;
    }
    default:
        return true;
    }
    ++m_loadStep;
    return true;
}

void WarScene::initAudio()
{
    m_hasBgm = audioFileExists(&m_res, kAudioBgm);
    m_hasBattle = audioFileExists(&m_res, kAudioBattle);
    m_hasSelect = audioFileExists(&m_res, kAudioSelect);
    for (int i = 0; i < 3; ++i)
        m_hasHit[i] = audioFileExists(&m_res, kAudioHits[i]);
}

void WarScene::stopBattleLayer(int fadeMs)
{
    if (m_battleLayerOn && m_battleVoice)
        JZGameAudio::instance()->stop(m_battleVoice, fadeMs);
    m_battleVoice = 0;
    m_battleLayerOn = false;
}

void WarScene::updateAudio()
{
    JZGameAudio* audio = JZGameAudio::instance();
    const bool combat = !m_finished && m_elapsed < m_combatUntil;
    if (combat && !m_battleLayerOn && m_hasBattle) {
        m_battleVoice = audio->play(kAudioBattle, 0.55f, true, 500);
        m_battleLayerOn = m_battleVoice != 0;
    } else if (!combat && m_battleLayerOn) {
        stopBattleLayer(500);
    }
}

void WarScene::playSelectSound()
{
    if (m_hasSelect)
        JZGameAudio::instance()->play(kAudioSelect, 0.45f);
}

void WarScene::playHitSound(const Unit& victim)
{
    // 只给当前屏幕内的命中配音, 屏外群殴不占声道。
    if (!isWorldVisible(victim.body(), 24))
        return;
    JZGameAudio* audio = JZGameAudio::instance();
    if (!audio->isReady() || audio->activeVoices() >= 12)
        return;
    if (m_elapsed - m_lastHitSound < kHitSoundGap)
        return;

    int idx = m_hitSoundSeq % 3;
    if (!m_hasHit[idx]) {
        idx = -1;
        for (int k = 0; k < 3; ++k) {
            if (m_hasHit[k]) {
                idx = k;
                break;
            }
        }
    }
    if (idx < 0)
        return;

    // 离屏幕中心越远越轻, 和"当前屏幕中的"音量衰减一致。
    const JZRectF view = visibleWorld();
    const double dx = victim.x - (view.x() + view.width() * 0.5);
    const double dy = victim.y - (view.y() + view.height() * 0.5);
    const double maxD = std::max(1.0, std::max(view.width(), view.height()) * 0.5);
    const double atten = std::max(0.3, 1.0 - std::sqrt(dx * dx + dy * dy) / maxD);
    const float vol = (float)((0.45 + 0.10 * (m_hitSoundSeq % 5)) * atten);
    audio->play(kAudioHits[idx], vol);
    ++m_hitSoundSeq;
    m_lastHitSound = m_elapsed;
}

void WarScene::resetBattle(uint32_t seed)
{
    buildMap(seed);              // R 键重开 = 换一张随机地图; RL 可传固定 seed
    m_units.clear();
    m_arrows.clear();
    m_particles.clear();
    m_selectedId = -1;
    m_selectedIds.clear();
    for (auto& group : m_controlGroups)
        group.clear();
    m_pendingCommand = PendingCommand::None;
    m_patrolDraft.clear();
    m_dragSelecting = false;
    m_nextId = 1;
    m_elapsed = 0;
    m_finished = false;
    m_stats.reset();
    m_minimapDrag = false;
    stopBattleLayer(0);
    m_combatUntil = 0;
    m_lastHitSound = -1.0;
    for (Castle& c : m_castles) {
        c.hp = c.maxHp = kCastleHp;
        c.gold = kStartGold;
        c.spawnTimer = 0;
        attachStrategy(c);              // 战略效用: 每局重建 (闭包绑定当前 team 索引)
        c.strategyChoice.clear();
        c.strategyScore = 0;
    }
    for (Mine& m : m_mines) {
        m.owner = -1;
        m.capture = 0;
    }
    // 开局在桥头放 4 个驻守单位 (免费), 不操作也能看到"自动交战 + 打完回位"
    spawnInitialGuards();

    // 相机先对准地图中部 (两座桥的战场), 蓝方城堡在左下, 可用小地图/方向键过去
    const JZRectF ext = mapExtent();
    camera().setPosition(ext.width() * 0.5, ext.height() * 0.5);

    m_envDamageEnemyCastle = 0;
    m_envDamageOwnCastle = 0;
    m_envKills = 0;
    m_envDeaths = 0;
    m_envMinesGained = 0;
    m_envMinesLost = 0;
}

bool WarScene::castleOccupies(int col, int row) const
{
    for (const Castle& c : m_castles)
        for (const Cell& cell : c.cells)
            if (cell.first == col && cell.second == row)
                return true;
    return false;
}

bool WarScene::mineOccupies(int col, int row) const
{
    return mineIndexAt(col, row) >= 0;
}

int WarScene::mineIndexAt(int col, int row) const
{
    for (size_t i = 0; i < m_mines.size(); ++i) {
        if (m_mines[i].cell.first == col && m_mines[i].cell.second == row)
            return (int)i;
    }
    return -1;
}

bool WarScene::walkableAt(int col, int row) const
{
    if (!inMap(col, row))
        return false;
    const int id = m_terrain.tileAt(col, row);
    return (id < 0 || !m_terrain.isSolidId(id)) &&
           !castleOccupies(col, row) && !mineOccupies(col, row);
}

WarScene::Cell WarScene::spawnCell(const Castle& c) const
{
    // 优先找一个"附近没有单位"的空格, 避免一群人叠在同一个出生点
    Cell fallback{-1, -1};
    for (const Cell& base : c.cells) {
        for (const auto& d : kRectNeighbors) {
            const int nc = base.first + d[0], nr = base.second + d[1];
            if (!walkableAt(nc, nr))
                continue;
            if (fallback.first < 0)
                fallback = {nc, nr};
            bool occupied = false;
            m_units.forEach([&](JZSprite& s) {
                const Unit& u = static_cast<const Unit&>(s);
                if (u.cell.first == nc && u.cell.second == nr)
                    occupied = true;
            });
            if (!occupied)
                return {nc, nr};
        }
    }
    if (fallback.first >= 0)
        return fallback;
    return c.cells.front();
}

WarScene::Cell WarScene::castleApproach(const Castle& c, const Unit& u) const
{
    Cell best{-1, -1};
    double bestD = 1e100;
    for (const Cell& base : c.cells) {
        for (const auto& d : kRectNeighbors) {
            const int nc = base.first + d[0], nr = base.second + d[1];
            if (!walkableAt(nc, nr))
                continue;
            double x = 0, y = 0;
            m_map.tileCenter(nc, nr, x, y);
            const double d = (x - u.x) * (x - u.x) + (y - u.y) * (y - u.y);
            if (d < bestD) { bestD = d; best = {nc, nr}; }
        }
    }
    if (best.first < 0)
        return u.cell;
    return best;
}

WarScene::Unit* WarScene::findUnit(int id)
{
    Unit* found = nullptr;
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.id == id)
            found = &u;
    });
    return found;
}

WarScene::Unit* WarScene::unitAt(double x, double y, int team)
{
    Unit* best = nullptr;
    double bestD = 28.0 * 28.0;
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.dead)
            return;
        if (team >= 0 && (int)u.team != team)
            return;
        const double dx = u.x - x, dy = u.y - y;
        const double d = dx * dx + dy * dy;
        if (d < bestD) { bestD = d; best = &u; }
    });
    return best;
}

WarScene::Unit* WarScene::nearestEnemy(const Unit& u, double maxDist)
{
    Unit* best = nullptr;
    double bestD = maxDist;
    m_units.forEach([&](JZSprite& s) {
        Unit& o = static_cast<Unit&>(s);
        if (&o == &u || o.team == u.team || o.dead || o.hp <= 0)
            return;
        const double dx = o.x - u.x, dy = o.y - u.y;
        const double d = std::sqrt(dx * dx + dy * dy);
        if (d < bestD) { bestD = d; best = &o; }
    });
    return best;
}

int WarScene::unitCount(Team team) const
{
    int n = 0;
    m_units.forEach([&](const JZSprite& s) {
        const Unit& u = static_cast<const Unit&>(s);
        if (u.team == team && !u.dead)
            ++n;
    });
    return n;
}

int WarScene::mineOwnerAt(int c, int r) const
{
    for (const Mine& m : m_mines)
        if (m.cell.first == c && m.cell.second == r)
            return m.owner;
    return -1;
}

void WarScene::castleCenter(const Castle& c, double& x, double& y) const
{
    x = y = 0;
    if (c.cells.empty())
        return;
    for (const Cell& cell : c.cells) {
        double cx = 0, cy = 0;
        m_map.tileCenter(cell.first, cell.second, cx, cy);
        x += cx;
        y += cy;
    }
    x /= (double)c.cells.size();
    y /= (double)c.cells.size();
}

void WarScene::setAction(Unit& u, const std::string& name)
{
    if (u.action == name)
        return;
    if (u.playAction(name))
        u.action = name;
}

void WarScene::repathTo(Unit& u, Cell goal)
{
    JZTilePathFinder::Options opt;
    opt.rectDiagonal = true;        // H3 大地图是方格 8 向移动
    opt.walkable = [this](int c, int r, int) { return walkableAt(c, r); };
    if (!m_finder)
        return;
    m_finder->setOptions(std::move(opt));
    std::vector<Cell> path;
    u.pathGoal = goal;
    u.repathCd = 0.7;
    if (!m_finder->find(u.cell.first, u.cell.second, goal.first, goal.second, path)) {
        u.path.clear();
        u.pathIndex = 0;
        u.repathCd = 0.9;      // 失败也别每帧重算
        return;
    }
    u.path = std::move(path);
    u.pathIndex = u.path.size() > 1 ? 1 : 0;
}

void WarScene::faceTo(Unit& u, double tx)
{
    if (std::abs(tx - u.x) > 1.0)
        u.faceLeft = tx < u.x;
    u.flipX = u.faceLeft;
}

bool WarScene::moveTo(Unit& u, Cell goal, double dt)
{
    // 脚下格每帧同步: 走在两格之间时 u.cell 是"身后"那格, 拿它当起点/圆心会倒退。
    int cc = 0, cr = 0;
    if (m_map.cellAtWorld(u.x, u.y, cc, cr))
        u.cell = Cell(cc, cr);

    if (u.cell == goal) {
        u.localPath.clear();
        u.localIndex = 0;
        return true;
    }

    const bool goalChanged = u.pathGoal != goal;
    // 局部微路径不挡全局重算: 它只改"怎么走", 不改"去哪"。
    if (goalChanged || u.path.empty() || u.pathIndex >= u.path.size() ||
        u.repathCd <= 0) {
        if (goalChanged) {
            u.localPath.clear();
            u.localIndex = 0;
        }
        repathTo(u, goal);
        if (u.path.empty() || u.pathIndex >= u.path.size()) {
            setAction(u, "idle");
            return false;
        }
    }

    setAction(u, "move");

    // 被彻底围住: 原地等 (别朝正前方硬顶, 顶只会把僵局顶得更死)
    if (u.localWait > 0) {
        u.localWait -= dt;
        u.blocked = true;
        return false;
    }

    // 局部规划: 附近有人才跑 (空地上跟以前完全一致, 不多花销), 每 kLocalRepathTime 一次。
    if (u.localRepathCd > 0)
        u.localRepathCd -= dt;
    if (u.localIndex >= u.localPath.size() && u.localRepathCd <= 0 &&
        anyUnitNear(u, kLocalNearRadius)) {
        u.localRepathCd = kLocalRepathTime;
        if (!planLocal(u)) {
            u.localPath.clear();
            u.localIndex = 0;
        }
    }

    const bool usingLocal = u.localIndex < u.localPath.size();
    double tx = 0, ty = 0;
    if (usingLocal) {
        tx = u.localPath[u.localIndex].first;
        ty = u.localPath[u.localIndex].second;
    } else {
        m_map.tileCenter(u.path[u.pathIndex].first, u.path[u.pathIndex].second, tx, ty);
    }

    const double dx = tx - u.x, dy = ty - u.y;
    faceTo(u, tx);
    const double d = std::sqrt(dx * dx + dy * dy);
    // Buff 移速修饰 (两段式: 先加减再乘倍率)
    const double step = buffMoveMod(u).apply(unitSpeed(u.kind)) * dt;
    // 微路径的点是连续坐标, 到点判定收紧 (否则会在点附近抖)
    const double snap = usingLocal ? 3.0 : step + 2.0;

    bool moved = false;
    if (d <= step + snap) {
        if (canStand(u, tx, ty)) {
            u.x = tx;
            u.y = ty;
            moved = true;
            if (usingLocal) {
                ++u.localIndex;
                if (u.localIndex >= u.localPath.size()) {
                    // 微路径走完: 人已经偏离原线, 剩下的全局路点作废 -> 立刻重算一次
                    u.localPath.clear();
                    u.localIndex = 0;
                    u.repathCd = 0;
                }
            } else {
                ++u.pathIndex;
                if (u.pathIndex >= u.path.size())
                    return true;
            }
        }
    } else {
        const double nx = u.x + dx / d * step;
        const double ny = u.y + dy / d * step;
        if (canStand(u, nx, ny)) {
            u.x = nx;
            u.y = ny;
            moved = true;
        } else {
            // 分轴滑动: 大格路径不丢, 只绕过障碍边缘。
            // ⚠ 只有**真的产生位移**才算 moved: 目标同一行/列时 dy (或 dx) 恰好是 0,
            //   canStand(u, u.x, ny) 测的就是自己当前位置、恒真 → 每帧报"动了"却一步没走,
            //   blocked/stuckTimer 永远不涨 ⇒ 相向而行的两个单位永久卡死。
            if (std::abs(nx - u.x) > kMoveEps && canStand(u, nx, u.y)) {
                u.x = nx;
                moved = true;
            }
            if (std::abs(ny - u.y) > kMoveEps && canStand(u, u.x, ny)) {
                u.y = ny;
                moved = true;
            }
        }
    }

    if (moved) {
        u.blocked = false;
        u.stuckTimer = 0;
    } else {
        u.blocked = true;
        u.stuckTimer += dt;
        if (u.stuckTimer >= kStuckDetourTime) {
            // 顶住了: 先随机挪一步 (对称僵局靠"再规划一次"是出不来的), 挪不了再等。
            u.stuckTimer = 0;
            u.localPath.clear();
            u.localIndex = 0;
            u.localRepathCd = 0;
            randomWalk(u);
        }
    }
    return false;
}

bool WarScene::inAttackRange(const Unit& u, const Unit& v) const
{
    const double dx = v.x - u.x, dy = v.y - u.y;
    return dx * dx + dy * dy <= unitRange(u.kind) * unitRange(u.kind);
}

// 直接朝一个点走 (贴身追击用): 与 moveTo 同一套碰撞/滑动/卡住处理, 但不走格子路径。
void WarScene::stepToward(Unit& u, double tx, double ty, double dt)
{
    setAction(u, "move");
    faceTo(u, tx);
    const double dx = tx - u.x, dy = ty - u.y;
    const double d = std::sqrt(dx * dx + dy * dy);
    const double step = buffMoveMod(u).apply(unitSpeed(u.kind)) * dt;

    bool moved = false;
    if (d > 1e-6) {
        const double nx = u.x + dx / d * step;
        const double ny = u.y + dy / d * step;
        if (canStand(u, nx, ny)) {
            u.x = nx;
            u.y = ny;
            moved = true;
        } else {
            // 分轴滑动: 贴着对方圆边时只走能走的那一轴
            if (std::abs(nx - u.x) > kMoveEps && canStand(u, nx, u.y)) {
                u.x = nx;
                moved = true;
            }
            if (std::abs(ny - u.y) > kMoveEps && canStand(u, u.x, ny)) {
                u.y = ny;
                moved = true;
            }
        }
    }

    u.blocked = !moved;
    if (moved) {
        u.stuckTimer = 0;
    } else {
        u.stuckTimer += dt;
        if (u.stuckTimer >= kStuckDetourTime) {
            // 追不到 (被人挤住): 先随机挪一步, 别原地干瞪眼
            u.stuckTimer = 0;
            u.localPath.clear();
            u.localIndex = 0;
            u.localRepathCd = 0;
            randomWalk(u);
        }
    }
}

bool WarScene::canStandTerrain(const Unit& u, double x, double y) const
{
    const double r = u.hitRadius > 0 ? u.hitRadius : 12.0;
    const JZRectF area = JZRectF::fromCenter(x, y, r * 2.0, r * 2.0);
    const JZShape2D self = JZShape2D::circle(x, y, r);

    // 只查候选点附近: JZTileMap 已经把 area 覆盖的格子范围算好了。
    bool blocked = false;
    m_terrain.forEachSolid(area, [&](const JZRectF& b, int) {
        if (JZShape2D::rect(b).intersects(self))
            blocked = true;
    });
    if (blocked)
        return false;

    const int c0 = std::max(0, std::min(kCols - 1, (int)std::floor(area.x() / kTile)));
    const int c1 = std::max(0, std::min(kCols - 1,
                   (int)std::floor((area.x() + area.width()) / kTile)));
    const int r0 = std::max(0, std::min(kRows - 1, (int)std::floor(area.y() / kTile)));
    const int r1 = std::max(0, std::min(kRows - 1,
                   (int)std::floor((area.y() + area.height()) / kTile)));
    for (int row = r0; row <= r1; ++row) {
        for (int col = c0; col <= c1; ++col) {
            if (!castleOccupies(col, row) && !mineOccupies(col, row))
                continue;
            if (JZShape2D::rect(m_map.tileBody(col, row)).intersects(self))
                return false;
        }
    }
    return true;
}

bool WarScene::canStand(const Unit& u, double x, double y) const
{
    if (!canStandTerrain(u, x, y))
        return false;

    const double r = u.hitRadius > 0 ? u.hitRadius : 12.0;
    const JZShape2D self = JZShape2D::circle(x, y, r);

    bool hitOther = false;
    m_units.forEach([&](const JZSprite& sprite) {
        if (hitOther)
            return;
        const Unit& other = static_cast<const Unit&>(sprite);
        if (other.id == u.id || other.dead)
            return;
        const double orad = other.hitRadius > 0 ? other.hitRadius : 12.0;
        if (JZShape2D::circle(other.x, other.y, orad).intersects(self))
            hitOther = true;
    });
    return !hitOther;
}

bool WarScene::anyUnitNear(const Unit& u, double radius) const
{
    // 只做"附近有没有人"的查询, 不涉及算法, 所以就在场景里直接数 (不分配)
    bool near = false;
    m_units.forEach([&](const JZSprite& sprite) {
        if (near)
            return;
        const Unit& other = static_cast<const Unit&>(sprite);
        if (other.id == u.id || other.dead || other.hp <= 0)
            return;
        if (dist2(u.x, u.y, other.x, other.y) < radius * radius)
            near = true;
    });
    return near;
}

void WarScene::collectBlockers(const Unit& u,
                               std::vector<UnitLocalPath::Blocker>& out) const
{
    out.clear();
    m_units.forEach([&](const JZSprite& sprite) {
        const Unit& other = static_cast<const Unit&>(sprite);
        if (other.id == u.id || other.dead || other.hp <= 0)
            return;
        UnitLocalPath::Blocker b;
        b.x = other.x;
        b.y = other.y;
        b.r = other.hitRadius > 0 ? other.hitRadius : 12.0;
        out.push_back(b);
    });
}

// 局部寻路: 算法在 test/game/unit_local_path.cpp (与 test_game_path_cross 共用同一份)。
// 细网格 (格子 = 一个身位) + 两遍 A* (偏左/偏右) 加权随机, 幅度是"一个身位"级别。
void WarScene::makeLocalInput(const Unit& u, UnitLocalPath::Input& in)
{
    collectBlockers(u, m_localBlockers);

    in.map = &m_map;
    in.x = u.x;
    in.y = u.y;
    in.radius = u.hitRadius > 0 ? u.hitRadius : 12.0;
    in.goalCell = u.pathGoal;
    in.path = &u.path;
    in.pathIndex = u.pathIndex;
    in.blockers = &m_localBlockers;
    in.rng = &m_rngState;
    in.preferSide = u.localSide;
    in.terrainOk = [this, &u](double x, double y) { return canStandTerrain(u, x, y); };
}

bool WarScene::planLocal(Unit& u)
{
    UnitLocalPath::Input in;
    makeLocalInput(u, in);

    UnitLocalPath::Result res;
    if (!UnitLocalPath::plan(in, kLocalParams, res)) {
        // 彻底没路: 原地等一小会儿再试 (以前是继续朝正前方硬顶)
        if (res.outcome == UnitLocalPath::Result::NoRoute)
            u.localWait = kLocalWaitTime;
        return false;
    }

    u.localPath = res.path;
    u.localIndex = 0;
    u.localSide = res.picked == 0 ? 1 : -1;
    return !u.localPath.empty();
}

// 随机游走: 顶死了就随机挪一步 (打散对称僵局)
bool WarScene::randomWalk(Unit& u)
{
    UnitLocalPath::Input in;
    makeLocalInput(u, in);

    UnitLocalPath::Result res;
    if (!UnitLocalPath::randomStep(in, kLocalParams, res)) {
        u.localWait = kLocalWaitTime;
        return false;
    }
    u.localPath = res.path;
    u.localIndex = 0;
    return true;
}

WarScene::Cell WarScene::approachCellFor(const Unit& u, const Unit& target) const
{
    const double range = unitRange(u.kind);
    Cell best{-1, -1};
    double bestScore = 1e100;
    // 优先找“能站、且在攻击射程内”的邻格; 没有就退回任意可站邻格。
    for (int pass = 0; pass < 2 && best.first < 0; ++pass) {
        for (const auto& d : kRectNeighbors) {
            const int c = target.cell.first + d[0], r = target.cell.second + d[1];
            if (!walkableAt(c, r))
                continue;
            double cx = 0, cy = 0;
            m_map.tileCenter(c, r, cx, cy);
            if (!canStand(u, cx, cy))
                continue;
            const double dTarget = std::sqrt(dist2(cx, cy, target.x, target.y));
            if (pass == 0 && dTarget > range)
                continue;
            const double score = dist2(cx, cy, u.x, u.y) + dTarget * dTarget;
            if (score < bestScore) {
                bestScore = score;
                best = {c, r};
            }
        }
    }
    return best.first >= 0 ? best : target.cell;
}

void WarScene::attackUnit(Unit& u, Unit& v)
{
    u.blocked = false;
    u.stuckTimer = 0;
    u.localPath.clear();
    u.localIndex = 0;
    if (u.atkCd <= 0) {
        ++m_swings;
        m_stats.recordSwing((int)u.team, (int)u.kind);
        if (getenv("WAR_TRACE") && m_swings % 10 == 1)
            std::printf("[war] swing#%d %s#%d(%s) -> #%d(%s) dist=%.0f\n",
                        m_swings, teamName(u.team), u.id, unitName(u.kind),
                        v.id, unitName(v.kind),
                        std::sqrt(dist2(u.x, u.y, v.x, v.y)));
        u.targetId = v.id;
        u.targetCastle = -1;
        // OnAttack 触发器: 效果链决定挂什么 Buff / 做什么准备 (冲锋等)。
        WarEffectContext ctx;
        ctx.target = &v;
        ctx.x = v.x; ctx.y = v.y;
        fireTriggers(u, WarTrigger::OnAttack, ctx);
        u.action.clear();          // 允许同一动作重播
        setAction(u, "attack");
        u.atkCd = 0.9;
    } else if (u.action != "attack" || !u.isAnimPlaying()) {
        setAction(u, "idle");
    }
}

bool WarScene::nearCastle(const Unit& u, const Castle& c) const
{
    for (const Cell& cell : c.cells) {
        double x = 0, y = 0;
        m_map.tileCenter(cell.first, cell.second, x, y);
        const double dx = x - u.x, dy = y - u.y;
        if (dx * dx + dy * dy < (kTile * 1.7) * (kTile * 1.7))
            return true;
    }
    return false;
}

void WarScene::attackCastle(Unit& u, int castleIndex)
{
    u.blocked = false;
    u.stuckTimer = 0;
    u.localPath.clear();
    u.localIndex = 0;
    Castle& c = m_castles[castleIndex];
    double ex = 0, ey = 0, n = 0;
    for (const Cell& cell : c.cells) {
        double x = 0, y = 0;
        m_map.tileCenter(cell.first, cell.second, x, y);
        ex += x; ey += y; ++n;
    }
    if (n > 0)
        faceTo(u, ex / n);
    if (u.atkCd <= 0) {
        u.targetCastle = castleIndex;
        u.targetId = -1;
        u.action.clear();
        setAction(u, "attack");
        u.atkCd = 1.1;
    } else if (u.action != "attack" || !u.isAnimPlaying()) {
        setAction(u, "idle");
    }
}

void WarScene::orderMove(Unit& u, Cell goal)
{
    WarUnitBehavior::orderMove(u, goal);   // 主动指令 = 解除站桩
}

void WarScene::orderAttackMove(Unit& u, Cell goal)
{
    WarUnitBehavior::orderAttackMove(u, goal);
}

void WarScene::orderAttackUnit(Unit& u, int targetId)
{
    WarUnitBehavior::orderAttackUnit(u, targetId);
}

void WarScene::orderAttackCastle(Unit& u, int castleIndex)
{
    WarUnitBehavior::orderAttackCastle(u, castleIndex);
}

void WarScene::orderPatrol(Unit& u, const std::vector<Cell>& points)
{
    WarUnitBehavior::orderPatrol(u, points);
}

void WarScene::orderFollow(Unit& u, int targetId)
{
    WarUnitBehavior::orderFollow(u, targetId);
}

void WarScene::orderGather(Unit& u, int mineIndex)
{
    if (mineIndex < 0 || mineIndex >= (int)m_mines.size())
        return;
    WarUnitBehavior::orderGather(u, mineIndex, m_mines[mineIndex].cell);
}

void WarScene::orderGuard(Unit& u)
{
    WarUnitBehavior::orderGuard(u);
}

void WarScene::orderHold(Unit& u)
{
    WarUnitBehavior::orderHold(u);
}

// ============================================================================
// 电脑方 AI: 每个红方单位一棵行为树 (JZBehaviorTree)。
// 节点里带 Running 位置记忆, 所以**不能跨单位共享同一个实例**; 结构统一由
// attachAi 搭, 差异靠参数/黑板。树只负责"现在该干什么"(下发 order),
// 怎么走/怎么打仍由 updateUnits 执行 —— 决策与执行分离。
// ============================================================================
const WarScene::Mine* WarScene::aiNearestFreeMine(const Unit& u,
                                                  double maxDist) const
{
    const Mine* best = nullptr;
    double bestD = maxDist * maxDist;
    for (const Mine& m : m_mines) {
        if (m.owner == (int)u.team)
            continue;                       // 已经是自己的
        double x = 0, y = 0;
        m_map.tileCenter(m.cell.first, m.cell.second, x, y);
        const double dx = x - u.x, dy = y - u.y;
        const double d = dx * dx + dy * dy;
        if (d < bestD) {
            bestD = d;
            best = &m;
        }
    }
    return best;
}

WarScene::Cell WarScene::aiMineApproach(const Mine& m, const Unit& u) const
{
    // 占矿判定是"相邻 8 格", 找一个离自己最近的可走相邻格
    Cell best{-1, -1};
    double bestD = 1e100;
    for (const auto& d : kRectNeighbors) {
        const int nc = m.cell.first + d[0], nr = m.cell.second + d[1];
        if (!walkableAt(nc, nr))
            continue;
        double x = 0, y = 0;
        m_map.tileCenter(nc, nr, x, y);
        const double dx = x - u.x, dy = y - u.y;
        const double dd = dx * dx + dy * dy;
        if (dd < bestD) {
            bestD = dd;
            best = {nc, nr};
        }
    }
    return best;
}

void WarScene::attachAi(Unit& u)
{
    u.ai = WarUnitAi(this).attach(u);
}

void WarScene::onUnitEvent(int id, const std::string& event)
{
    if (event != "hit")
        return;
    Unit* attacker = findUnit(id);
    if (!attacker)
        return;

    // 统计: 近战伤害只在动画的 hit 帧结算, 而结算要求 targetId 还挂着 ——
    // 这条日志用来确认"hit 帧到了但目标已经丢了"是不是"不会打人"的原因。
    ++m_hitTotal;
    m_stats.recordHit((int)attacker->team, (int)attacker->kind);
    if (attacker->kind != UnitKind::Archer)
        ++m_meleeHits;

    // hit 帧: 统一走 OnHit 触发器, 效果链决定"直接伤害 / 发射箭矢 / AOE / 特效"。
    // targetId 可能被上次 hit 清掉或目标死亡 → chaseId 兜底。
    int victimId = attacker->targetId;
    if (victimId < 0 && attacker->order == Order::AttackUnit)
        victimId = attacker->chaseId;
    Unit* victim = victimId >= 0 ? findUnit(victimId) : nullptr;
    if (victim && victim->dead)
        victim = nullptr;

    const double baseDamage = WarUnitBehavior::baseDamage(*attacker);

    WarEffectContext ctx;
    ctx.target = victim;
    ctx.value = baseDamage;
    ctx.x = victim ? victim->x : attacker->x;
    ctx.y = victim ? victim->y : attacker->y;
    fireTriggers(*attacker, WarTrigger::OnHit, ctx);
    consumeHitBuffs(*attacker);   // 冲锋等一次性 Buff 命中后移除

    if (!victim && attacker->targetId < 0) {
        ++m_hitOrphan;            // 目标确实没了 → 这一击落空, 属正常
        m_stats.recordOrphanHit();
    }

    // 攻城: 城堡不是 Unit, 不进技能效果链, 单独结算 (仍吃星级/Buff 加成)。
    if (attacker->targetCastle >= 0 &&
        attacker->targetCastle < (int)m_castles.size())
        damageCastle(attacker->targetCastle, baseDamage, attacker->team);
    if (getenv("WAR_TRACE") && m_hitTotal % 40 == 0) {
        std::printf("[war] hit 累计 %d (近战 %d, 落空 %d)\n",
                    m_hitTotal, m_meleeHits, m_hitOrphan);
        std::fflush(stdout);
    }
    attacker->targetId = -1;
    attacker->targetCastle = -1;
}

// ---- 成长 / 技能 / Buff ----
void WarScene::addXp(Unit& u, double amount)
{
    if (u.dead || amount <= 0)
        return;
    u.xp += amount;
    const int newStar = WarSkills::instance().starForXp(u.xp);
    if (newStar > u.star) {
        u.star = newStar;
        double hpB = 0, dmgB = 0;
        WarSkills::instance().starBonus(u.star, hpB, dmgB);
        // 升星: 按表的累计比例放大最大生命, 当前生命同步补上差额。
        const double oldMax = u.maxHp;
        u.maxHp = unitHp(u.kind) * (1.0 + hpB);
        u.hp += std::max(0.0, u.maxHp - oldMax);
        effectBurst("starup", u.x, u.y - 20);
        std::printf("[war] %s#%d star up -> %d (xp %.0f)\n",
                    teamName(u.team), u.id, u.star, u.xp);
        std::fflush(stdout);
    }
}

void WarScene::damageUnit(Unit& victim, double amount, Unit* attacker,
                          const std::string& effect)
{
    if (victim.dead || victim.hp <= 0 || amount <= 0)
        return;
    victim.hp -= amount;
    m_combatUntil = m_elapsed + kCombatTail;
    playHitSound(victim);
    if (attacker && !attacker->dead) {
        m_stats.recordDamage((int)attacker->team, (int)attacker->kind, effect, amount);
        // 命中给攻击者一点经验, 击杀给更多 (见 stars.csv 阈值)。
        addXp(*attacker, 3.0);
        if (victim.hp <= 0) {
            addXp(*attacker, 25.0);
            m_stats.recordKill((int)attacker->team, (int)attacker->kind);
            if (m_envServer) {
                if (attacker->team == Team::Blue)
                    ++m_envKills;
                if (victim.team == Team::Blue)
                    ++m_envDeaths;
            }
        }
    }
}

void WarScene::executeEffect(const WarSkillEffectDef& fx, WarEffectContext& ctx)
{
    switch (fx.type) {
    case WarEffectType::RollMul: {
        // 掷骰成功则把当前伤害乘以倍数 (暴击), 失败不动。
        m_rngState = m_rngState * 1664525u + 1013904223u;   // LCG, 与局部寻路共用状态
        const double roll = (double)(m_rngState >> 8) / (double)(1u << 24);
        if (roll < fx.p1) {
            const double before = ctx.value;
            ctx.value *= fx.p2;
            m_stats.recordBonus(fx.id, ctx.value - before);   // 暴击带来的额外伤害
        }
        break;
    }
    case WarEffectType::DealDamage:
        // p1>0 = 固定伤害 (DOT 用); 否则用链上流转的 ctx.value
        if (ctx.target && ctx.source)
            damageUnit(*ctx.target, fx.p1 > 0 ? fx.p1 : ctx.value, ctx.source, fx.id);
        break;
    case WarEffectType::AreaDamage: {
        if (!ctx.source) break;
        const double r2 = fx.p1 * fx.p1;
        m_units.forEach([&](JZSprite& s) {
            Unit& other = static_cast<Unit&>(s);
            if (other.dead || other.team == ctx.source->team || &other == ctx.target)
                return;
            if (dist2(other.x, other.y, ctx.x, ctx.y) <= r2)
                damageUnit(other, ctx.value * fx.p2, ctx.source, fx.id);
        });
        break;
    }
    case WarEffectType::Heal: {
        // HoT: target 空时回退到 source (自己治疗自己)
        Unit* who = ctx.target ? ctx.target : ctx.source;
        if (who && !who->dead) {
            const double healed = std::min(fx.p1, who->maxHp - who->hp);
            who->hp = std::min(who->maxHp, who->hp + fx.p1);
            if (ctx.source)
                m_stats.recordHealing((int)ctx.source->team, (int)ctx.source->kind,
                                      fx.id, healed);
        }
        break;
    }
    case WarEffectType::AreaHeal: {
        if (!ctx.source) break;
        const double r2 = fx.p1 * fx.p1;
        m_units.forEach([&](JZSprite& s) {
            Unit& friend_ = static_cast<Unit&>(s);
            if (friend_.dead || friend_.team != ctx.source->team || friend_.hp >= friend_.maxHp)
                return;
            if (dist2(ctx.source->x, ctx.source->y, friend_.x, friend_.y) <= r2) {
                const double healed = std::min(fx.p2, friend_.maxHp - friend_.hp);
                friend_.hp = std::min(friend_.maxHp, friend_.hp + fx.p2);
                m_stats.recordHealing((int)ctx.source->team, (int)ctx.source->kind,
                                      fx.id, healed);
            }
        });
        break;
    }
    case WarEffectType::ApplyBuff:
        if (ctx.source)
            if (const WarBuffDef* def = WarSkills::instance().buff(fx.s1))
                applyBuff(*ctx.source, *def, ctx.source->id);
        break;
    case WarEffectType::SpawnProjectile: {
        if (!ctx.source) break;
        // 连射: 组合里 spawnProjectile 负责生成箭矢, 伤害比例影响每箭。
        const int shots = std::max(1, (int)fx.p1);
        const double spread = fx.p2;
        const double scale = fx.p3 > 0 ? fx.p3 : 1.0;
        spawnArrows(*ctx.source, shots, spread, scale, ctx.value);
        break;
    }
    case WarEffectType::Vfx:
        effectBurst(fx.s1, ctx.x, ctx.y);
        break;
    case WarEffectType::None:
    default:
        break;
    }
}

void WarScene::fireTriggers(Unit& u, WarTrigger trigger, WarEffectContext& ctx)
{
    ctx.source = &u;
    for (const WarSkillInstance& inst : u.skills) {
        if (!inst.def || inst.def->trigger != trigger)
            continue;
        for (const WarSkillEffectDef* fx : inst.def->effects) {
            if (fx)
                executeEffect(*fx, ctx);
        }
    }
}

WarStatMod WarScene::buffDamageMod(const Unit& u) const
{
    return WarUnitBehavior::damageMod(u);
}

WarStatMod WarScene::buffMoveMod(const Unit& u) const
{
    return WarUnitBehavior::moveMod(u);
}

void WarScene::applyBuff(Unit& u, const WarBuffDef& def, int applierId)
{
    // 同 ID Buff 刷新而非叠加, 避免连续攻击把倍率累乘爆表。
    for (WarBuffInstance& b : u.buffs) {
        if (b.def == &def) {
            b.timeLeft = def.duration;
            b.tickLeft = def.tickInterval;
            b.applierId = applierId;
            return;
        }
    }
    WarBuffInstance inst;
    inst.def = &def;
    inst.timeLeft = def.duration;
    inst.tickLeft = def.tickInterval;
    inst.applierId = applierId;
    u.buffs.push_back(inst);
    if (!def.vfx.empty())
        effectBurst(def.vfx, u.x, u.y - 12);

    WarEffectContext ctx;
    ctx.source = &u;   // onApply 的施加者就是宿主自己
    ctx.target = &u;
    ctx.x = u.x; ctx.y = u.y;
    for (const WarSkillEffectDef* fx : def.onApply)
        if (fx) executeEffect(*fx, ctx);
}

void WarScene::tickBuff(Unit& u, WarBuffInstance& b, double dt)
{
    if (!b.def || b.timeLeft <= 0 || b.def->tickInterval <= 0)
        return;
    b.tickLeft -= dt;
    if (b.tickLeft > 0) return;
    b.tickLeft += b.def->tickInterval;

    // DOT 伤害归属施加者; 施法者已死/无效时归宿主自己。
    Unit* applier = b.applierId >= 0 ? findUnit(b.applierId) : nullptr;
    if (!applier || applier->dead) applier = &u;

    WarEffectContext ctx;
    ctx.source = applier;
    ctx.target = &u;
    ctx.x = u.x; ctx.y = u.y;
    for (const WarSkillEffectDef* fx : b.def->onTick)
        if (fx) executeEffect(*fx, ctx);
}

void WarScene::consumeHitBuffs(Unit& u)
{
    for (size_t i = 0; i < u.buffs.size(); ) {
        const WarBuffDef* def = u.buffs[i].def;
        if (def && def->consumeOnHit) { u.buffs.erase(u.buffs.begin() + i); continue; }
        ++i;
    }
}

void WarScene::damageCastle(int index, double amount, Team byTeam)
{
    // 胜负已定: 飞行中的箭矢/多个单位的命中帧还会到达, 别再结算 (否则 VICTORY 刷屏)。
    if (m_finished)
        return;
    if (index < 0 || index >= (int)m_castles.size())
        return;
    Castle& c = m_castles[index];
    if (c.team == byTeam)
        return;
    // overkill 不计入 RL 奖励: 一击 500 而城只剩 10 时, 真实伤害是 10 而非 500。
    const int dealt = std::min((int)amount, c.hp);
    if (m_envServer) {
        if (byTeam == Team::Blue)
            m_envDamageEnemyCastle += dealt;
        else
            m_envDamageOwnCastle += dealt;
    }
    double cx = 0, cy = 0;
    castleCenter(c, cx, cy);
    burstAt(cx, cy, 5, miniParticleArt().gray, 5, -15);
    c.hp -= (int)amount;
    m_combatUntil = m_elapsed + kCombatTail;
    m_stats.recordCastleDamage((int)byTeam, dealt);
    if (c.hp <= 0) {
        c.hp = 0;
        burstAt(cx, cy, 18, miniParticleArt().orange, 7, -20);
        m_finished = true;
        m_winner = byTeam;
        std::printf("[war] VICTORY %s elapsed=%.2f\n", teamName(byTeam), m_elapsed);
        m_stats.finish((int)byTeam, m_elapsed);
        const char* detailEnv = getenv("WAR_STATS_DETAIL");
        m_stats.report(stdout, detailEnv && detailEnv[0] == '0' ? 0 : 1);
        // WAR_STATS_FILE=path 导出 JSON, 便于批量跑参数后脚本对比。
        if (const char* path = getenv("WAR_STATS_FILE")) {
            if (!m_stats.writeJson(path))
                std::printf("[war] WARN: cannot write stats to %s\n", path);
        }
        std::fflush(stdout);
    }
}

void WarScene::spawnArrows(Unit& u, int shots, double spread, double scale, double baseDamage)
{
    double tx = 0, ty = 0;
    if (u.targetId >= 0) {
        Unit* v = findUnit(u.targetId);
        if (!v || v->dead || v->team == u.team)
            return;
        tx = v->x;
        ty = v->y;
    } else if (u.targetCastle >= 0 && u.targetCastle < (int)m_castles.size()) {
        const Castle& c = m_castles[u.targetCastle];
        if (c.team == u.team)
            return;
        castleCenter(c, tx, ty);
    } else {
        return;
    }

    shots = std::max(1, shots);
    if (scale <= 0) scale = 1.0;
    const double baseAngle = std::atan2(ty - (u.y - 12), tx - u.x);
    const double reach = std::sqrt(dist2(u.x, u.y - 12, tx, ty));
    for (int i = 0; i < shots; ++i) {
        const double delta = shots == 1 ? 0.0
            : ((double)i / (shots - 1) - 0.5) * spread * 3.14159265358979323846 / 180.0;
        const double ang = baseAngle + delta;
        const double ax = u.x + std::cos(ang) * reach;
        const double ay = (u.y - 12) + std::sin(ang) * reach;

        Arrow& a = m_arrows.create<Arrow>();
        a.team = u.team;
        a.ownerId = u.id;
        a.kind = u.kind;
        a.damage = baseDamage * scale;
        a.targetId = i == 0 ? u.targetId : -1;   // 只有主箭追踪, 副箭打散布落点
        a.targetCastle = i == 0 ? u.targetCastle : -1;
        a.p0x = u.x; a.p0y = u.y - 12;
        a.p2x = ax;  a.p2y = ay;
        a.p1x = (a.p0x + a.p2x) * 0.5;
        a.p1y = (a.p0y + a.p2y) * 0.5 - kArrowArcHeight;
        a.arcHeight = kArrowArcHeight;
        a.duration = std::max(kArrowMinDuration, reach / kArrowSpeed);
        a.progress = 0;
        a.width = 20; a.height = 8;
        a.hitRadius = kArrowHitRadius;
        a.z = 3;
        a.x = a.p0x; a.y = a.p0y;
        a.rotation = ang * 180.0 / 3.14159265358979323846;
    }
}

void WarScene::updateArrows(double dt)
{
    m_arrows.forEach([&](JZSprite& sprite) {
        Arrow& a = static_cast<Arrow&>(sprite);
        if (a.dead)
            return;

        // 只在目标仍处于追踪范围内时修正瞄准点; 超出后 p2 冻结, 沿当前轨迹飞完。
        if (a.targetId >= 0 && a.progress < 1.0) {
            Unit* v = findUnit(a.targetId);
            if (v && !v->dead && v->team != a.team &&
                dist2(a.x, a.y, v->x, v->y) <= kArrowHomingRange * kArrowHomingRange) {
                const double k = std::min(1.0, dt * kArrowHomingRate);
                a.p2x += (v->x - a.p2x) * k;
                a.p2y += (v->y - a.p2y) * k;
                a.p1x = (a.p0x + a.p2x) * 0.5;
                a.p1y = (a.p0y + a.p2y) * 0.5 - a.arcHeight;
            }
        }

        a.progress += dt / a.duration;
        const double t = std::min(1.0, a.progress);
        const double mt = 1.0 - t;
        a.x = mt * mt * a.p0x + 2.0 * mt * t * a.p1x + t * t * a.p2x;
        a.y = mt * mt * a.p0y + 2.0 * mt * t * a.p1y + t * t * a.p2y;

        const double dx = 2.0 * mt * (a.p1x - a.p0x) + 2.0 * t * (a.p2x - a.p1x);
        const double dy = 2.0 * mt * (a.p1y - a.p0y) + 2.0 * t * (a.p2y - a.p1y);
        if (dist2(0, 0, dx, dy) > 1.0)
            a.rotation = std::atan2(dy, dx) * 180.0 / 3.14159265358979323846;

        if (a.progress >= 1.0) {
            resolveArrowHit(a);
            a.dead = true;
        }
    });
    m_arrows.removeIf([](JZSprite& s) { return static_cast<Arrow&>(s).dead; });
}

void WarScene::burstAt(double x, double y, int count, int frame,
                       double size, double gravity)
{
    JZParticleDesc d;
    d.frame = frame;
    d.lifeMin = 0.28;
    d.lifeMax = 0.62;
    d.speedMin = 35;
    d.speedMax = 125;
    d.spread = 360;
    d.gravity = gravity;
    d.drag = 1.8;
    d.size0 = size;
    d.size1 = 0;
    d.alpha0 = 235;
    d.alpha1 = 0;
    m_particles.burst(count, x, y, d);
}

void WarScene::effectBurst(const std::string& key, double x, double y)
{
    const WarVfxDef* fx = WarSkills::instance().vfx(key);
    if (!fx) return;
    const MiniParticleArt& art = miniParticleArt();
    int frame = art.gray;
    if (fx->frame == "white")       frame = art.white;
    else if (fx->frame == "yellow") frame = art.yellow;
    else if (fx->frame == "orange") frame = art.orange;
    else if (fx->frame == "red")    frame = art.red;
    else if (fx->frame == "cyan")   frame = art.cyan;
    else if (fx->frame == "magenta")frame = art.magenta;
    else if (fx->frame == "green")  frame = art.green;
    burstAt(x, y, fx->count, frame, fx->size, fx->gravity);
}

void WarScene::resolveArrowHit(Arrow& a)
{
    Unit* owner = findUnit(a.ownerId);
    if (a.targetId >= 0) {
        Unit* v = findUnit(a.targetId);
        if (!v || v->dead || v->team == a.team)
            return;
        if (dist2(a.x, a.y, v->x, v->y) <= kArrowHitRadius * kArrowHitRadius) {
            burstAt(a.x, a.y, 6, miniParticleArt().gray, 4, 30);
            damageUnit(*v, a.damage, owner, "spawnProjectile");
        }
        return;
    }
    if (a.targetCastle >= 0 && a.targetCastle < (int)m_castles.size()) {
        double cx = 0, cy = 0;
        castleCenter(m_castles[a.targetCastle], cx, cy);
        const double r = kArrowHitRadius + kTile * 0.5;
        if (dist2(a.x, a.y, cx, cy) <= r * r) {
            burstAt(a.x, a.y, 8, miniParticleArt().orange, 5, 20);
            damageCastle(a.targetCastle, a.damage, a.team);
        }
        return;
    }
    // 副箭 (连射): 落在散布点附近, 命中范围内任一敌方单位。
    const double r2 = kArrowHitRadius * kArrowHitRadius;
    m_units.forEach([&](JZSprite& s) {
        Unit& v = static_cast<Unit&>(s);
        if (v.dead || v.team == a.team || v.id == a.ownerId)
            return;
        if (dist2(a.x, a.y, v.x, v.y) <= r2) {
            burstAt(a.x, a.y, 4, miniParticleArt().gray, 3, 20);
            damageUnit(v, a.damage, owner, "spawnProjectile");
        }
    });
}

namespace {
const double kDoubleClickMs = 350.0;
const double kDoubleClickPixels = 8.0;
const double kDragThreshold = 6.0;
const double kDoubleClickKindRadius = 3.0 * 64.0;
const char* const kRecruitKeys = "ZXCVB";
} // namespace

void WarScene::setSelection(const std::vector<int>& ids, int primary)
{
    m_selectedIds.clear();
    for (int id : ids) {
        Unit* u = findUnit(id);
        if (!u || u->dead || u->team != Team::Blue)
            continue;
        if (std::find(m_selectedIds.begin(), m_selectedIds.end(), id) == m_selectedIds.end())
            m_selectedIds.push_back(id);
    }
    m_selectedId = primary;
    Unit* p = findUnit(m_selectedId);
    if (!p || p->dead || p->team != Team::Blue) {
        m_selectedId = m_selectedIds.empty() ? -1 : m_selectedIds.front();
    }
    m_pendingCommand = PendingCommand::None;
    m_patrolDraft.clear();
}

bool WarScene::isSelected(int id) const
{
    return std::find(m_selectedIds.begin(), m_selectedIds.end(), id) != m_selectedIds.end();
}

std::vector<WarScene::Unit*> WarScene::selectedUnits()
{
    std::vector<Unit*> out;
    for (int id : m_selectedIds) {
        Unit* u = findUnit(id);
        if (u && !u->dead && u->team == Team::Blue)
            out.push_back(u);
    }
    return out;
}

void WarScene::selectUnit(Unit* u, bool additive)
{
    if (!u || u->dead || u->team != Team::Blue)
        return;
    if (!additive) {
        setSelection({u->id}, u->id);
        playSelectSound();
        return;
    }
    if (isSelected(u->id)) {
        m_selectedIds.erase(std::remove(m_selectedIds.begin(), m_selectedIds.end(), u->id),
                            m_selectedIds.end());
        if (m_selectedId == u->id)
            m_selectedId = m_selectedIds.empty() ? -1 : m_selectedIds.front();
    } else {
        m_selectedIds.push_back(u->id);
        m_selectedId = u->id;
    }
    m_pendingCommand = PendingCommand::None;
    m_patrolDraft.clear();
    playSelectSound();
}

void WarScene::selectSameKindNear(Unit* u)
{
    if (!u || u->dead || u->team != Team::Blue)
        return;
    std::vector<int> ids;
    m_units.forEach([&](JZSprite& s) {
        Unit& other = static_cast<Unit&>(s);
        if (other.dead || other.team != Team::Blue || other.kind != u->kind)
            return;
        if (dist2(other.x, other.y, u->x, u->y) <= kDoubleClickKindRadius * kDoubleClickKindRadius)
            ids.push_back(other.id);
    });
    setSelection(ids, u->id);
    std::printf("[war] selected %zu %s\n", ids.size(), unitName(u->kind));
    std::fflush(stdout);
    playSelectSound();
}

void WarScene::selectInRect(const JZRectF& rect, bool additive)
{
    std::vector<int> ids = additive ? m_selectedIds : std::vector<int>();
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.dead || u.team != Team::Blue)
            return;
        if (u.x < rect.x() || u.x > rect.x() + rect.width() ||
            u.y < rect.y() || u.y > rect.y() + rect.height())
            return;
        if (std::find(ids.begin(), ids.end(), u.id) == ids.end())
            ids.push_back(u.id);
    });
    setSelection(ids);
    playSelectSound();
}

void WarScene::assignControlGroup(int index)
{
    if (index < 0 || index >= (int)m_controlGroups.size())
        return;
    const auto units = selectedUnits();
    m_controlGroups[index].clear();
    for (Unit* u : units)
        m_controlGroups[index].push_back(u->id);
    std::printf("[war] group %d = %zu units\n", index + 1, m_controlGroups[index].size());
    std::fflush(stdout);
}

void WarScene::selectControlGroup(int index)
{
    if (index < 0 || index >= (int)m_controlGroups.size())
        return;
    setSelection(m_controlGroups[index]);
    if (!m_selectedIds.empty())
        playSelectSound();
}

void WarScene::focusSelection()
{
    const auto units = selectedUnits();
    if (units.empty())
        return;
    double x = 0, y = 0;
    for (Unit* u : units) {
        x += u->x;
        y += u->y;
    }
    x /= (double)units.size();
    y /= (double)units.size();
    camera().setPosition(x, y);
}

void WarScene::setPendingCommand(PendingCommand cmd)
{
    if (m_envServer || m_autoPilot || m_selectedIds.empty())
        return;
    m_pendingCommand = cmd;
    if (cmd != PendingCommand::Patrol)
        m_patrolDraft.clear();
    else if (m_patrolDraft.empty()) {
        std::vector<Unit*> units = selectedUnits();
        if (!units.empty())
            m_patrolDraft.push_back(units.front()->cell);   // 巡逻默认从当前格出发
    }
}

void WarScene::onUnitFinished(int id, const std::string& action)
{
    if (action != "die")
        return;
    Unit* u = findUnit(id);
    if (!u)
        return;
    burstAt(u->x, u->y, 12, u->team == Team::Blue
            ? miniParticleArt().cyan : miniParticleArt().red, 6, 10);
    u->remove = true;      // 下一帧 removeIf 会真的把精灵删掉
    std::printf("[war] unit %d removed\n", id);
    std::fflush(stdout);
}

WarScene::Unit* WarScene::spawnUnitAt(Team team, UnitKind kind, Cell cell)
{
    Unit& u = m_units.create<Unit>();
    u.id = m_nextId++;
    u.team = team;
    u.kind = kind;
    u.cell = cell;
    u.guardCell = cell;
    u.order = Order::Guard;
    m_map.tileCenter(cell.first, cell.second, u.x, u.y);
    // 组合式技能与初始生命: 由单位行为模块按兵种表实例化。
    WarUnitBehavior::applyKind(u, kind);
    // 显示尺寸取该动画文件统一的 sourceSize; 各帧 sourceColorRect 保留相对位移。
    const JZAnimFrame& idle_frame =
        m_unitActions[(int)team][unitIndex(kind)]->find("idle")->clip->frames[0];
    u.width = idle_frame.sourceW * 0.5;
    u.height = idle_frame.sourceH * 0.5;
    u.faceLeft = (team == Team::Red);   // 红方在右上, 初始朝左
    u.flipX = u.faceLeft;
    u.z = 1;
    u.setActionSet(m_unitActions[(int)team][unitIndex(kind)]);
    const int id = u.id;
    u.setActionEventCallback([this, id](const std::string& ev, int) {
        onUnitEvent(id, ev);
    });
    u.setActionFinishedCallback([this, id](const std::string& action) {
        onUnitFinished(id, action);
    });
    if (team == Team::Red || m_autoPilot)
        attachAi(u);          // 电脑方 / 托管中的蓝方: 各挂一棵行为树
    setAction(u, "idle");
    return &u;
}

void WarScene::setAutoPilot(bool on)
{
    if (m_autoPilot == on)
        return;
    m_autoPilot = on;
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.team != Team::Blue || u.dead)
            return;
        if (on) {
            attachAi(u);                    // 交给行为树
            return;
        }
        // 交还控制: 撤掉树, 清掉 AI 留下的站桩/指令, 回到守卫
        u.ai.reset();
        u.hold = false;
        u.order = Order::Guard;
        u.chaseId = -1;
        u.targetCastle = -1;
        u.path.clear();
        u.pathIndex = 0;
        u.pathGoal = Cell(-1, -1);
        u.repathCd = 0;
    });
    if (on) {
        m_selectedId = -1;
        m_selectedIds.clear();
        m_pendingCommand = PendingCommand::None;
        m_patrolDraft.clear();
    }
    std::printf("[war] autopilot %s\n", on ? "on" : "off");
    std::fflush(stdout);
}

WarEnvEvent::WarEnvEvent(Kind kind, int seq, unsigned int seed)
    : JZEvent(WarEnvEvent_Type), kind(kind), seq(seq), seed(seed)
{
}

void WarScene::customEvent(JZEvent* event)
{
    if (!event || event->type() != WarEnvEvent_Type || !m_envServer)
        return;
    WarEnvEvent* e = static_cast<WarEnvEvent*>(event);

    // 统一由 server 生成回包, 写入 event.result (网络线程 postEventAndWait 后发出)。
    if (e->result)
        *e->result = m_envServer->handleCommand(*e);

    // 本事件的执行结果: 1 = Policy (可推进逻辑), 0 = 其它。
    int exitCode = 0;
    switch (e->kind) {
    case WarEnvEvent::Start:
    case WarEnvEvent::Reset:
        doReset(e->seed, e->kind == WarEnvEvent::Start);
        break;
    case WarEnvEvent::Policy:
        exitCode = 1;   // 拿到策略: 本轮可推进游戏逻辑
        break;
    case WarEnvEvent::End:
        m_envStarted = false;
        m_finished = true;
        std::printf("[war] RL session ended (client disconnected)\n");
        std::fflush(stdout);
        break;
    case WarEnvEvent::State:
    default:
        break;
    }
    if (m_envWaitLoop)
        m_envWaitLoop->exit(exitCode);   // 退出码: 1=推进, 0=跳过
}

bool WarScene::beginRlRound()
{
    // 已 start: 发 round_begin, 然后建 loop 等 customEvent 处理策略。
    if (m_envStarted) {
        Json::Value begin(Json::objectValue);
        begin["cmd"] = "round_begin";
        begin["seq"] = ++m_roundSeq;
        begin["tick"] = ++m_envTick;
        begin["elapsed"] = m_elapsed;
        begin["finished"] = m_finished;
        m_envServer->sendReply(begin);

        JZEventLoop waitLoop;
        m_envWaitLoop = &waitLoop;
        const int code = waitLoop.exec();
        m_envWaitLoop = nullptr;
        return code == 1;   // customEvent 用退出码 1 表示可推进逻辑
    }

    // 未 start: 建 loop 等 Start 事件。
    JZEventLoop waitLoop;
    m_envWaitLoop = &waitLoop;
    waitLoop.exec();
    m_envWaitLoop = nullptr;
    return false;
}

void WarScene::doReset(unsigned int seed, bool starting)
{
    resetBattle(seed);
    m_envStarted = true;
    m_roundSeq = 0;
    m_envTick = 0;
    std::printf("[war] RL session %s (seed=%u)\n", starting ? "started" : "reset", seed);
    std::fflush(stdout);
}

void WarScene::setEnvServer(bool on, int port, int waitMs)
{
    (void)waitMs;   // 不再等待客户端: 客户端连上后需显式发 start 才开局
    if (!on) {
        m_envServer.reset();
        return;
    }
    if (m_envServer)
        return;

    // 监听失败才退出; 客户端断开只结束本局, 进程保留等待下一位客户端 start。
    m_envServer.reset(new WarEnvServer(this));
    if (!m_envServer->start(port)) {
        std::printf("[war] ENV WebSocket listen %d FAILED, exit(1)\n", port);
        std::fflush(stdout);
        std::exit(1);
    }

    // 快跑模式让定时器不做墙钟补帧, 否则等策略期间会被 JZFixedTimer
    // 判成"逻辑落后过多"而停服。dt 仍是 16ms。
    setLogicFastMode(true);
    std::printf("[war] ENV WebSocket listening on ws://127.0.0.1:%d, "
                "waiting RL client + start command\n", port);
    std::fflush(stdout);
}

bool WarScene::recruit(Team team, UnitKind kind, bool free)
{
    if (m_finished)
        return false;
    Castle& c = m_castles[(int)team];
    if (!free) {
        const double cost = (double)unitCost(kind);
        if (c.gold < cost)
            return false;
        if (unitCount(team) >= kMaxUnits)
            return false;
        c.gold -= cost;
        m_stats.recordGoldSpent((int)team, cost);
    }

    spawnUnitAt(team, kind, spawnCell(c));
    m_stats.recordRecruit((int)team, (int)kind);
    std::printf("[war] recruit %s %s  gold=%.0f  units=%d\n",
                teamName(team), unitName(kind), c.gold, unitCount(team));
    std::fflush(stdout);
    return true;
}

void WarScene::spawnInitialGuards()
{
    // 每局随桥头生成守卫: 不操作也能看到
    // "原地驻守 -> 自动发现敌人 -> 追过去打 -> 打回守卫点" 的完整流程。
    for (const Cell& c : m_blueGuards) {
        if (walkableAt(c.first, c.second))
            spawnUnitAt(Team::Blue, UnitKind::Sword, c);
    }
    // 红方用弓手: 和蓝方剑士对打时蓝方能活下来 → 打完走回守卫点, 演示"返回"
    for (const Cell& c : m_redGuards) {
        if (walkableAt(c.first, c.second))
            spawnUnitAt(Team::Red, UnitKind::Archer, c);
    }
}

void WarScene::updateEconomy(double dt)
{
    for (Castle& c : m_castles)
        c.gold += kBaseIncome * dt;

    for (Mine& m : m_mines) {
        // 谁有单位站在相邻格 (方格八邻), 就算谁在占领
        int t = -1;
        m_units.forEach([&](JZSprite& s) {
            const Unit& u = static_cast<const Unit&>(s);
            if (t >= 0 || u.dead)
                return;
            const int dc = std::abs(m.cell.first - u.cell.first);
            const int dr = std::abs(m.cell.second - u.cell.second);
            if (std::max(dc, dr) <= 1)
                t = (int)u.team;
        });

        if (t >= 0 && m.owner != t) {
            m.capture += dt;
            if (m.capture >= 1.0) {
                const int oldOwner = m.owner;
                m.owner = t;
                m.capture = 0;
                if (m_envServer) {
                    if (t == (int)Team::Blue)
                        ++m_envMinesGained;
                    if (oldOwner == (int)Team::Blue)
                        ++m_envMinesLost;
                }
                std::printf("[war] mine (%d,%d) -> %s\n",
                            m.cell.first, m.cell.second, teamName((Team)t));
                std::fflush(stdout);
            }
        } else {
            m.capture = 0;
        }
        if (m.owner >= 0)
            m_castles[m.owner].gold += kMineIncome * dt;
    }
}

void WarScene::updateSpawning(double dt)
{
    if (m_finished)
        return;

    // 托管时蓝方也自动造兵, 否则只有小兵在动、家里不产兵, 托了个寂寞。
    const int teams = m_autoPilot ? 2 : 1;
    for (int t = 0; t < teams; ++t) {
        const Team team = (t == 0) ? Team::Red : Team::Blue;
        Castle& c = m_castles[(int)team];
        c.spawnTimer += dt;
        if (c.spawnTimer < kRedSpawnInterval)
            continue;
        if (unitCount(team) >= 12)
            continue;
        c.spawnTimer = 0;

        // 兵种轮换: 以前只要 gold 够就永远造弓箭手, 场上全是远程, 近战几乎不出现 ——
        // 看起来就像"小兵不打人"。现在按 近战/远程/近战/骑士 的固定顺序轮, 钱不够
        // 就顺延到下一档 (永远造得起最便宜的那个)。
        ++c.spawnCount;
        static const UnitKind kPlan[4] = {
            UnitKind::Sword, UnitKind::Archer, UnitKind::Sword, UnitKind::Knight
        };
        UnitKind kind = UnitKind::Sword;
        for (int i = 0; i < 4; ++i) {
            const UnitKind k = kPlan[(c.spawnCount + (size_t)i) % 4];
            if (c.gold >= (double)unitCost(k)) {
                kind = k;
                break;
            }
        }
        recruit(team, kind);
    }
}

// ============================================================================
// 战略层 (效用决策): 每座城堡一个 JZUtilityAI, 只做"造什么兵/攒钱"。
// 与单位层行为树彻底分离: 这里不下达任何单位指令, 只调用 recruit()。
// 评分用响应曲线表达"够/不够"的非线性: 金币用 Sigmoid (卡在成本), 兵种稀缺用
// 反向 Linear, 敌方压力用 Smooth。攒钱用反向 Sigmoid (穷时才高分)。
// ============================================================================
void WarScene::attachStrategy(Castle& c)
{
    c.strategy = WarUnitStrategy(this).create(c.team);
}

void WarScene::updateStrategy(double dt)
{
    if (m_finished)
        return;
    // 托管时蓝方也交给战略 AI; 否则蓝方由玩家手动控制, 只有红方自动决策。
    const int teams = m_autoPilot ? 2 : 1;
    for (int t = 0; t < teams; ++t) {
        const Team team = (t == 0) ? Team::Red : Team::Blue;
        Castle& c = m_castles[(int)team];
        if (!c.strategy)
            continue;
        // 决策器自己节流 (thinkInterval), tick 返回 true = 本次执行了动作。
        auto* ai = c.strategy.get();
        const int before = ai->decisionCount();
        ai->tick(dt);
        if (ai->decisionCount() != before) {
            c.strategyChoice = ai->chosenName();
            c.strategyScore = ai->chosenScore();
        }
    }
}

void WarScene::updateBuffs(double dt)
{
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.dead)
            return;

        // Buff 计时 + 周期效果 (DOT / HoT)
        for (size_t i = 0; i < u.buffs.size(); ) {
            WarBuffInstance& b = u.buffs[i];
            b.timeLeft -= dt;
            if (b.timeLeft <= 0) { u.buffs.erase(u.buffs.begin() + i); continue; }
            tickBuff(u, b, dt);
            ++i;
        }

        // OnTick 触发器: 周期技能 (牧师治疗等) 由效果链执行, 间隔从技能表读。
        for (WarSkillInstance& inst : u.skills) {
            if (!inst.def || inst.def->trigger != WarTrigger::OnTick)
                continue;
            const double interval = inst.def->interval > 0 ? inst.def->interval : 1.0;
            inst.tickLeft -= dt;
            if (inst.tickLeft > 0) continue;
            inst.tickLeft = interval;
            WarEffectContext ctx;
            ctx.source = &u;
            ctx.x = u.x; ctx.y = u.y;
            // 这里只执行本技能的效果, 不能再调 fireTriggers (那会重复跑所有 OnTick 技能)
            for (const WarSkillEffectDef* fx : inst.def->effects)
                if (fx) executeEffect(*fx, ctx);
        }
    });
}

void WarScene::updateHealing(double dt)
{
    // 站在自家城堡范围内慢慢回血: 给"撤退"一个真正的意义
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.dead || u.hp >= u.maxHp)
            return;
        if (!nearCastle(u, m_castles[(int)u.team]))
            return;
        u.hp = std::min(u.maxHp, u.hp + kHealRate * dt);
    });
}

void WarScene::updateUnits(double dt)
{
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (u.dead) {
            setAction(u, "die");
            return;
        }
        u.atkCd -= dt;
        u.repathCd -= dt;

        // 0) 电脑方: 每单位推进自己的行为树 (思考节流在树里), 只下发 order
        if (u.ai)
            u.ai->tick(dt);

        // 1) 目标选择与移动/攻击分离 (参考星际命令语义):
        //    Move 不索敌; AttackMove/Patrol 沿途攻击, 没敌人继续原路径;
        //    Guard 攻击警戒范围; Hold 只打射程内敌人且不移动。
        Unit* target = nullptr;
        if (u.order == Order::AttackUnit) {
            target = findUnit(u.chaseId);
            if (!target || target->dead || target->hp <= 0 || target->team == u.team) {
                target = nullptr;
                u.chaseId = -1;
                u.order = Order::Guard;      // 目标没了 → 回守卫点
                u.path.clear();
                u.repathCd = 0;
            }
        } else if (!u.hold) {
            const bool autoEngage = u.order == Order::Guard ||
                                    u.order == Order::AttackMove ||
                                    u.order == Order::Patrol ||
                                    u.order == Order::Hold;
            if (autoEngage) {
                const double search = (u.order == Order::Hold)
                    ? (double)WarUnitType::range(u.kind) : kAggro;
                target = nearestEnemy(u, search);
                if (target && (u.order == Order::Guard || u.order == Order::Hold)) {
                    // 待机/原地不动以 guardCell 为锚点; 敌人跑出锚点警戒圈就放弃追击。
                    double gx = 0, gy = 0;
                    m_map.tileCenter(u.guardCell.first, u.guardCell.second, gx, gy);
                    const double leash = (u.order == Order::Hold)
                        ? (double)WarUnitType::range(u.kind) : kAggro;
                    if (dist2(target->x, target->y, gx, gy) > leash * leash)
                        target = nullptr;
                }
            }
        }

        // 2) 目标在射程内 → 站定攻击
        if (target && inAttackRange(u, *target)) {
            faceTo(u, target->x);
            attackUnit(u, *target);
            return;
        }
        // 3) 有目标但不在射程 → 追过去 (Hold 不追)
        if (target) {
            if (u.order == Order::Hold) {
                setAction(u, "idle");
                return;
            }
            const double chase2 = kTile * 2.5;
            if (dist2(u.x, u.y, target->x, target->y) <= chase2 * chase2)
                stepToward(u, target->x, target->y, dt);
            else
                moveTo(u, approachCellFor(u, *target), dt);
            return;
        }
        // 4) 跟随: 贴到目标邻格, 目标移动就重新寻路; 目标没了回守卫点。
        if (u.order == Order::Follow) {
            Unit* leader = findUnit(u.followId);
            if (!leader || leader->dead || leader->hp <= 0 || leader->team != u.team) {
                u.followId = -1;
                WarUnitBehavior::stopToGuard(u);
                setAction(u, "idle");
                return;
            }
            const Cell goal = approachCellFor(u, *leader);
            if (goal.first < 0 || u.cell == goal || moveTo(u, goal, dt)) {
                u.path.clear();
                setAction(u, "idle");
            }
            return;
        }
        // 5) 采集/占矿: 走到矿的相邻格站住, updateEconomy 负责读条。
        if (u.order == Order::Gather) {
            const int idx = u.gatherMine;
            if (idx < 0 || idx >= (int)m_mines.size()) {
                WarUnitBehavior::stopToGuard(u);
                setAction(u, "idle");
                return;
            }
            const Mine& mine = m_mines[idx];
            if (std::max(std::abs(mine.cell.first - u.cell.first),
                         std::abs(mine.cell.second - u.cell.second)) <= 1) {
                u.path.clear();
                setAction(u, "idle");
                return;
            }
            const Cell goal = aiMineApproach(mine, u);
            if (goal.first < 0 || moveTo(u, goal, dt)) {
                u.path.clear();
                setAction(u, "idle");
            }
            return;
        }
        // 6) 攻城
        if (u.order == Order::AttackCastle) {
            const int idx = (u.team == Team::Blue) ? 1 : 0;
            const Castle& c = m_castles[idx];
            if (nearCastle(u, c)) {
                attackCastle(u, idx);
                return;
            }
            moveTo(u, castleApproach(c, u), dt);
            return;
        }
        // 5) 原地不动: 没敌人可打就站着
        if (u.order == Order::Hold) {
            u.path.clear();
            setAction(u, "idle");
            return;
        }
        // 6) 沿命令路径前进: Move 到点后转 Guard; AttackMove 到点后也转 Guard;
        //    Patrol 到点后切下一个巡逻点, 保持 Patrol。
        Cell goal = u.guardCell;
        bool advancePatrol = false;
        if (u.order == Order::Move || u.order == Order::AttackMove) {
            goal = u.moveTarget;
        } else if (u.order == Order::Patrol) {
            if (u.commandPath.empty()) {
                u.order = Order::Guard;
                goal = u.guardCell;
            } else {
                if (u.commandIndex >= u.commandPath.size())
                    u.commandIndex = 0;
                goal = u.commandPath[u.commandIndex];
                advancePatrol = true;
            }
        }
        const bool atGoal = (u.cell == goal);
        if (atGoal || moveTo(u, goal, dt)) {
            if (advancePatrol) {
                u.commandIndex = (u.commandIndex + 1) % u.commandPath.size();
            } else if (u.order == Order::Move || u.order == Order::AttackMove) {
                u.guardCell = goal;
                u.order = Order::Guard;
                u.commandPath.clear();
                u.commandIndex = 0;
            }
            u.path.clear();
            setAction(u, "idle");
        }
    });

    // 死亡在 JZSprite::advance 播完 die 后由完成回调标记 remove。
    m_units.forEach([&](JZSprite& s) {
        Unit& u = static_cast<Unit&>(s);
        if (!u.dead && u.hp <= 0) {
            u.dead = true;
            u.path.clear();
            u.action.clear();
            setAction(u, "die");
            std::printf("[war] unit %d (%s %s) down\n",
                        u.id, teamName(u.team), unitName(u.kind));
            std::fflush(stdout);
        }
    });
    m_units.removeIf([](JZSprite& s) { return static_cast<Unit&>(s).remove; });

    bool selectionChanged = false;
    for (size_t i = 0; i < m_selectedIds.size();) {
        Unit* u = findUnit(m_selectedIds[i]);
        if (!u || u->dead) {
            m_selectedIds.erase(m_selectedIds.begin() + i);
            selectionChanged = true;
        } else {
            ++i;
        }
    }
    if (selectionChanged) {
        m_selectedId = m_selectedIds.empty() ? -1 : m_selectedIds.front();
        m_pendingCommand = PendingCommand::None;
        m_patrolDraft.clear();
    }
}

void WarScene::updateCameraControl(double dt)
{
    const double keyboardSpeed = 760.0;
    double dx = 0, dy = 0;
    // A/D 让给攻击移动/相机快捷键冲突: 相机只用方向键, W/S 保留上下。
    if (isKeyDown(JZKey::Key_Left)) dx -= keyboardSpeed;
    if (isKeyDown(JZKey::Key_Right)) dx += keyboardSpeed;
    if (isKeyDown(JZKey::Key_W) || isKeyDown(JZKey::Key_Up)) dy -= keyboardSpeed;
    if (isKeyDown(JZKey::Key_S) || isKeyDown(JZKey::Key_Down)) dy += keyboardSpeed;

    // 鼠标靠近地图边缘自动滚屏: 越靠边越快; 底部招募栏/小地图上不触发。
    if (!m_envServer && m_mouseSeen && !m_minimapDrag) {
        const JZPoint sp = mouseScreenPos();
        const double margin = 28.0;
        const double edgeSpeed = 760.0;
        const int w = width(), h = height();
        const JZRect recruitBar(16, h - 94, w - 32, 88);
        const JZRect mm = minimapRect();
        const bool onUi = (sp.x() >= recruitBar.x() && sp.x() < recruitBar.x() + recruitBar.width() &&
                           sp.y() >= recruitBar.y() && sp.y() < recruitBar.y() + recruitBar.height()) ||
                          (sp.x() >= mm.x() && sp.x() < mm.x() + mm.width() &&
                           sp.y() >= mm.y() && sp.y() < mm.y() + mm.height());
        if (!onUi) {
            const double left = std::max(0.0, margin - sp.x());
            const double right = std::max(0.0, sp.x() - (w - margin));
            const double top = std::max(0.0, margin - sp.y());
            const double bottom = std::max(0.0, sp.y() - (h - margin));
            dx += (right - left) / margin * edgeSpeed;
            dy += (bottom - top) / margin * edgeSpeed;
        }
    }

    if (dx != 0.0 || dy != 0.0)
        camera().move(dx * dt, dy * dt);
}

void WarScene::update(double dt)
{
    // RL 模式: 每个逻辑步开始先走回合事件循环, 没拿到策略就不推进逻辑。
    if (m_envServer && !beginRlRound())
        return;   // 本轮只有 get_state/start/reset/断线

    JZGameScene::update(dt);
    // RL 模式: 蓝方完全由策略控制, 键盘一律不生效 —— 尤其 R 会用随机 seed
    // 重开, 破坏可复现性; 1-5/T 会和外部策略抢蓝方的招募/托管权。
    if (!m_envServer) {
        if (justPressed(JZKey::Key_R))
            resetBattle();
        // Z/X/C/V/B 招募对应 units.csv 顺序; 1-9 留给编组。
        const JZKey recruitKeys[] = { JZKey::Key_Z, JZKey::Key_X, JZKey::Key_C,
                                      JZKey::Key_V, JZKey::Key_B };
        for (int i = 0; i < (int)UnitKind::Count; ++i)
            if (justPressed(recruitKeys[i]))
                recruit(Team::Blue, (UnitKind)i);
        if (justPressed(JZKey::Key_T)) setAutoPilot(!m_autoPilot);

        // 编组参考星际: Ctrl+数字设组, Ctrl+Shift+数字追加, 数字选组, 双击数字定位。
        const bool ctrlDown = isKeyDown(JZKey::Key_Control) ||
                              isKeyDown(JZKey::Key_LControl) ||
                              isKeyDown(JZKey::Key_RControl);
        const bool shiftDown = isKeyDown(JZKey::Key_Shift) ||
                               isKeyDown(JZKey::Key_LShift) ||
                               isKeyDown(JZKey::Key_RShift);
        for (int i = 0; i < 9; ++i) {
            const JZKey key = (JZKey)(JZKey::Key_1 + i);
            if (!justPressed(key))
                continue;
            if (ctrlDown) {
                if (shiftDown) {
                    auto& group = m_controlGroups[i];
                    for (Unit* u : selectedUnits()) {
                        if (std::find(group.begin(), group.end(), u->id) == group.end())
                            group.push_back(u->id);
                    }
                    std::printf("[war] group %d += %zu units\n",
                                i + 1, m_controlGroups[i].size());
                    std::fflush(stdout);
                } else {
                    assignControlGroup(i);
                }
            } else {
                const auto now = std::chrono::steady_clock::now();
                const double gap = std::chrono::duration<double, std::milli>(
                    now - m_groupTapTime[i]).count();
                selectControlGroup(i);
                if (m_lastGroupTap == i && gap < kDoubleClickMs)
                    focusSelection();
                m_lastGroupTap = i;
                m_groupTapTime[i] = now;
            }
        }
        // 星际式命令: M 移动 / A 进攻移动 / P 巡逻 / H 原地不动 / G 待机。
        if (justPressed(JZKey::Key_M)) setPendingCommand(PendingCommand::Move);
        if (justPressed(JZKey::Key_A)) setPendingCommand(PendingCommand::AttackMove);
        if (justPressed(JZKey::Key_P)) {
            if (m_pendingCommand == PendingCommand::Patrol) {
                // 再按 P 完成巡逻点输入; 多选单位共享同一条巡逻路线。
                if (m_patrolDraft.size() >= 2) {
                    for (Unit* u : selectedUnits())
                        orderPatrol(*u, m_patrolDraft);
                }
                m_pendingCommand = PendingCommand::None;
                m_patrolDraft.clear();
            } else {
                setPendingCommand(PendingCommand::Patrol);
            }
        }
        if (justPressed(JZKey::Key_H)) {
            for (Unit* u : selectedUnits())
                orderHold(*u);
            m_pendingCommand = PendingCommand::None;
            m_patrolDraft.clear();
        }
        if (justPressed(JZKey::Key_G)) {
            for (Unit* u : selectedUnits())
                orderGuard(*u);
            m_pendingCommand = PendingCommand::None;
            m_patrolDraft.clear();
        }
    }

    // RL 模式未 start / 断线: 保持画面响应, 但不推进任何对局逻辑。
    if (m_envServer && !(m_envStarted && m_envServer->hasClient())) {
        m_particles.update(dt);
        return;
    }

    m_elapsed += dt;
    updateAudio();
    m_units.advanceAnimations(dt);   // hit 帧事件在这里触发弓箭手发射
    updateArrows(dt);
    updateCameraControl(dt);

    if (!m_finished) {
        updateEconomy(dt);
        updateStrategy(dt);             // 战略层效用: 造什么兵/攒钱 (替代固定轮换)
        updateBuffs(dt);                // Buff 计时 + 牧师范围治疗
        updateHealing(dt);
        updateUnits(dt);
    }

    m_particles.update(dt);

    if (!m_shotPath.empty() && !m_shotDone && m_elapsed >= 2.0) {
        JZImage img = grab();
        const bool ok = !img.isNull() && img.save(m_shotPath);
        std::printf("[war] shot %s -> %s (%dx%d)\n", ok ? "ok" : "FAIL",
                    m_shotPath.c_str(), img.width(), img.height());
        std::fflush(stdout);
        m_shotDone = true;
    }
}

void WarScene::renderBackground(JZPainter* p)
{
    p->fillRect(0, 0, width(), height(), JZColor(11, 15, 26));
    for (int y = 0; y < height(); y += 6) {
        const int a = (int)(16 * (1.0 - (double)y / height()));
        p->fillRect(0, y, width(), 2, JZColor(40, 70, 120, (uint8_t)a));
    }
}

void WarScene::outline(JZPainter* p, int col, int row,
                       const JZColor& color, int width) const
{
    const JZRectF b = m_map.tileBody(col, row);
    p->setPen(JZPen(color, width));
    p->drawRect((int)b.x(), (int)b.y(), (int)b.width(), (int)b.height());
}

void WarScene::drawCastle(JZPainter* p, const Castle& c) const
{
    const JZColor tint = teamColor(c.team);
    double cx = 0, cy = 0;
    for (const Cell& cell : c.cells) {
        outline(p, cell.first, cell.second, tint, 2);
        double x = 0, y = 0;
        m_map.tileCenter(cell.first, cell.second, x, y);
        cx += x; cy += y;
    }
    cx /= (double)c.cells.size();
    cy /= (double)c.cells.size();
    if (!c.art.isNull())
        p->drawPixmap(c.art, (int)(cx - 48), (int)(cy - 58), 96, 75);

    const int bw = 96;
    p->fillRect((int)(cx - bw / 2), (int)(cy - 58), bw, 6, JZColor(18, 24, 36));
    p->fillRect((int)(cx - bw / 2), (int)(cy - 58),
                (int)(bw * std::max(0, c.hp) / c.maxHp), 6, tint);
    JZFont f(13);
    p->setFont(f);
    p->setPen(JZPen(JZColor::White));
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s %d  %dg", teamName(c.team),
                  std::max(0, c.hp), (int)c.gold);
    p->drawText((int)(cx - bw / 2), (int)(cy - 76), buf);
}

void WarScene::drawMine(JZPainter* p, const Mine& m) const
{
    double cx = 0, cy = 0;
    m_map.tileCenter(m.cell.first, m.cell.second, cx, cy);
    outline(p, m.cell.first, m.cell.second,
            m.owner >= 0 ? teamColor((Team)m.owner) : JZColor(150, 150, 160), 1);

    if (!m_mineArt.isNull())
        p->drawPixmap(m_mineArt, (int)(cx - 24), (int)(cy - 30), 48, 38);
    if (m.owner >= 0) {
        p->setPen(JZPen(teamColor((Team)m.owner), 2));
        p->drawRect((int)(cx - 26), (int)(cy - 30), 52, 40);
    }
    if (m.capture > 0.01) {
        p->fillRect((int)(cx - 16), (int)(cy + 16), 32, 3, JZColor(20, 26, 36));
        p->fillRect((int)(cx - 16), (int)(cy + 16),
                    (int)(32 * std::min(1.0, m.capture)), 3, JZColor(240, 220, 120));
    }
}

void WarScene::renderWorld(JZPainter* p)
{
    const JZRectF view = visibleWorld();
    m_map.draw(p, view);
    m_roadMap.draw(p, view);
    m_seaMap.draw(p, view);
    for (const Mine& m : m_mines)
        drawMine(p, m);
    for (const Castle& c : m_castles)
        drawCastle(p, c);

    m_units.draw(p);
    m_units.forEach([&](JZSprite& s) {
        const Unit& u = static_cast<const Unit&>(s);
        if (u.dead)
            return;
        if (!isWorldVisible(u.body(), 40))
            return;
        // 血条
        p->fillRect((int)(u.x - 18), (int)(u.y - 26), 36, 4, JZColor(16, 20, 30));
        p->fillRect((int)(u.x - 18), (int)(u.y - 26),
                    (int)(36 * std::max(0.0, u.hp) / u.maxHp), 4, teamColor(u.team));
        // 星级: 血条上方黄色小点 (0..3 星)
        for (int s = 0; s < u.star; ++s)
            p->fillRect((int)(u.x - 12 + s * 9), (int)(u.y - 34), 6, 5, JZColor(255, 220, 90));

        // 回血中: 头顶一个绿色小十字 (在自家城堡范围内且没满血)
        if (u.hp < u.maxHp && nearCastle(u, m_castles[(int)u.team])) {
            p->fillRect((int)u.x - 1, (int)u.y - 47, 3, 11, JZColor(90, 220, 120));
            p->fillRect((int)u.x - 5, (int)u.y - 43, 11, 3, JZColor(90, 220, 120));
        }

        if (isSelected(u.id)) {
            p->setPen(JZPen(JZColor(255, 225, 120), 2));
            p->drawEllipse((int)(u.x - 22), (int)(u.y - 22), 44, 44);
            // 指令线: 让"下发指令"立刻看得见
            if (u.order != Order::Guard && u.pathGoal.first >= 0) {
                double gx = 0, gy = 0;
                m_map.tileCenter(u.pathGoal.first, u.pathGoal.second, gx, gy);
                p->setPen(JZPen(JZColor(255, 225, 120, 140), 1));
                p->drawLine((int)u.x, (int)u.y, (int)gx, (int)gy);
            }
        }
    });
    m_arrows.draw(p);   // 箭矢画在单位之上, 弧线飞行可见
    m_particles.draw(p, view);
}

JZRect WarScene::unitButtonRect(int index) const
{
    // 5 个兵种按钮紧凑排列 (140px + 4 间距), 托管按钮留在最右。
    return JZRect(20 + index * 144, height() - 84, 140, 68);
}

JZRect WarScene::autopilotRect() const
{
    // 贴在底部招募栏右侧, 和招募按钮同一高度
    return JZRect(width() - 200, height() - 84, 180, 68);
}

JZRect WarScene::minimapRect() const
{
    return JZRect(width() - 236, 10, 226, 128);
}

JZPoint WarScene::minimapToWorld(const JZPoint& screen) const
{
    const JZRect r = minimapRect();
    const JZRectF ext = mapExtent();
    const int pad = 5;
    const double iw = std::max(1, r.width() - pad * 2);
    const double ih = std::max(1, r.height() - pad * 2);
    const double nx = (screen.x() - (r.x() + pad)) / iw;
    const double ny = (screen.y() - (r.y() + pad)) / ih;
    return JZPoint((int)(nx * ext.width()), (int)(ny * ext.height()));
}

void WarScene::drawMinimap(JZPainter* p)
{
    const JZRect r = minimapRect();
    const JZRectF ext = mapExtent();
    const int pad = 5;
    const int ix = r.x() + pad;
    const int iy = r.y() + pad;
    const int iw = r.width() - pad * 2;
    const int ih = r.height() - pad * 2;

    p->fillRoundRect(r.x(), r.y(), r.width(), r.height(), 8, JZColor(10, 15, 24, 225));
    p->setPen(JZPen(JZColor(70, 100, 150), 1));
    p->drawRoundRect(r.x(), r.y(), r.width(), r.height(), 8);
    p->fillRect(ix, iy, iw, ih, JZColor(28, 50, 36));

    const auto toM = [&](double wx, double wy, double& mx, double& my) {
        mx = ix + wx / ext.width() * iw;
        my = iy + wy / ext.height() * ih;
    };

    // 道路与河流: 逐格读语义层。格子尺寸必须按**小地图**尺寸算,
    // 不是世界砖尺寸 (否则每格画 64px, 整块面板糊成一团色块)。
    const double cellW = (double)iw / kCols;
    const double cellH = (double)ih / kRows;
    for (int r = 0; r < kRows; ++r) {
        for (int c = 0; c < kCols; ++c) {
            const int id = m_terrain.tileAt(c, r);
            if (id != kSemRoad && id != kSemSea)
                continue;
            double wx = 0, wy = 0, mx = 0, my = 0;
            m_map.tileCenter(c, r, wx, wy);
            toM(wx, wy, mx, my);
            // 必须铺满整格并和邻格重叠 1px; 留 80% 会露出深绿背景, 就是绿色横竖线。
            int x0 = (int)std::floor(mx - cellW * 0.5);
            int y0 = (int)std::floor(my - cellH * 0.5);
            int x1 = (int)std::ceil(mx + cellW * 0.5) + 1;
            int y1 = (int)std::ceil(my + cellH * 0.5) + 1;
            x0 = std::max(x0, ix);
            y0 = std::max(y0, iy);
            x1 = std::min(x1, ix + iw);
            y1 = std::min(y1, iy + ih);
            if (x1 > x0 && y1 > y0)
                p->fillRect(x0, y0, x1 - x0, y1 - y0,
                            id == kSemSea ? JZColor(44, 90, 140) : JZColor(150, 120, 70));
        }
    }
    // 金矿
    for (const Mine& m : m_mines) {
        double cx = 0, cy = 0;
        m_map.tileCenter(m.cell.first, m.cell.second, cx, cy);
        double mx = 0, my = 0;
        toM(cx, cy, mx, my);
        p->fillRect((int)mx - 2, (int)my - 2, 5, 5,
                    m.owner >= 0 ? teamColor((Team)m.owner) : JZColor(235, 200, 90));
    }
    // 城堡
    for (const Castle& c : m_castles) {
        double cx = 0, cy = 0;
        for (const Cell& cell : c.cells) {
            double x = 0, y = 0;
            m_map.tileCenter(cell.first, cell.second, x, y);
            cx += x; cy += y;
        }
        cx /= (double)c.cells.size();
        cy /= (double)c.cells.size();
        double mx = 0, my = 0;
        toM(cx, cy, mx, my);
        p->fillRect((int)mx - 4, (int)my - 4, 9, 8, teamColor(c.team));
    }
    // 部队
    m_units.forEach([&](JZSprite& s) {
        const Unit& u = static_cast<const Unit&>(s);
        if (u.dead)
            return;
        double mx = 0, my = 0;
        toM(u.x, u.y, mx, my);
        const bool sel = (u.id == m_selectedId);
        p->fillRect((int)mx - 1, (int)my - 1, sel ? 4 : 3, sel ? 4 : 3,
                    sel ? JZColor(255, 225, 120) : teamColor(u.team));
    });
    // 视口框
    const JZRectF v = camera().visibleRect();
    double mx0 = 0, my0 = 0, mx1 = 0, my1 = 0;
    toM(v.x(), v.y(), mx0, my0);
    toM(v.x() + v.width(), v.y() + v.height(), mx1, my1);
    p->setPen(JZPen(JZColor(255, 255, 255, 190), 1));
    p->drawRect((int)mx0, (int)my0, (int)(mx1 - mx0), (int)(my1 - my0));

    JZFont f(11);
    p->setFont(f);
    p->setPen(JZPen(JZColor(150, 180, 220)));
    p->drawText(r.x() + 8, r.y() + 13, "MAP");
}

void WarScene::renderHud(JZPainter* p)
{
    JZFont small(14);
    JZFont title(18);

    // ---- 顶部信息面板 ----
    p->fillRoundRect(12, 10, 372, 84, 8, JZColor(12, 18, 30, 218));
    p->setPen(JZPen(JZColor(64, 86, 120), 1));
    p->drawRoundRect(12, 10, 372, 84, 8);

    p->setFont(title);
    p->setPen(JZPen(JZColor(232, 240, 255)));
    char titleBuf[96];
    std::snprintf(titleBuf, sizeof(titleBuf), "Tile War - random map  seed %u", m_seed);
    p->drawText(26, 18, titleBuf);

    p->setFont(small);
    char buf[160];
    const size_t blue = (size_t)unitCount(Team::Blue);
    const size_t red = (size_t)unitCount(Team::Red);
    // 战略决策名附在兵力行尾: 让"效用选了什么"在画面上可见 (后台模式看 debugText)。
    std::snprintf(buf, sizeof(buf), "BLUE  gold %4d  units %2zu  ai:%s",
                  (int)m_castles[0].gold, blue, m_castles[0].strategyChoice.c_str());
    p->setPen(JZPen(teamColor(Team::Blue)));
    p->drawText(26, 44, buf);
    std::snprintf(buf, sizeof(buf), "RED   gold %4d  units %2zu  ai:%s",
                  (int)m_castles[1].gold, red, m_castles[1].strategyChoice.c_str());
    p->setPen(JZPen(teamColor(Team::Red)));
    p->drawText(26, 64, buf);

    // ---- 选中信息 ----
    if (m_selectedIds.size() > 1) {
        std::snprintf(buf, sizeof(buf), "%zu units selected  (drag box / Shift click / double click)",
                      m_selectedIds.size());
    } else if (Unit* sel = findUnit(m_selectedId)) {
        std::snprintf(buf, sizeof(buf),
                      "%s  HP %d/%d  order %s  path %zu/%zu  star %d xp %.0f",
                      unitName(sel->kind), (int)std::max(0.0, sel->hp),
                      (int)sel->maxHp, orderName(sel->order),
                      sel->commandPath.empty() ? 0 : sel->commandIndex + 1,
                      sel->commandPath.size(), sel->star, sel->xp);
        p->setPen(JZPen(JZColor(255, 225, 120)));
        p->drawText(26, 84, buf);
    } else {
        p->setPen(JZPen(JZColor(150, 170, 200)));
        p->drawText(26, 84, "no unit selected");
    }

    // ---- 操作提示 ----
    p->setPen(JZPen(JZColor(150, 175, 210)));
    p->drawText(12, height() - 106,
                "R new map   Z/X/C/V/B recruit   T autopilot   left: select/drag/Shift/dblclick   "
                "edge scroll");
    p->drawText(12, height() - 88,
                "right: ground move / enemy attack / friend follow / mine gather   "
                "A+left ground attack-move / enemy force attack");
    if (m_pendingCommand != PendingCommand::None) {
        p->setPen(JZPen(JZColor(255, 225, 120)));
        p->drawText(12, height() - 70, pendingCommandName(m_pendingCommand));
    }

    if (m_dragSelecting) {
        const int x0 = std::min(m_dragStartScreen.x(), m_dragCurrentScreen.x());
        const int y0 = std::min(m_dragStartScreen.y(), m_dragCurrentScreen.y());
        const int x1 = std::max(m_dragStartScreen.x(), m_dragCurrentScreen.x());
        const int y1 = std::max(m_dragStartScreen.y(), m_dragCurrentScreen.y());
        p->fillRect(x0, y0, x1 - x0, y1 - y0, JZColor(120, 190, 255, 40));
        p->setPen(JZPen(JZColor(120, 190, 255), 1));
        p->drawRect(x0, y0, x1 - x0, y1 - y0);
    }

    // ---- 底部招募栏 ----
    p->fillRoundRect(16, height() - 94, width() - 32, 88, 10, JZColor(18, 24, 38));
    for (int i = 0; i < (int)UnitKind::Count; ++i) {
        const JZRect r = unitButtonRect(i);
        const int cost = unitCost((UnitKind)i);
        const bool afford = m_castles[0].gold >= cost;
        p->fillRect(r.x(), r.y(), r.width(), r.height(),
                    afford ? JZColor(30, 44, 68) : JZColor(26, 30, 40));
        p->setPen(JZPen(afford ? JZColor(96, 140, 200) : JZColor(60, 66, 80), 1));
        p->drawRect(r.x(), r.y(), r.width(), r.height());
        if (!m_unitIcons[i].isNull())
            p->drawPixmap(m_unitIcons[i], r.x() + 4, r.y() + 6, 54, 54);
        p->setFont(small);
        p->setPen(JZPen(afford ? JZColor::White : JZColor(120, 128, 145)));
        p->drawText(r.x() + 64, r.y() + 14, unitName((UnitKind)i));
        char tip[64];
        std::snprintf(tip, sizeof(tip), "%d gold   key %c", cost, kRecruitKeys[i]);
        p->setPen(JZPen(afford ? JZColor(235, 205, 120) : JZColor(110, 110, 120)));
        p->drawText(r.x() + 64, r.y() + 40, tip);
    }

    // ---- 托管开关 (蓝方交给 AI, 和红方同一套行为树) ----
    {
        const JZRect r = autopilotRect();
        p->fillRect(r.x(), r.y(), r.width(), r.height(),
                    m_autoPilot ? JZColor(30, 84, 56) : JZColor(30, 38, 52));
        p->setPen(JZPen(m_autoPilot ? JZColor(96, 220, 140) : JZColor(90, 100, 120), 1));
        p->drawRect(r.x(), r.y(), r.width(), r.height());
        p->setFont(small);
        p->setPen(JZPen(m_autoPilot ? JZColor(150, 240, 180) : JZColor::White));
        p->drawText(r.x() + 16, r.y() + 16, m_autoPilot ? "AUTOPILOT ON" : "AUTOPILOT OFF");
        p->setPen(JZPen(JZColor(150, 170, 200)));
        p->drawText(r.x() + 16, r.y() + 42, "delegate blue to AI   key T");
    }

    drawMinimap(p);

    if (m_finished) {
        p->fillRect(width() / 2 - 180, height() / 2 - 46, 360, 92,
                    JZColor(8, 12, 22, 220));
        p->setPen(JZPen(teamColor(m_winner), 2));
        p->drawRect(width() / 2 - 180, height() / 2 - 46, 360, 92);
        JZFont big(28);
        p->setFont(big);
        p->setPen(JZPen(JZColor::White));
        char win[64];
        std::snprintf(win, sizeof(win), "%s VICTORY", teamName(m_winner));
        p->drawText(width() / 2 - 120, height() / 2 - 22, win);
        p->setFont(small);
        p->drawText(width() / 2 - 120, height() / 2 + 14, "Press R to restart");
    }
}

void WarScene::sceneMousePressEvent(JZSceneMouseEvent* event)
{
    if (!event)
        return;
    m_mouseSeen = true;
    if (m_envServer)
        return;   // RL 模式: 蓝方由策略独占, 鼠标招募/选人/下令一律忽略

    if (event->button == JZMouseEvent::RightButton) {
        const JZPoint sp = event->screenPos;
        const JZPoint wp = event->scenePos;

        // 右键点在 UI 上不下令。
        for (int i = 0; i < (int)UnitKind::Count; ++i) {
            const JZRect r = unitButtonRect(i);
            if (sp.x() >= r.x() && sp.x() < r.x() + r.width() &&
                sp.y() >= r.y() && sp.y() < r.y() + r.height())
                return;
        }
        const JZRect autopilotUi = autopilotRect();
        if (sp.x() >= autopilotUi.x() && sp.x() < autopilotUi.x() + autopilotUi.width() &&
            sp.y() >= autopilotUi.y() && sp.y() < autopilotUi.y() + autopilotUi.height())
            return;
        const JZRect minimapUi = minimapRect();
        if (sp.x() >= minimapUi.x() && sp.x() < minimapUi.x() + minimapUi.width() &&
            sp.y() >= minimapUi.y() && sp.y() < minimapUi.y() + minimapUi.height())
            return;

        // 右键 = 给目标: 敌人→攻击, 友方→跟随, 矿→采集, 敌城→攻城, 空地→移动。
        m_pendingCommand = PendingCommand::None;
        m_patrolDraft.clear();
        m_dragSelecting = false;
        if (m_autoPilot || m_selectedIds.empty())
            return;

        if (Unit* enemy = unitAt(wp.x(), wp.y(), (int)Team::Red)) {
            for (Unit* u : selectedUnits())
                orderAttackUnit(*u, enemy->id);
            return;
        }
        if (Unit* friend_ = unitAt(wp.x(), wp.y(), (int)Team::Blue)) {
            for (Unit* u : selectedUnits()) {
                if (u->id != friend_->id)   // 不跟自己
                    orderFollow(*u, friend_->id);
            }
            return;
        }
        int col = 0, row = 0;
        if (!m_map.cellAtWorld(wp.x(), wp.y(), col, row))
            return;
        const int mine = mineIndexAt(col, row);
        if (mine >= 0) {
            for (Unit* u : selectedUnits())
                orderGather(*u, mine);
            return;
        }
        for (int i = 0; i < (int)m_castles.size(); ++i) {
            if (m_castles[i].team != Team::Red)
                continue;
            for (const Cell& c : m_castles[i].cells) {
                if (c.first == col && c.second == row) {
                    for (Unit* u : selectedUnits())
                        orderAttackCastle(*u, i);
                    return;
                }
            }
        }
        if (walkableAt(col, row)) {
            for (Unit* u : selectedUnits())
                orderMove(*u, Cell(col, row));
        }
        return;
    }
    if (event->button != JZMouseEvent::LeftButton)
        return;

    const JZPoint sp = event->screenPos;
    const JZPoint wp = event->scenePos;

    // 1) 底部招募按钮
    for (int i = 0; i < (int)UnitKind::Count; ++i) {
        const JZRect r = unitButtonRect(i);
        if (sp.x() >= r.x() && sp.x() < r.x() + r.width() &&
            sp.y() >= r.y() && sp.y() < r.y() + r.height()) {
            recruit(Team::Blue, (UnitKind)i);
            m_pendingCommand = PendingCommand::None;
            m_patrolDraft.clear();
            return;
        }
    }

    // 1.5) 托管开关
    {
        const JZRect r = autopilotRect();
        if (sp.x() >= r.x() && sp.x() < r.x() + r.width() &&
            sp.y() >= r.y() && sp.y() < r.y() + r.height()) {
            setAutoPilot(!m_autoPilot);
            return;
        }
    }

    // 2) 小地图: 点击/拖动跳转
    const JZRect mm = minimapRect();
    if (sp.x() >= mm.x() && sp.x() < mm.x() + mm.width() &&
        sp.y() >= mm.y() && sp.y() < mm.y() + mm.height()) {
        const JZPoint w = minimapToWorld(sp);
        camera().setPosition(w.x(), w.y());
        m_minimapDrag = true;
        return;
    }

    // 3) 点自己的部队 → 选中 / Shift 加减 / 双击选附近同类
    if (Unit* own = unitAt(wp.x(), wp.y(), (int)Team::Blue)) {
        const auto now = std::chrono::steady_clock::now();
        const double gap = std::chrono::duration<double, std::milli>(
            now - m_lastClickTime).count();
        const bool dbl = m_lastClickKind == (int)own->kind &&
                         gap < kDoubleClickMs &&
                         std::abs(sp.x() - m_lastClickScreen.x()) <= kDoubleClickPixels &&
                         std::abs(sp.y() - m_lastClickScreen.y()) <= kDoubleClickPixels;
        m_lastClickTime = now;
        m_lastClickScreen = sp;
        m_lastClickKind = (int)own->kind;
        if (dbl) {
            selectSameKindNear(own);
            return;
        }
        const bool additive = (event->modifiers & JZKeyEvent::ShiftModifier) != 0 ||
                              isKeyDown(JZKey::Key_Shift) ||
                              isKeyDown(JZKey::Key_LShift) ||
                              isKeyDown(JZKey::Key_RShift);
        selectUnit(own, additive);
        return;
    }

    // 3.2) 命令模式: M/A 点为移动/进攻移动, P 点逐次添加巡逻点
    if (m_pendingCommand != PendingCommand::None) {
        if (!m_selectedIds.empty()) {
            if (Unit* enemy = unitAt(wp.x(), wp.y(), (int)Team::Red)) {
                if (m_pendingCommand == PendingCommand::AttackMove ||
                    m_pendingCommand == PendingCommand::Move) {
                    for (Unit* u : selectedUnits())
                        orderAttackUnit(*u, enemy->id);
                    m_pendingCommand = PendingCommand::None;
                    m_patrolDraft.clear();
                }
                return;
            }
            int col = 0, row = 0;
            if (!m_map.cellAtWorld(wp.x(), wp.y(), col, row) || !walkableAt(col, row))
                return;
            const Cell p(col, row);
            if (m_pendingCommand == PendingCommand::Patrol) {
                if (m_patrolDraft.empty() || m_patrolDraft.back() != p)
                    m_patrolDraft.push_back(p);
                return;
            }
            for (Unit* u : selectedUnits()) {
                if (m_pendingCommand == PendingCommand::Move)
                    orderMove(*u, p);
                else if (m_pendingCommand == PendingCommand::AttackMove)
                    orderAttackMove(*u, p);
            }
        }
        m_pendingCommand = PendingCommand::None;
        m_patrolDraft.clear();
        return;
    }

    // 4) 左键只做选择: 敌人/敌城/空地都不下令, 空地按下开始框选。
    if (!findUnit(m_selectedId) && !m_selectedIds.empty()) {
        setSelection({});
        return;
    }

    int dragCol = 0, dragRow = 0;
    if (m_map.cellAtWorld(wp.x(), wp.y(), dragCol, dragRow)) {
        m_dragSelecting = true;
        m_dragStartScreen = sp;
        m_dragCurrentScreen = sp;
        m_dragStartScene = wp;
        m_dragCurrentScene = wp;
    }
}

void WarScene::sceneMouseMoveEvent(JZSceneMouseEvent* event)
{
    if (!event)
        return;
    m_mouseSeen = true;
    if (m_minimapDrag) {
        const uint32_t leftMask = (uint32_t)1u << (int)JZMouseEvent::LeftButton;
        if ((event->buttons & leftMask) == 0) {
            m_minimapDrag = false;
            return;
        }
        const JZPoint w = minimapToWorld(event->screenPos);
        camera().setPosition(w.x(), w.y());
        return;
    }
    if (m_dragSelecting) {
        m_dragCurrentScreen = event->screenPos;
        m_dragCurrentScene = event->scenePos;
    }
}

void WarScene::sceneMouseReleaseEvent(JZSceneMouseEvent* event)
{
    if (!event)
        return;
    m_mouseSeen = true;
    if (m_minimapDrag) {
        m_minimapDrag = false;
        return;
    }
    if (!m_dragSelecting)
        return;

    m_dragCurrentScreen = event->screenPos;
    m_dragCurrentScene = event->scenePos;
    const double dx = m_dragCurrentScreen.x() - m_dragStartScreen.x();
    const double dy = m_dragCurrentScreen.y() - m_dragStartScreen.y();
    const bool dragged = std::sqrt(dx * dx + dy * dy) >= kDragThreshold;
    m_dragSelecting = false;

    if (dragged) {
        const double x0 = std::min(m_dragStartScene.x(), m_dragCurrentScene.x());
        const double y0 = std::min(m_dragStartScene.y(), m_dragCurrentScene.y());
        const double x1 = std::max(m_dragStartScene.x(), m_dragCurrentScene.x());
        const double y1 = std::max(m_dragStartScene.y(), m_dragCurrentScene.y());
        const bool additive = (event->modifiers & JZKeyEvent::ShiftModifier) != 0 ||
                              isKeyDown(JZKey::Key_Shift) ||
                              isKeyDown(JZKey::Key_LShift) ||
                              isKeyDown(JZKey::Key_RShift);
        selectInRect(JZRectF(x0, y0, x1 - x0, y1 - y0), additive);
        return;
    }

    // 左键单击空地不移动; 右键才下令。
}

std::string WarScene::debugText() const
{
    int owned[2] = {0, 0};
    for (const Mine& m : m_mines)
        if (m.owner >= 0 && m.owner < 2)
            ++owned[m.owner];
    char buf[320];
    std::snprintf(buf, sizeof(buf),
                  "\nSeed %u  bridges %zu  Units %zu  Castle %d/%d  Mine %d/%d  Cam %.0f,%.0f"
                  "\nStrat RED %s %.2f  BLUE %s %.2f",
                  m_seed, m_bridgeRows.size(), m_units.size(),
                  std::max(0, m_castles[1].hp), std::max(0, m_castles[0].hp),
                  owned[0], owned[1], camera().x(), camera().y(),
                  m_castles[1].strategyChoice.c_str(), m_castles[1].strategyScore,
                  m_castles[0].strategyChoice.c_str(), m_castles[0].strategyScore);
    return JZGameScene::debugText() + buf;
}
