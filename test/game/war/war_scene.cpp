#include "war_scene.h"

#include "JZTileAutoTiler.h"
#include "war_random_map.h"
#include "check/war_path_check.h"
#include "ui/war_hud.h"
#include "war_env_server.h"
#include "war_unit_ai.h"
#include "war_unit_behavior.h"
#include "war_unit_types.h"
#include "war_command.h"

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
#include "../mini_games/particle_art.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <functional>
#include <cstdlib>
#include <string>

namespace {
const int kTile = 64;          // H3 原砖 32x32, 放大 2 倍
// H3 时间口径: 1 天 10 秒, 7 天一周(70s), 4 周一个月(280s)。
const double kSecondsPerDay = 10.0;
const int kDaysPerWeek = 7;
const int kWeeksPerMonth = 4;
// 语义: 0 草 / 1 路 / 2 海; 图集布局与掩码表来自 terrain/terrain.json
const int kSemGrass = WarMapTile::Grass;
const int kSemRoad = WarMapTile::Road;
const int kSemSea = WarMapTile::Sea;
const int kRectNeighbors[8][2] = {
    {1, 0}, {1, -1}, {0, -1}, {-1, -1},
    {-1, 0}, {-1, 1}, {0, 1}, {1, 1}
};
// 城堡数值规则见 WarCastleRules (war_castle.h/.cpp)
const double kAggro = 5.0 * kTile;     // 警戒半径 (世界像素)

// ---- 音频: 素材不存在就是静音 (路径与 tools/export_assets.py 导出的一致) ----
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

JZColor teamColor(WarTeam team)
{
    return team == WarTeam::Blue
        ? JZColor(90, 170, 255) : JZColor(255, 110, 110);
}

} // namespace

WarScene::WarScene()
{
    // HUD 分段做成 JWidget 子控件; 鼠标事件由基类转发回场景。
    m_statusHud = new WarStatusHud(this, this);
    m_recruitHud = new WarRecruitHud(this, this);
    m_minimapHud = new WarMinimapHud(this, this);
    m_overlayHud = new WarOverlayHud(this, this);
    // 素材由 WarLoadingScene 分步加载; 构造保持轻量, 避免卡住加载画面。
}

void WarScene::onShow()
{
    // 建一局完整的初始状态供渲染/相机用。RL 模式下这局不算"开始":
    // update 会因 sessionActive()==false 挂起逻辑, 真正开局由 start 命令触发。
    setFocus();
    if (m_checkMode) {
        // 进入场景时就筛选用例, 之后建图只认命中的列表。
        const std::string dir = jzApp ? jzApp->applicationDirPath() : std::string(".");
        m_check.reset(new WarPathCheck(this, dir, m_checkCaseFilter));
        m_check->loadCases();
    }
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
    return JZRectF(0, 0, m_cols * kTile, m_rows * kTile);
}

bool WarScene::inMap(int c, int r) const
{
    return c >= 0 && r >= 0 && c < m_cols && r < m_rows;
}

bool WarScene::isExplored(int col, int row) const
{
    if (!m_fogEnabled)
        return true;
    if (!inMap(col, row))
        return false;
    return m_fogExplored[(size_t)row * m_cols + col] != 0;
}

bool WarScene::isWorldExplored(double wx, double wy) const
{
    int col = 0, row = 0;
    if (!m_map.cellAtWorld(wx, wy, col, row))
        return false;
    return isExplored(col, row);
}

void WarScene::updateFog()
{
    if (!m_fogEnabled)
        return;
    // 探索是永久的: 只置 1, 不清除旧格子。
    const auto reveal = [&](double wx, double wy) {
        int cc = 0, cr = 0;
        if (!m_map.cellAtWorld(wx, wy, cc, cr))
            return;
        const int r2 = m_fogVision * m_fogVision;
        for (int dr = -m_fogVision; dr <= m_fogVision; ++dr) {
            for (int dc = -m_fogVision; dc <= m_fogVision; ++dc) {
                if (dc * dc + dr * dr > r2 || !inMap(cc + dc, cr + dr))
                    continue;
                m_fogExplored[(size_t)(cr + dr) * m_cols + (cc + dc)] = 1;
            }
        }
    };

    // 己方单位与城堡提供视野; 敌人不帮玩家开图。
    m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
        if (!u.dead && u.team == WarTeam::Blue)
            reveal(u.x, u.y);
    });
    for (const WarCastle& c : m_castles) {
        if (c.team != WarTeam::Blue || c.cells.empty())
            continue;
        double cx = 0, cy = 0;
        WarCastleRules::center(c, m_map, cx, cy);
        reveal(cx, cy);
    }
}

void WarScene::drawFog(JZPainter* p, const JZRectF& view)
{
    if (!p || !m_fogEnabled)
        return;
    for (int row = 0; row < m_rows; ++row) {
        for (int col = 0; col < m_cols; ++col) {
            if (isExplored(col, row))
                continue;
            const JZRectF body = m_map.tileBody(col, row);
            if (!body.intersects(view))
                continue;
            p->fillRect((int)body.x(), (int)body.y(), (int)body.width(), (int)body.height(),
                        JZColor(6, 9, 16));
        }
    }
}

std::vector<WarCell> WarScene::footprint(int anchorC, int anchorR) const
{
    static const int kShape[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    std::vector<WarCell> out;
    for (const auto& d : kShape) {
        const int c = anchorC + d[0];
        const int r = anchorR + d[1];
        if (inMap(c, r))
            out.emplace_back(c, r);
    }
    return out;
}

void WarScene::loadMapConfig(uint32_t seed)
{
    if (m_mapConfigPath.empty()) {
        // 随机图也是一张配置: seed=0 每局重抽, RL 的 reset(seed) 传非 0 值保证可复现。
        m_mapConfig = generateRandomWarMap(seed);
    } else {
        std::string err;
        if (!loadWarMapConfig(m_mapConfigPath, m_mapConfig, err)) {
            std::printf("[war] FATAL fixed map: %s\n", err.c_str());
            std::fflush(stdout);
            if (jzApp) jzApp->exit(2);
            return;
        }
    }
    m_cols = m_mapConfig.cols;
    m_rows = m_mapConfig.rows;
    m_seed = m_mapConfig.seed;
}

void WarScene::buildMap(uint32_t seed)
{
    loadMapConfig(seed);
    buildMapFromConfig();
}

void WarScene::buildMapFromConfig()
{
    m_cols = m_mapConfig.cols;
    m_rows = m_mapConfig.rows;
    m_seed = m_mapConfig.seed;
    m_rngState = m_seed ? m_seed : 1u;   // 同一张地图 -> 同一串局部让路选择 (可复现)
    m_fogEnabled = m_mapConfig.fog;
    m_fogVision = std::max(1, m_mapConfig.fogVision);
    m_fogExplored.assign((size_t)m_cols * m_rows, 0);
    m_bridgeRows = m_mapConfig.bridgeRows;
    m_riverCenter = m_mapConfig.riverCenter;
    m_riverWidth = m_mapConfig.riverWidth;
    const std::vector<int>& tiles = m_mapConfig.tiles;

    // 语义层: 玩法碰撞只看这张图; 三张渲染层由自动选砖器从语义图生成。
    m_terrain.setTileset(m_tileset);
    m_terrain.setGrid(JZTileMap::Grid::Rect);
    // setTileset 默认把所有 id 标成实心, 草地/道路必须显式解除。
    m_terrain.setSolid(kSemGrass, false);
    m_terrain.setSolid(kSemRoad, false);
    m_terrain.setSolid(kSemSea, true);
    m_terrain.setTiles(m_cols, m_rows, tiles);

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

    // 城堡/金矿: 配置里城堡只有一个位置, 占地由城堡自身 footprint 推出。
    // 保留按 team 索引的两项; 缺失阵营用空 cells 表示不存在。
    m_castles.clear();
    m_castles.add(WarTeam::Blue, std::vector<WarCell>());
    m_castles.add(WarTeam::Red, std::vector<WarCell>());
    const int foot = WarCastleRules::footprint();
    for (const WarMapCastleConfig& cfg : m_mapConfig.castles) {
        WarCastle& slot = m_castles[(int)cfg.team];
        slot.team = cfg.team;
        slot.cells.clear();
        const int c0 = (int)std::floor(cfg.at.first);
        const int r0 = (int)std::floor(cfg.at.second);
        for (int dr = 0; dr < foot; ++dr) {
            for (int dc = 0; dc < foot; ++dc) {
                if (inMap(c0 + dc, r0 + dr))
                    slot.cells.push_back(WarCell(c0 + dc, r0 + dr));
            }
        }
    }

    m_mines.clear();
    for (const WarCell& mc : m_mapConfig.mines) {
        Mine m;
        m.cell = mc;
        m.owner = -1;
        m.capture = 0;
        m_mines.push_back(m);
    }

    size_t blueUnits = 0, redUnits = 0;
    for (const WarMapUnitConfig& u : m_mapConfig.units) {
        if (u.team == WarTeam::Blue) ++blueUnits;
        else ++redUnits;
    }
    std::printf("[war] map '%s' seed %u  bridges %zu (",
                m_mapConfig.name.empty() ? "custom" : m_mapConfig.name.c_str(),
                m_seed, m_bridgeRows.size());
    for (size_t i = 0; i < m_bridgeRows.size(); ++i) {
        // 堤道是 3 格宽 (中心行 ±1), 这里打出来方便核对
        std::printf("%s%d-%d", i ? ", " : "",
                    m_bridgeRows[i] - 1, m_bridgeRows[i] + 1);
    }
    std::printf(")  mines %zu  units %zu/%zu\n",
                m_mines.size(), blueUnits, redUnits);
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
        // 无素材直接报错退出 (不再运行时生成 SVG): 素材由 tools/export_assets.py
        // 从 H3 数据离线导出。退出码非 0 让脚本能区分"跑完 vs 缺素材"。
        const bool terrainOk = hasManifest && !res->pixmap("terrain").isNull();
        const bool mineOk = hasManifest && !res->pixmap("gold_mine").isNull();
        const bool dataOk = WarSkills::instance().errorCount() == 0;
        if (!m_mapConfigPath.empty()) {
            std::string err;
            if (!loadWarMapConfig(m_mapConfigPath, m_mapConfig, err)) {
                std::printf("[war] FATAL fixed map: %s\n", err.c_str());
                std::fflush(stdout);
                if (jzApp) jzApp->exit(2);
                return false;
            }
        }
        if (!hasManifest || !terrainOk || !mineOk || !dataOk) {
            std::printf("[war] FATAL: manifest=%d terrain=%d gold_mine=%d data=%d. "
                        "Run tools/export_assets.py <Heroes3 dir> first.\n",
                        (int)hasManifest, (int)terrainOk, (int)mineOk, (int)dataOk);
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
        m_castleRenderer.setArt(WarTeam::Blue, res->pixmap("castle_blue"));
        m_castleRenderer.setArt(WarTeam::Red,  res->pixmap("castle_red"));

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
        const WarTeam team = (m_loadStep == 2) ? WarTeam::Blue : WarTeam::Red;
        const char* suffix = team == WarTeam::Blue ? "_blue" : "_red";
        const int t = (int)team;
        const int kinds = std::min((int)WarUnitKind::Count, WarSkills::instance().unitCount());
        for (; m_loadKind < kinds; ++m_loadKind) {
            const char* name = WarUnitType::resName((WarUnitKind)m_loadKind);
            const std::string setName = std::string(name) + suffix;
            if (team == WarTeam::Blue)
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

void WarScene::playHitSound(const WarUnit& victim)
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
    // --test: 建图时就加载当前用例 (已按 name 筛过), 检查结束再切下一张。
    if (m_checkMode && m_check && m_check->hasCases()) {
        WarMapConfig cfg;
        if (m_check->loadCurrentCase(cfg)) {
            prepareCheckMap(cfg);
            m_check->beginCase(cfg);
            return;
        }
    }
    buildMap(seed);              // R 键重开 = 换一张随机地图; RL 可传固定 seed
    resetBattleState();
}

void WarScene::prepareCheckMap(const WarMapConfig& cfg)
{
    m_mapConfig = cfg;
    buildMapFromConfig();
    resetBattleState();
}

void WarScene::resetBattleState()
{
    m_units.clear();
    m_arrows.clear();
    m_particles.clear();
    m_selectedId = -1;
    m_selectedIds.clear();
    for (auto& group : m_controlGroups)
        group.clear();
    m_dragSelecting = false;
    m_nextId = m_mapConfig.nextUnitId();   // 地图 id 空间之后接着分配 (招募/临时单位)
    m_elapsed = 0;
    m_lastIncomeDay = 0;
    m_gameWeek = m_gameDay = m_gameMonth = 1;
    m_weekNew = false;
    m_selectedCastle = -1;
    m_finished = false;
    m_victory = m_mapConfig.victory;
    m_stats.reset();
    m_minimapDrag = false;
    stopBattleLayer(0);
    m_combatUntil = 0;
    m_lastHitSound = -1.0;
    for (WarCastle& c : m_castles) {
        WarCastleRules::reset(c, c.team, c.cells);
        for (const WarMapCastleConfig& cfg : m_mapConfig.castles) {
            if (cfg.team != c.team)
                continue;
            if (cfg.hasHp)
                c.hp = c.maxHp = cfg.hp;
            break;
        }
        if (!c.cells.empty())
            WarCastleRules::refreshWeekStock(c);
    }
    // player i 对应 team i; 经济和战略都归 player, 每局重建。
    m_players.clear();
    for (int i = 0; i < m_mapConfig.players; ++i) {
        WarPlayer p;
        p.id = i;
        p.team = (i == 0) ? WarTeam::Blue : WarTeam::Red;
        const bool mapAi = i < (int)m_mapConfig.playerAi.size()
            ? m_mapConfig.playerAi[i] : (i != 0);
        p.human = !mapAi && !(m_autoPilot && i == 0);
        p.gold = WarCastleRules::startGold();
        m_players.push_back(std::move(p));
    }
    attachStrategy();
    for (Mine& m : m_mines) {
        m.owner = -1;
        m.capture = 0;
    }
    // 桥头守卫也是配置里的单位 (随机图由 war_random_map 写入), 不再单开一条路径。
    spawnConfiguredUnits();
    updateFog();              // 初始视野: 己方出生点周围先打开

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
    return m_castles.occupies(col, row);
}

const WarCastle* WarScene::castleAt(WarCell cell) const
{
    return m_castles.at(cell);
}

int WarScene::castleIndexAt(WarCell cell) const
{
    return m_castles.indexAt(cell);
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

WarCell WarScene::spawnCell(const WarCastle& c) const
{
    return WarCastleRules::spawnCell(
        c, m_map,
        [this](int col, int row) { return walkableAt(col, row); },
        [this](int col, int row) {
            bool occupied = false;
            m_units.forEach([&](JZSprite& s) {
                const WarUnit& u = static_cast<const WarUnit&>(s);
                if (!u.dead && u.cell.first == col && u.cell.second == row)
                    occupied = true;
            });
            return occupied;
        });
}

WarCell WarScene::castleApproach(const WarCastle& c, const WarUnit& u) const
{
    const WarCell cell = WarCastleRules::approach(
        c, u.x, u.y, m_map,
        [this](int col, int row) { return walkableAt(col, row); });
    return cell.first >= 0 ? cell : u.cell;
}

WarUnit* WarScene::findUnit(int id)
{
    WarUnit* found = nullptr;
    m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
        if (u.id == id)
            found = &u;
    });
    return found;
}

WarUnit* WarScene::unitAt(double x, double y, int team, double radius)
{
    WarUnit* best = nullptr;
    double bestD = radius * radius;
    m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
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

WarUnit* WarScene::nearestEnemy(const WarUnit& u, double maxDist)
{
    WarUnit* best = nullptr;
    double bestD = maxDist;
    m_units.forEach([&](JZSprite& s) {
        WarUnit& o = static_cast<WarUnit&>(s);
        if (&o == &u || o.team == u.team || o.dead || o.hp <= 0)
            return;
        const double dx = o.x - u.x, dy = o.y - u.y;
        const double d = std::sqrt(dx * dx + dy * dy);
        if (d < bestD) { bestD = d; best = &o; }
    });
    return best;
}

int WarScene::unitCount(WarTeam team) const
{
    int n = 0;
    m_units.forEach([&](const JZSprite& s) {
        const WarUnit& u = static_cast<const WarUnit&>(s);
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

void WarScene::castleCenter(const WarCastle& c, double& x, double& y) const
{
    WarCastleRules::center(c, m_map, x, y);
}

void WarScene::setAction(WarUnit& u, const std::string& name)
{
    if (u.action == name)
        return;
    if (u.playAction(name))
        u.action = name;
}

void WarScene::repathTo(WarUnit& u, WarCell goal)
{
    JZTilePathFinder::Options opt;
    opt.rectDiagonal = true;        // H3 大地图是方格 8 向移动
    opt.walkable = [this](int c, int r, int) { return walkableAt(c, r); };
    if (!m_finder)
        return;
    m_finder->setOptions(std::move(opt));
    std::vector<WarCell> path;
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

void WarScene::faceTo(WarUnit& u, double tx)
{
    if (std::abs(tx - u.x) > 1.0)
        u.faceLeft = tx < u.x;
    u.flipX = u.faceLeft;
}

bool WarScene::reachedMoveTarget(const WarUnit& u, WarCell goal) const
{
    // 目标按碰撞体积判到达: 普通格用瓦片 body; 城堡用整个占地;
    // 实心目标向外扩半格, 让单位站在相邻格就算"到了"。
    JZRectF body = m_map.tileBody(goal.first, goal.second);
    if (const WarCastle* c = castleAt(goal))
        body = WarCastleRules::body(*c, m_map);
    if (!walkableAt(goal.first, goal.second)) {
        body = JZRectF(body.x() - kTile * 0.5, body.y() - kTile * 0.5,
                       body.width() + kTile, body.height() + kTile);
    }
    return u.shapeWorld().intersects(JZShape2D::rect(body));
}

WarCell WarScene::cellOfWorld(const WarWorldPoint& p) const
{
    int col = 0, row = 0;
    return m_map.cellAtWorld(p.first, p.second, col, row)
        ? WarCell(col, row) : WarCell(-1, -1);
}

WarWorldPoint WarScene::snapWorldGoal(const WarUnit& u, const WarWorldPoint& goal) const
{
    const WarCell cell = cellOfWorld(goal);
    if (cell.first >= 0 && walkableAt(cell.first, cell.second))
        return goal;

    // 点到不可走区域: 找最近可走格, 再把点击点夹进该格内的可站区域。
    std::vector<WarCell> frontier;
    if (cell.first >= 0)
        frontier.push_back(cell);
    std::vector<bool> seen((size_t)m_cols * m_rows, false);
    if (cell.first >= 0)
        seen[(size_t)cell.second * m_cols + cell.first] = true;

    for (int ring = 0; ring < m_cols + m_rows && !frontier.empty(); ++ring) {
        WarWorldPoint best{-1, -1};
        double bestD = 1e100;
        std::vector<WarCell> next;
        for (const WarCell& cur : frontier) {
            for (const auto& d : kRectNeighbors) {
                const int nc = cur.first + d[0], nr = cur.second + d[1];
                if (!inMap(nc, nr))
                    continue;
                const size_t idx = (size_t)nr * m_cols + nc;
                if (seen[idx])
                    continue;
                seen[idx] = true;
                if (!walkableAt(nc, nr)) {
                    next.push_back(WarCell(nc, nr));
                    continue;
                }
                const JZRectF body = m_map.tileBody(nc, nr);
                const double r = u.hitRadius > 0 ? u.hitRadius : 12.0;
                const double x = std::max(body.x() + r,
                                          std::min(body.right() - r, goal.first));
                const double y = std::max(body.y() + r,
                                          std::min(body.bottom() - r, goal.second));
                if (!canStandTerrain(u, x, y))
                    continue;
                const double dd = dist2(x, y, goal.first, goal.second);
                if (dd < bestD) {
                    bestD = dd;
                    best = WarWorldPoint(x, y);
                }
            }
        }
        if (best.first >= 0)
            return best;
        frontier.swap(next);
    }
    return WarWorldPoint(u.x, u.y);
}

WarCell WarScene::movePathGoal(const WarUnit& u, WarCell goal) const
{
    if (walkableAt(goal.first, goal.second))
        return goal;
    if (const WarCastle* c = castleAt(goal))
        return castleApproach(*c, u);

    // 点到海/矿/障碍: 从点击格向外找最近可走格; 同一圈里选离单位最近的。
    std::vector<WarCell> frontier;
    frontier.push_back(goal);
    std::vector<bool> seen((size_t)m_cols * m_rows, false);
    if (inMap(goal.first, goal.second))
        seen[(size_t)goal.second * m_cols + goal.first] = true;

    for (int ring = 0; ring < m_cols + m_rows && !frontier.empty(); ++ring) {
        WarCell best{-1, -1};
        double bestD = 1e100;
        std::vector<WarCell> next;
        for (const WarCell& cell : frontier) {
            for (const auto& d : kRectNeighbors) {
                const int nc = cell.first + d[0], nr = cell.second + d[1];
                if (!inMap(nc, nr))
                    continue;
                const size_t idx = (size_t)nr * m_cols + nc;
                if (seen[idx])
                    continue;
                seen[idx] = true;
                if (!walkableAt(nc, nr)) {
                    next.push_back(WarCell(nc, nr));
                    continue;
                }
                double x = 0, y = 0;
                m_map.tileCenter(nc, nr, x, y);
                const double dd = dist2(u.x, u.y, x, y);
                if (dd < bestD) {
                    bestD = dd;
                    best = WarCell(nc, nr);
                }
            }
        }
        if (best.first >= 0)
            return best;
        frontier.swap(next);
    }
    return u.cell;
}

bool WarScene::moveToWorld(WarUnit& u, const WarWorldPoint& goal, double dt)
{
    const WarCell cell = cellOfWorld(goal);
    if (cell.first < 0)
        return false;

    // 格子 A* 只负责走到目标格; 到达格内后继续走到精确点击点。
    const WarCell navCell = movePathGoal(u, cell);
    const bool atNavCell = u.pathGoal == navCell && u.pathIndex >= u.path.size();
    if (atNavCell) {
        const double dx = goal.first - u.x, dy = goal.second - u.y;
        if (dx * dx + dy * dy <= 2.0 * 2.0)
            return true;
        stepToward(u, goal.first, goal.second, dt);
        return false;
    }
    if (moveTo(u, navCell, dt))
        return false;
    return u.pathGoal == navCell && u.pathIndex >= u.path.size();
}

bool WarScene::moveTo(WarUnit& u, WarCell goal, double dt)
{
    // 脚下格每帧同步: 走在两格之间时 u.cell 是"身后"那格, 拿它当起点/圆心会倒退。
    int cc = 0, cr = 0;
    if (m_map.cellAtWorld(u.x, u.y, cc, cr))
        u.cell = WarCell(cc, cr);

    const WarCell navGoal = movePathGoal(u, goal);
    const bool goalChanged = u.pathGoal != navGoal;
    const bool hasPath = !goalChanged && u.pathIndex < u.path.size();

    // 还有路就继续走; 只有没路时才按目标碰撞体判"已经到了"。
    if (!hasPath && reachedMoveTarget(u, goal)) {
        u.localPath.clear();
        u.localIndex = 0;
        return true;
    }

    // 局部微路径不挡全局重算: 它只改"怎么走", 不改"去哪"。
    if (goalChanged || u.path.empty() || u.pathIndex >= u.path.size() ||
        u.repathCd <= 0) {
        if (goalChanged) {
            u.localPath.clear();
            u.localIndex = 0;
        }
        repathTo(u, navGoal);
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
    const double step = buffMoveMod(u).apply(WarUnitType::speed(u.kind)) * dt;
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
                    return reachedMoveTarget(u, goal);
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

bool WarScene::inAttackRange(const WarUnit& u, const WarUnit& v) const
{
    // units.csv 的 range 是两个碰撞圆边缘之间的距离。
    const double ur = u.hitRadius > 0 ? u.hitRadius : 12.0;
    const double vr = v.hitRadius > 0 ? v.hitRadius : 12.0;
    const double reach = WarUnitType::range(u.kind) + ur + vr;
    const double dx = v.x - u.x, dy = v.y - u.y;
    return dx * dx + dy * dy <= reach * reach;
}

// 直接朝一个点走 (贴身追击用): 与 moveTo 同一套碰撞/滑动/卡住处理, 但不走格子路径。
void WarScene::stepToward(WarUnit& u, double tx, double ty, double dt)
{
    setAction(u, "move");
    faceTo(u, tx);
    const double dx = tx - u.x, dy = ty - u.y;
    const double d = std::sqrt(dx * dx + dy * dy);
    const double step = buffMoveMod(u).apply(WarUnitType::speed(u.kind)) * dt;

    bool moved = false;
    if (d > 1e-6) {
        // 最后一步只走到目标, 不越过; 否则下一帧会反向拉回, 出现抖动。
        const double walk = std::min(step, d);
        const double nx = u.x + dx / d * walk;
        const double ny = u.y + dy / d * walk;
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

bool WarScene::canStandTerrain(const WarUnit& u, double x, double y) const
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

    const int c0 = std::max(0, std::min(m_cols - 1, (int)std::floor(area.x() / kTile)));
    const int c1 = std::max(0, std::min(m_cols - 1,
                   (int)std::floor((area.x() + area.width()) / kTile)));
    const int r0 = std::max(0, std::min(m_rows - 1, (int)std::floor(area.y() / kTile)));
    const int r1 = std::max(0, std::min(m_rows - 1,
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

bool WarScene::canStand(const WarUnit& u, double x, double y) const
{
    if (!canStandTerrain(u, x, y))
        return false;

    const double r = u.hitRadius > 0 ? u.hitRadius : 12.0;
    const JZShape2D self = JZShape2D::circle(x, y, r);

    bool hitOther = false;
    m_units.forEach([&](const JZSprite& sprite) {
        if (hitOther)
            return;
        const WarUnit& other = static_cast<const WarUnit&>(sprite);
        if (other.id == u.id || other.dead)
            return;
        const double orad = other.hitRadius > 0 ? other.hitRadius : 12.0;
        if (JZShape2D::circle(other.x, other.y, orad).intersects(self))
            hitOther = true;
    });
    return !hitOther;
}

bool WarScene::anyUnitNear(const WarUnit& u, double radius) const
{
    // 只做"附近有没有人"的查询, 不涉及算法, 所以就在场景里直接数 (不分配)
    bool near = false;
    m_units.forEach([&](const JZSprite& sprite) {
        if (near)
            return;
        const WarUnit& other = static_cast<const WarUnit&>(sprite);
        if (other.id == u.id || other.dead || other.hp <= 0)
            return;
        if (dist2(u.x, u.y, other.x, other.y) < radius * radius)
            near = true;
    });
    return near;
}

void WarScene::collectBlockers(const WarUnit& u,
                               std::vector<UnitLocalPath::Blocker>& out) const
{
    out.clear();
    m_units.forEach([&](const JZSprite& sprite) {
        const WarUnit& other = static_cast<const WarUnit&>(sprite);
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
void WarScene::makeLocalInput(const WarUnit& u, UnitLocalPath::Input& in)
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

bool WarScene::planLocal(WarUnit& u)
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
bool WarScene::randomWalk(WarUnit& u)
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

WarCell WarScene::approachCellFor(const WarUnit& u, const WarUnit& target) const
{
    const double ur = u.hitRadius > 0 ? u.hitRadius : 12.0;
    const double tr = target.hitRadius > 0 ? target.hitRadius : 12.0;
    const double range = WarUnitType::range(u.kind) + ur + tr;
    WarCell best{-1, -1};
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

void WarScene::attackUnit(WarUnit& u, WarUnit& v)
{
    if (u.isHero)                // 英雄不能攻击
        return;
    u.blocked = false;
    u.stuckTimer = 0;
    u.localPath.clear();
    u.localIndex = 0;
    if (u.atkCd <= 0) {
        // 低落: 攻击时有 -morale*10% 概率丢掉这一轮, 短暂无法行动。
        if (u.morale < 0) {
            m_rngState = m_rngState * 1664525u + 1013904223u;
            const double roll = (double)(m_rngState >> 8) / (double)(1u << 24);
            if (roll < std::min(0.3, 0.1 * (-u.morale))) {
                u.moraleStun = 0.8;
                u.atkCd = 0.9;
                setAction(u, "idle");
                return;
            }
        }
        ++m_swings;
        m_stats.recordSwing((int)u.team, (int)u.kind);
        if (getenv("WAR_TRACE") && m_swings % 10 == 1)
            std::printf("[war] swing#%d %s#%d(%s) -> #%d(%s) dist=%.0f\n",
                        m_swings, WarUnitType::teamName(u.team), u.id, WarUnitType::name(u.kind),
                        v.id, WarUnitType::name(v.kind),
                        std::sqrt(dist2(u.x, u.y, v.x, v.y)));
        u.targetId = v.id;
        u.targetCastle = -1;
        u.swingTargetId = v.id;   // hit 帧兜底, 命令切换也不丢这一击
        u.swingCastle = -1;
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

bool WarScene::nearCastle(const WarUnit& u, const WarCastle& c) const
{
    return WarCastleRules::near(c, u.x, u.y);
}

void WarScene::attackCastle(WarUnit& u, int castleIndex)
{
    if (u.isHero)                // 英雄不能攻击
        return;
    u.blocked = false;
    u.stuckTimer = 0;
    u.localPath.clear();
    u.localIndex = 0;
    WarCastle& c = m_castles[castleIndex];
    double ex = 0, ey = 0, n = 0;
    for (const WarCell& cell : c.cells) {
        double x = 0, y = 0;
        m_map.tileCenter(cell.first, cell.second, x, y);
        ex += x; ey += y; ++n;
    }
    if (n > 0)
        faceTo(u, ex / n);
    if (u.atkCd <= 0) {
        u.targetCastle = castleIndex;
        u.targetId = -1;
        u.swingCastle = castleIndex;
        u.swingTargetId = -1;
        u.action.clear();
        setAction(u, "attack");
        u.atkCd = 1.1;
    } else if (u.action != "attack" || !u.isAnimPlaying()) {
        setAction(u, "idle");
    }
}

void WarScene::orderMove(WarUnit& u, WarCell goal)
{
    WarUnitBehavior::orderMove(u, goal);   // 主动指令 = 解除站桩
}

void WarScene::orderAttackMove(WarUnit& u, WarCell goal)
{
    WarUnitBehavior::orderAttackMove(u, goal);
}

void WarScene::orderMoveWorld(WarUnit& u, const WarWorldPoint& goal, WarCell semanticGoal)
{
    WarUnitBehavior::orderMoveWorld(u, goal, semanticGoal);
}

void WarScene::orderAttackMoveWorld(WarUnit& u, const WarWorldPoint& goal, WarCell semanticGoal)
{
    WarUnitBehavior::orderAttackMoveWorld(u, goal, semanticGoal);
}

void WarScene::orderAttackUnit(WarUnit& u, int targetId)
{
    WarUnitBehavior::orderAttackUnit(u, targetId);
}

void WarScene::orderPatrol(WarUnit& u, const std::vector<WarCell>& points)
{
    WarUnitBehavior::orderPatrol(u, points);
}

void WarScene::orderPatrolWorld(WarUnit& u, const std::vector<WarWorldPoint>& points)
{
    std::vector<WarCell> cells;
    cells.reserve(points.size());
    for (const WarWorldPoint& p : points)
        cells.push_back(cellOfWorld(p));
    WarUnitBehavior::orderPatrolWorld(u, points, cells);
}

void WarScene::orderFollow(WarUnit& u, int targetId)
{
    WarUnitBehavior::orderFollow(u, targetId);
}

void WarScene::orderGather(WarUnit& u, int mineIndex)
{
    if (mineIndex < 0 || mineIndex >= (int)m_mines.size())
        return;
    WarUnitBehavior::orderGather(u, mineIndex, m_mines[mineIndex].cell);
}

void WarScene::orderGuard(WarUnit& u)
{
    u.guardCell = u.cell;
    u.guardWorld = WarWorldPoint(u.x, u.y);
    u.hasGuardWorld = true;
    WarUnitBehavior::orderGuard(u);
}

void WarScene::orderHold(WarUnit& u)
{
    WarUnitBehavior::orderHold(u);
}

WarScene::PointCommand WarScene::heldPointCommand() const
{
    if (isKeyDown(JZKey::Key_A))
        return PointCommand::AttackMove;
    if (isKeyDown(JZKey::Key_M))
        return PointCommand::Move;
    if (isKeyDown(JZKey::Key_P))
        return PointCommand::Patrol;
    return PointCommand::None;
}

void WarScene::orderAtWorldPoint(const JZPoint& world, PointCommand cmd)
{
    const WarWorldPoint click(world.x(), world.y());
    for (WarUnit* u : selectedUnits()) {
        const WarWorldPoint dest = snapWorldGoal(*u, click);
        if (cmd == PointCommand::Patrol) {
            WarPatrolCommand c;
            c.source = WarCommandSource::Player;
            c.units.push_back(u->id);
            c.points.push_back(WarWorldPoint(u->x, u->y));
            c.points.push_back(dest);
            executeCommand(c);
        } else if (cmd == PointCommand::AttackMove) {
            WarAttackMoveCommand c;
            c.source = WarCommandSource::Player;
            c.units.push_back(u->id);
            c.hasPoint = true;
            c.point = dest;
            executeCommand(c);
        } else {
            WarMoveCommand c;
            c.source = WarCommandSource::Player;
            c.units.push_back(u->id);
            c.hasPoint = true;
            c.point = dest;
            executeCommand(c);
        }
    }
}

WarWorldPoint WarScene::cellToWorld(WarCell cell) const
{
    const double tile = (double)WarCastleRules::tileSize();
    return WarWorldPoint(cell.first * tile, cell.second * tile);
}

bool WarScene::executeCommand(const WarCommand& cmd, std::string* error)
{
    if (error)
        error->clear();
    auto fail = [error](const std::string& msg) {
        if (error)
            *error = msg;
        return false;
    };

    std::string why;
    if (!cmd.validate(why))
        return fail(why);

    // 玩家单位命令 = 退出托管; 来源由 WarCommandSource 携带, 不靠调用点记忆。
    if (cmd.source == WarCommandSource::Player &&
        dynamic_cast<const WarUnitOrderCommand*>(&cmd))
        setAutoPilot(false);

    auto eachUnit = [&](const WarUnitOrderCommand& c,
                        const std::function<void(WarUnit&)>& fn) {
        bool ok = true;
        for (int id : c.units) {
            WarUnit* u = findUnit(id);
            if (!u || u->dead) {
                if (error)
                    *error = "invalid or dead unit id: " + std::to_string(id);
                ok = false;
                continue;
            }
            fn(*u);
        }
        return ok;
    };

    if (const WarGuardCommand* c = dynamic_cast<const WarGuardCommand*>(&cmd))
        return eachUnit(*c, [&](WarUnit& u) { orderGuard(u); });

    if (const WarHoldCommand* c = dynamic_cast<const WarHoldCommand*>(&cmd))
        return eachUnit(*c, [&](WarUnit& u) { orderHold(u); });

    if (const WarMoveCommand* c = dynamic_cast<const WarMoveCommand*>(&cmd))
        return eachUnit(*c, [&](WarUnit& u) {
            orderMoveWorld(u, c->point, cellOfWorld(c->point));
        });

    if (const WarAttackMoveCommand* c = dynamic_cast<const WarAttackMoveCommand*>(&cmd))
        return eachUnit(*c, [&](WarUnit& u) {
            orderAttackMoveWorld(u, c->point, cellOfWorld(c->point));
        });

    if (const WarPatrolCommand* c = dynamic_cast<const WarPatrolCommand*>(&cmd))
        return eachUnit(*c, [&](WarUnit& u) { orderPatrolWorld(u, c->points); });

    if (const WarAttackUnitCommand* c = dynamic_cast<const WarAttackUnitCommand*>(&cmd)) {
        const WarUnit* target = findUnit(c->targetId);
        if (!target || target->dead)
            return fail("attack_unit: invalid target id");
        return eachUnit(*c, [&](WarUnit& u) { orderAttackUnit(u, c->targetId); });
    }

    if (const WarAttackCastleCommand* c = dynamic_cast<const WarAttackCastleCommand*>(&cmd)) {
        if (c->castle < 0 || c->castle >= (int)m_castles.size() ||
            m_castles[c->castle].cells.empty())
            return fail("attack_castle: invalid castle index");
        double cx = 0, cy = 0;
        castleCenter(m_castles[c->castle], cx, cy);
        const WarCell goal = m_castles[c->castle].cells.front();
        return eachUnit(*c, [&](WarUnit& u) {
            orderAttackMoveWorld(u, snapWorldGoal(u, WarWorldPoint(cx, cy)), goal);
        });
    }

    if (const WarFollowCommand* c = dynamic_cast<const WarFollowCommand*>(&cmd)) {
        const WarUnit* target = findUnit(c->targetId);
        if (!target || target->dead)
            return fail("follow: invalid target id");
        return eachUnit(*c, [&](WarUnit& u) { orderFollow(u, c->targetId); });
    }

    if (const WarGatherCommand* c = dynamic_cast<const WarGatherCommand*>(&cmd)) {
        if (c->mine < 0 || c->mine >= (int)m_mines.size())
            return fail("gather: invalid mine index");
        return eachUnit(*c, [&](WarUnit& u) { orderGather(u, c->mine); });
    }

    if (const WarRecruitCommand* c = dynamic_cast<const WarRecruitCommand*>(&cmd)) {
        if (!recruit(c->team, c->kind))
            return fail("recruit failed (gold / cap / finished)");
        return true;
    }

    if (const WarBuildCommand* c = dynamic_cast<const WarBuildCommand*>(&cmd)) {
        if (!buildUnitBuilding(c->team, c->kind))
            return fail("build failed");
        return true;
    }

    if (const WarMergeCommand* c = dynamic_cast<const WarMergeCommand*>(&cmd)) {
        if (!mergeStacks(c->targetId, c->sourceId))
            return fail("merge failed");
        return true;
    }

    if (const WarSplitCommand* c = dynamic_cast<const WarSplitCommand*>(&cmd)) {
        bool ok = true;
        const bool found = eachUnit(*c, [&](WarUnit& u) {
            if (!splitStack(u.id))
                ok = false;
        });
        if (!ok && error)
            *error = "split failed";
        return found && ok;
    }

    if (const WarAutoPilotCommand* c = dynamic_cast<const WarAutoPilotCommand*>(&cmd)) {
        setAutoPilot(c->on);
        return true;
    }

    return fail(std::string("unknown command type: ") + cmd.typeName());
}

// ============================================================================
// 电脑方 AI: 每个红方单位一棵行为树 (JZBehaviorTree)。
// 节点里带 Running 位置记忆, 所以**不能跨单位共享同一个实例**; 结构统一由
// attachAi 搭, 差异靠参数/黑板。树只负责"现在该干什么"(下发 order),
// 怎么走/怎么打仍由 updateUnits 执行 —— 决策与执行分离。
// ============================================================================
const WarScene::Mine* WarScene::aiNearestFreeMine(const WarUnit& u,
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

WarCell WarScene::aiMineApproach(const Mine& m, const WarUnit& u) const
{
    // 占矿判定是"相邻 8 格", 找一个离自己最近的可走相邻格
    WarCell best{-1, -1};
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

void WarScene::attachAi(WarUnit& u)
{
    u.ai = WarUnitAi(this).attach(u);
}

void WarScene::attachOrders(WarUnit& u)
{
    u.orders = WarUnitAi(this).attachOrders(u);
}

void WarScene::onUnitEvent(int id, const std::string& event)
{
    if (event != "hit")
        return;
    WarUnit* attacker = findUnit(id);
    if (!attacker)
        return;

    // 统计: 近战伤害只在动画的 hit 帧结算, 而结算要求 targetId 还挂着 ——
    // 这条日志用来确认"hit 帧到了但目标已经丢了"是不是"不会打人"的原因。
    ++m_hitTotal;
    m_stats.recordHit((int)attacker->team, (int)attacker->kind);
    if (attacker->kind != WarUnitKind::Archer)
        ++m_meleeHits;

    // hit 帧: 统一走 OnHit 触发器, 效果链决定"直接伤害 / 发射箭矢 / AOE / 特效"。
    // targetId 可能被上次 hit 清掉或目标死亡 → chaseId 兜底。
    int victimId = attacker->targetId;
    if (victimId < 0)
        victimId = attacker->swingTargetId;
    if (victimId < 0 && attacker->order == WarOrder::AttackUnit)
        victimId = attacker->chaseId;
    WarUnit* victim = victimId >= 0 ? findUnit(victimId) : nullptr;
    if (victim && victim->dead)
        victim = nullptr;

    // 英雄承伤在 damageHero() 里按附近最高防御重算, 这里只给裸伤害。
    const double baseDamage = victim && victim->isHero
        ? WarUnitBehavior::baseDamageRaw(*attacker, m_rngState)
        : WarUnitBehavior::baseDamage(*attacker, victim, m_rngState);

    WarEffectContext ctx;
    ctx.target = victim;
    ctx.value = baseDamage;
    ctx.x = victim ? victim->x : attacker->x;
    ctx.y = victim ? victim->y : attacker->y;
    fireTriggers(*attacker, WarTrigger::OnHit, ctx);
    consumeHitBuffs(*attacker);   // 冲锋等一次性 Buff 命中后移除
    if (attacker->morale > 0)
        attacker->atkCd = 0;      // 高士气: 命中后立即结束攻击冷却

    if (!victim && attacker->targetId < 0) {
        ++m_hitOrphan;            // 目标确实没了 → 这一击落空, 属正常
        m_stats.recordOrphanHit();
    }

    // 攻城: 城堡不是 WarUnit, 不进技能效果链, 单独结算 (仍吃星级/Buff 加成)。
    const int castleTarget = attacker->targetCastle >= 0
        ? attacker->targetCastle : attacker->swingCastle;
    if (castleTarget >= 0 && castleTarget < (int)m_castles.size())
        damageCastle(castleTarget, baseDamage, attacker->team);
    if (getenv("WAR_TRACE") && m_hitTotal % 40 == 0) {
        std::printf("[war] hit 累计 %d (近战 %d, 落空 %d)\n",
                    m_hitTotal, m_meleeHits, m_hitOrphan);
        std::fflush(stdout);
    }
    attacker->targetId = -1;
    attacker->targetCastle = -1;
    attacker->swingTargetId = -1;
    attacker->swingCastle = -1;
}

// ---- 成长 / 技能 / Buff ----
void WarScene::addXp(WarUnit& u, double amount)
{
    if (u.dead || amount <= 0)
        return;
    u.xp += amount;
    const int newStar = WarSkills::instance().starForXp(u.xp);
    if (newStar > u.star) {
        u.star = newStar;
        // 星级暂不参与数值计算, 只保留等级展示。
        effectBurst("starup", u.x, u.y - 20);
        std::printf("[war] %s#%d star up -> %d (xp %.0f)\n",
                    WarUnitType::teamName(u.team), u.id, u.star, u.xp);
        std::fflush(stdout);
    }
}

void WarScene::damageUnit(WarUnit& victim, double amount, WarUnit* attacker,
                          const std::string& effect, bool applyArmor)
{
    if (victim.dead || victim.count <= 0 || amount <= 0)
        return;
    if (victim.isHero) {
        damageHero(victim, amount, attacker, effect);
        return;
    }
    // 防御术: 每级减伤 5%, 直接作用在英雄光环覆盖到的兵种栈上。
    if (applyArmor)
        amount *= std::max(0.25, 1.0 - 0.05 * std::min(3, std::max(0, victim.auraArmorer)));
    // 栈伤害: 先填当前生物的缺口, 溢出部分折算成整只死亡。
    const double hpPer = victim.maxHp > 0 ? victim.maxHp : WarUnitType::hp(victim.kind);
    const double total = victim.hp + amount;
    const int killed = (int)std::floor(total / hpPer);
    victim.hp = total - (double)killed * hpPer;
    victim.count -= killed;
    if (victim.count > 0 && victim.hp <= 0)
        victim.hp = hpPer;              // 下一只满血接上
    m_combatUntil = m_elapsed + kCombatTail;
    playHitSound(victim);
    if (attacker && !attacker->dead) {
        m_stats.recordDamage((int)attacker->team, (int)attacker->kind, effect, amount);
        // 命中给攻击者一点经验, 击杀给更多 (见 stars.csv 阈值)。
        addXp(*attacker, 3.0);
        if (victim.count <= 0) {
            victim.count = 0;
            victim.hp = 0;
            addXp(*attacker, 25.0);
            m_stats.recordKill((int)attacker->team, (int)attacker->kind);
            if (m_envServer) {
                if (attacker->team == WarTeam::Blue)
                    ++m_envKills;
                if (victim.team == WarTeam::Blue)
                    ++m_envDeaths;
            }
        }
    }
}

void WarScene::healUnit(WarUnit& u, double amount)
{
    if (u.dead || u.count <= 0 || amount <= 0)
        return;
    const double hpPer = u.maxHp > 0 ? u.maxHp : WarUnitType::hp(u.kind);
    const double cap = WarUnitBehavior::maxTotalHp(u) - WarUnitBehavior::totalHp(u);
    const double gain = std::min(amount, std::max(0.0, cap));
    double cur = u.hp + gain;
    while (cur > hpPer && u.count < u.startCount) {
        cur -= hpPer;
        ++u.count;
    }
    u.hp = std::min(cur, hpPer);
}

void WarScene::updateHeroAuras()
{
    m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
        u.auraAttack = u.auraDefense = 0;
        u.auraOffense = u.auraArmorer = u.auraArchery = 0;
    });
    const double tile = (double)WarCastleRules::tileSize();
    m_units.forEach([&](JZSprite& s) {
        WarUnit& hero = static_cast<WarUnit&>(s);
        if (!hero.isHero || hero.dead || !hero.heroDef)
            return;
        const double r2 = hero.heroDef->auraRadius * tile;
        const double rr = r2 * r2;
        m_units.forEach([&](JZSprite& other) {
            WarUnit& u = static_cast<WarUnit&>(other);
            if (u.dead || u.team != hero.team)
                return;
            if (!u.isHero && dist2(hero.x, hero.y, u.x, u.y) > rr)
                return;
            u.auraAttack += hero.heroDef->attack;
            u.auraDefense += hero.heroDef->defense;
            u.auraOffense = std::max(u.auraOffense, hero.heroDef->offense);
            u.auraArmorer = std::max(u.auraArmorer, hero.heroDef->armorer);
            u.auraArchery = std::max(u.auraArchery, hero.heroDef->archery);
        });
    });
}

void WarScene::damageHero(WarUnit& hero, double amount, WarUnit* attacker,
                          const std::string& effect)
{
    if (hero.dead || !hero.heroDef || amount <= 0)
        return;
    const double tile = (double)WarCastleRules::tileSize();
    const double rr = hero.heroDef->auraRadius * tile;
    std::vector<WarUnit*> guards;
    int bestDefense = 0;
    m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
        if (u.dead || u.isHero || u.team != hero.team || u.count <= 0)
            return;
        if (dist2(hero.x, hero.y, u.x, u.y) > rr * rr)
            return;
        guards.push_back(&u);
        bestDefense = std::max(bestDefense, WarUnitBehavior::effectiveDefense(u));
    });
    if (guards.empty()) {
        hero.dead = true;
        hero.action.clear();
        setAction(hero, "die");
        std::printf("[war] hero %d (%s) down: no guards\n", hero.id,
                    WarUnitType::teamName(hero.team));
        std::fflush(stdout);
        return;
    }
    const int attack = attacker ? WarUnitBehavior::effectiveAttack(*attacker) : 0;
    double dmg = amount * WarUnitBehavior::attackDefenseMultValues(attack, bestDefense);
    dmg *= std::max(0.25, 1.0 - 0.05 * std::min(3, hero.heroDef->armorer));
    const double share = dmg / (double)guards.size();
    for (WarUnit* u : guards)
        damageUnit(*u, share, attacker, effect, false);   // 防御术已在英雄层结算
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
            WarUnit& other = static_cast<WarUnit&>(s);
            if (other.dead || other.team == ctx.source->team || &other == ctx.target)
                return;
            if (dist2(other.x, other.y, ctx.x, ctx.y) <= r2)
                damageUnit(other, ctx.value * fx.p2, ctx.source, fx.id);
        });
        break;
    }
    case WarEffectType::Heal: {
        // HoT: target 空时回退到 source (自己治疗自己)
        WarUnit* who = ctx.target ? ctx.target : ctx.source;
        if (who && !who->dead) {
            const double before = WarUnitBehavior::totalHp(*who);
            healUnit(*who, fx.p1);
            const double healed = WarUnitBehavior::totalHp(*who) - before;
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
            WarUnit& friend_ = static_cast<WarUnit&>(s);
            if (friend_.dead || friend_.team != ctx.source->team ||
                WarUnitBehavior::totalHp(friend_) >= WarUnitBehavior::maxTotalHp(friend_))
                return;
            if (dist2(ctx.source->x, ctx.source->y, friend_.x, friend_.y) <= r2) {
                const double before = WarUnitBehavior::totalHp(friend_);
                healUnit(friend_, fx.p2);
                const double healed = WarUnitBehavior::totalHp(friend_) - before;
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

void WarScene::fireTriggers(WarUnit& u, WarTrigger trigger, WarEffectContext& ctx)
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

WarStatMod WarScene::buffDamageMod(const WarUnit& u) const
{
    return WarUnitBehavior::damageMod(u);
}

WarStatMod WarScene::buffMoveMod(const WarUnit& u) const
{
    return WarUnitBehavior::moveMod(u);
}

void WarScene::applyBuff(WarUnit& u, const WarBuffDef& def, int applierId)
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

void WarScene::tickBuff(WarUnit& u, WarBuffInstance& b, double dt)
{
    if (!b.def || b.timeLeft <= 0 || b.def->tickInterval <= 0)
        return;
    b.tickLeft -= dt;
    if (b.tickLeft > 0) return;
    b.tickLeft += b.def->tickInterval;

    // DOT 伤害归属施加者; 施法者已死/无效时归宿主自己。
    WarUnit* applier = b.applierId >= 0 ? findUnit(b.applierId) : nullptr;
    if (!applier || applier->dead) applier = &u;

    WarEffectContext ctx;
    ctx.source = applier;
    ctx.target = &u;
    ctx.x = u.x; ctx.y = u.y;
    for (const WarSkillEffectDef* fx : b.def->onTick)
        if (fx) executeEffect(*fx, ctx);
}

void WarScene::consumeHitBuffs(WarUnit& u)
{
    for (size_t i = 0; i < u.buffs.size(); ) {
        const WarBuffDef* def = u.buffs[i].def;
        if (def && def->consumeOnHit) { u.buffs.erase(u.buffs.begin() + i); continue; }
        ++i;
    }
}

void WarScene::finishBattle(WarTeam winner, const char* reason)
{
    if (m_finished)
        return;
    m_finished = true;
    m_winner = winner;
    std::printf("[war] VICTORY %s (%s) elapsed=%.2f\n",
                WarUnitType::teamName(winner), reason, m_elapsed);
    m_stats.finish((int)winner, m_elapsed);
    const char* detailEnv = getenv("WAR_STATS_DETAIL");
    m_stats.report(stdout, detailEnv && detailEnv[0] == '0' ? 0 : 1);
    // WAR_STATS_FILE=path 导出 JSON, 便于批量跑参数后脚本对比。
    if (const char* path = getenv("WAR_STATS_FILE")) {
        if (!m_stats.writeJson(path))
            std::printf("[war] WARN: cannot write stats to %s\n", path);
    }
    std::fflush(stdout);
}

void WarScene::damageCastle(int index, double amount, WarTeam byTeam)
{
    // 胜负已定: 飞行中的箭矢/多个单位的命中帧还会到达, 别再结算 (否则 VICTORY 刷屏)。
    if (m_finished)
        return;
    if (index < 0 || index >= (int)m_castles.size())
        return;
    WarCastle& c = m_castles[index];
    if (c.team == byTeam)
        return;
    // overkill 不计入 RL 奖励: 一击 500 而城只剩 10 时, 真实伤害是 10 而非 500。
    const WarCastleRules::DamageResult result = WarCastleRules::applyDamage(c, amount, byTeam);
    const int dealt = result.dealt;
    if (m_envServer) {
        if (byTeam == WarTeam::Blue)
            m_envDamageEnemyCastle += dealt;
        else
            m_envDamageOwnCastle += dealt;
    }
    double cx = 0, cy = 0;
    castleCenter(c, cx, cy);
    burstAt(cx, cy, 5, miniParticleArt().gray, 5, -15);
    m_combatUntil = m_elapsed + kCombatTail;
    m_stats.recordCastleDamage((int)byTeam, dealt);
    if (!result.destroyed)
        return;

    burstAt(cx, cy, 18, miniParticleArt().orange, 7, -20);
    if (m_victory.type != WarMapVictoryConfig::Type::DestroyBuilding)
        return;
    const int target = m_victory.building >= 0 && m_victory.building < (int)m_castles.size()
        ? m_victory.building : (int)m_castles.size() - 1;
    if (index == target)
        finishBattle(m_victory.team, "destroy_building");
}

void WarScene::spawnArrows(WarUnit& u, int shots, double spread, double scale, double baseDamage)
{
    double tx = 0, ty = 0;
    if (u.targetId >= 0) {
        WarUnit* v = findUnit(u.targetId);
        if (!v || v->dead || v->team == u.team)
            return;
        tx = v->x;
        ty = v->y;
    } else if (u.targetCastle >= 0 && u.targetCastle < (int)m_castles.size()) {
        const WarCastle& c = m_castles[u.targetCastle];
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

        WarArrow& a = m_arrows.create<WarArrow>();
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
        WarArrow& a = static_cast<WarArrow&>(sprite);
        if (a.dead)
            return;

        // 只在目标仍处于追踪范围内时修正瞄准点; 超出后 p2 冻结, 沿当前轨迹飞完。
        if (a.targetId >= 0 && a.progress < 1.0) {
            WarUnit* v = findUnit(a.targetId);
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
    m_arrows.removeIf([](JZSprite& s) { return static_cast<WarArrow&>(s).dead; });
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

void WarScene::resolveArrowHit(WarArrow& a)
{
    WarUnit* owner = findUnit(a.ownerId);
    if (a.targetId >= 0) {
        WarUnit* v = findUnit(a.targetId);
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
        WarUnit& v = static_cast<WarUnit&>(s);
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
const double kDoubleClickPixels = 10.0;
const double kDragThreshold = 6.0;
const double kSelectClickRadius = 40.0;
const double kDoubleClickKindRadius = 5.0 * 64.0;
const char* const kRecruitKeys = "ZXCVB";
} // namespace

void WarScene::setSelection(const std::vector<int>& ids, int primary)
{
    m_selectedIds.clear();
    for (int id : ids) {
        WarUnit* u = findUnit(id);
        if (!u || u->dead || u->team != WarTeam::Blue)
            continue;
        if (std::find(m_selectedIds.begin(), m_selectedIds.end(), id) == m_selectedIds.end())
            m_selectedIds.push_back(id);
    }
    m_selectedId = primary;
    WarUnit* p = findUnit(m_selectedId);
    if (!p || p->dead || p->team != WarTeam::Blue) {
        m_selectedId = m_selectedIds.empty() ? -1 : m_selectedIds.front();
    }
}

bool WarScene::isSelected(int id) const
{
    return std::find(m_selectedIds.begin(), m_selectedIds.end(), id) != m_selectedIds.end();
}

std::vector<WarUnit*> WarScene::selectedUnits()
{
    std::vector<WarUnit*> out;
    for (int id : m_selectedIds) {
        WarUnit* u = findUnit(id);
        if (u && !u->dead && u->team == WarTeam::Blue)
            out.push_back(u);
    }
    return out;
}

void WarScene::playSelectEffect(const WarUnit& u)
{
    // 选中反馈: 蓝色/Yellow 小爆点, 不改变玩法状态。
    burstAt(u.x, u.y - 6, 7, miniParticleArt().cyan, 10, 0);
    burstAt(u.x, u.y - 6, 4, miniParticleArt().yellow, 7, 0);
}

void WarScene::selectUnit(WarUnit* u, bool additive)
{
    if (!u || u->dead || u->team != WarTeam::Blue)
        return;
    if (!additive) {
        setSelection({u->id}, u->id);
        playSelectSound();
        playSelectEffect(*u);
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
        playSelectEffect(*u);
    }
    playSelectSound();
}

void WarScene::selectSameKindNear(WarUnit* u)
{
    if (!u || u->dead || u->team != WarTeam::Blue)
        return;
    std::vector<int> ids;
    m_units.forEach([&](JZSprite& s) {
        WarUnit& other = static_cast<WarUnit&>(s);
        if (other.dead || other.team != WarTeam::Blue || other.kind != u->kind)
            return;
        if (dist2(other.x, other.y, u->x, u->y) <= kDoubleClickKindRadius * kDoubleClickKindRadius)
            ids.push_back(other.id);
    });
    setSelection(ids, u->id);
    std::printf("[war] selected %zu %s\n", ids.size(), WarUnitType::name(u->kind));
    std::fflush(stdout);
    playSelectSound();
    playSelectEffect(*u);
}

void WarScene::selectInRect(const JZRectF& rect, bool additive)
{
    std::vector<int> ids = additive ? m_selectedIds : std::vector<int>();
    m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
        if (u.dead || u.team != WarTeam::Blue)
            return;
        if (u.x < rect.x() || u.x > rect.x() + rect.width() ||
            u.y < rect.y() || u.y > rect.y() + rect.height())
            return;
        if (std::find(ids.begin(), ids.end(), u.id) == ids.end())
            ids.push_back(u.id);
    });
    setSelection(ids);
    playSelectSound();
    // 框选人数多时只给前几个单位放反馈, 避免粒子数爆炸。
    int effects = 0;
    for (int id : m_selectedIds) {
        if (effects++ >= 6)
            break;
        if (WarUnit* u = findUnit(id))
            playSelectEffect(*u);
    }
}

bool WarScene::validControlGroup(const std::vector<int>& ids) const
{
    if (ids.size() > 8)
        return false;
    int heroes = 0;
    for (int id : ids) {
        const WarUnit* u = const_cast<WarScene*>(this)->findUnit(id);
        if (u && u->isHero)
            ++heroes;
    }
    return heroes <= 1;
}

void WarScene::assignControlGroup(int index)
{
    if (index < 0 || index >= (int)m_controlGroups.size())
        return;
    const auto units = selectedUnits();
    std::vector<int> ids;
    for (WarUnit* u : units)
        ids.push_back(u->id);
    if (!validControlGroup(ids)) {
        std::printf("[war] group %d rejected: max 8 units / 1 hero\n", index + 1);
        std::fflush(stdout);
        return;
    }
    m_controlGroups[index] = std::move(ids);
    std::printf("[war] group %d = %zu units\n", index + 1, m_controlGroups[index].size());
    std::fflush(stdout);
}

void WarScene::selectControlGroup(int index)
{
    if (index < 0 || index >= (int)m_controlGroups.size())
        return;
    setSelection(m_controlGroups[index]);
    if (!m_selectedIds.empty()) {
        playSelectSound();
        if (WarUnit* u = findUnit(m_selectedId))
            playSelectEffect(*u);
    }
}

void WarScene::focusSelection()
{
    const auto units = selectedUnits();
    if (units.empty())
        return;
    double x = 0, y = 0;
    for (WarUnit* u : units) {
        x += u->x;
        y += u->y;
    }
    x /= (double)units.size();
    y /= (double)units.size();
    camera().setPosition(x, y);
}

void WarScene::onUnitFinished(int id, const std::string& action)
{
    if (action != "die")
        return;
    WarUnit* u = findUnit(id);
    if (!u)
        return;
    burstAt(u->x, u->y, 12, u->team == WarTeam::Blue
            ? miniParticleArt().cyan : miniParticleArt().red, 6, 10);
    u->remove = true;      // 下一帧 removeIf 会真的把精灵删掉
    std::printf("[war] unit %d removed\n", id);
    std::fflush(stdout);
}

WarUnit* WarScene::spawnUnitAt(WarTeam team, WarUnitKind kind, WarCell cell,
                               const WarWorldPoint* exact, int forcedId)
{
    if (!inMap(cell.first, cell.second) || !walkableAt(cell.first, cell.second))
        return nullptr;
    WarUnit& u = m_units.create<WarUnit>();
    u.id = forcedId >= 0 ? forcedId : m_nextId++;
    if (u.id >= m_nextId)
        m_nextId = u.id + 1;
    u.team = team;
    u.kind = kind;
    u.cell = cell;
    u.guardCell = cell;
    u.order = WarOrder::Guard;
    if (exact) {
        u.x = exact->first;
        u.y = exact->second;
    } else {
        m_map.tileCenter(cell.first, cell.second, u.x, u.y);
    }
    u.guardWorld = WarWorldPoint(u.x, u.y);
    u.hasGuardWorld = true;
    // 组合式技能与初始生命: 由单位行为模块按兵种表实例化。
    WarUnitBehavior::applyKind(u, kind);
    // 显示尺寸取该动画文件统一的 sourceSize; 各帧 sourceColorRect 保留相对位移。
    const JZAnimFrame& idle_frame =
        m_unitActions[(int)team][WarUnitType::index(kind)]->find("idle")->clip->frames[0];
    u.width = idle_frame.sourceW * 0.5;
    u.height = idle_frame.sourceH * 0.5;
    u.faceLeft = (team == WarTeam::Red);   // 红方在右上, 初始朝左
    u.flipX = u.faceLeft;
    u.z = 1;
    u.setActionSet(m_unitActions[(int)team][WarUnitType::index(kind)]);
    const int id = u.id;
    u.setActionEventCallback([this, id](const std::string& ev, int) {
        onUnitEvent(id, ev);
    });
    u.setActionFinishedCallback([this, id](const std::string& action) {
        onUnitFinished(id, action);
    });
    attachOrders(u);          // 所有单位都挂命令执行树
    const WarPlayer* owner = playerForTeam(team);
    if ((owner && !owner->human) || (m_autoPilot && team == WarTeam::Blue))
        attachAi(u);          // AI player / 托管中的蓝方: 再挂一棵决策树
    setAction(u, "idle");
    return &u;
}

void WarScene::setAutoPilot(bool on)
{
    if (m_autoPilot == on)
        return;
    m_autoPilot = on;
    m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
        if (u.team != WarTeam::Blue || u.dead)
            return;
        if (on) {
            attachAi(u);
            return;
        }
        // 交还控制: 只撤掉电脑方决策树; 当前 order/目标/路径都保留,
        // 后续由命令执行树按原逻辑继续跑, 不在场景里强行改成 Guard。
        u.ai.reset();
    });
    if (on) {
        m_selectedId = -1;
        m_selectedIds.clear();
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

bool WarScene::mergeStacks(int targetId, int sourceId)
{
    WarUnit* target = findUnit(targetId);
    WarUnit* source = findUnit(sourceId);
    if (!target || !source || target == source || target->dead || source->dead)
        return false;
    if (target->isHero || source->isHero || target->team != source->team ||
        target->kind != source->kind || source->count <= 0)
        return false;
    target->count += source->count;
    target->startCount += source->count;
    source->count = 0;
    source->hp = 0;
    source->remove = true;
    return true;
}

bool WarScene::splitStack(int unitId)
{
    WarUnit* u = findUnit(unitId);
    if (!u || u->dead || u->isHero || u->count < 2)
        return false;
    for (const auto& d : kRectNeighbors) {
        const WarCell cell(u->cell.first + d[0], u->cell.second + d[1]);
        WarUnit* other = spawnUnitAt(u->team, u->kind, cell);
        if (!other)
            continue;
        const int half = u->count / 2;
        u->count -= half;
        u->startCount = std::max(1, u->count);
        other->count = other->startCount = half;
        other->hp = other->maxHp;
        other->order = u->order;
        return true;
    }
    return false;
}

bool WarScene::buildUnitBuilding(WarTeam team, WarUnitKind kind)
{
    WarPlayer* player = playerForTeam(team);
    const int idx = (int)team;
    if (!player || idx < 0 || idx >= (int)m_castles.size() || m_castles[idx].cells.empty())
        return false;
    if (kind == WarUnitKind::Hero || kind == WarUnitKind::Count ||
        WarCastleRules::hasUnitBuilding(m_castles[idx], kind))
        return false;
    return WarCastleRules::buildUnitBuilding(m_castles[idx], kind, player->gold);
}

bool WarScene::recruit(WarTeam team, WarUnitKind kind, bool free)
{
    const int i = (int)team;
    if (i < 0 || i >= (int)m_castles.size())
        return false;
    return recruit(m_castles[i], kind, free);
}

void WarScene::spawnStackAt(WarTeam team, WarUnitKind kind, WarCell cell, int count)
{
    WarUnit* u = spawnUnitAt(team, kind, cell);
    if (!u)
        return;
    u->count = u->startCount = std::max(1, count);
    u->hp = u->maxHp;
}

bool WarScene::recruit(WarCastle& castle, WarUnitKind kind, bool free)
{
    if (m_finished || castle.cells.empty())
        return false;
    const int idx = (int)kind;
    if (kind == WarUnitKind::Hero || idx < 0 || idx >= (int)WarUnitKind::Count)
        return false;
    if (!WarCastleRules::hasUnitBuilding(castle, kind))
        return false;                       // 没造对应兵种建筑, 不能出兵
    if (castle.weekStock[idx] <= 0)
        return false;                       // 本周产量已用完, 有钱也不能出
    WarPlayer* player = playerForTeam(castle.team);
    if (!player)
        return false;
    // 点击一次只出一周产量; 库存够多也保留剩余, 等下次点击继续出。
    const int batch = WarUnitType::growth(kind);
    if (batch <= 0 || castle.weekStock[idx] < batch)
        return false;
    const double cost = (double)batch * WarUnitType::cost(kind);
    if (!free && (player->gold < cost || unitCount(castle.team) >= WarCastleRules::maxUnits()))
        return false;
    if (!free) {
        player->gold -= cost;
        m_stats.recordGoldSpent((int)castle.team, cost);
    }
    castle.weekStock[idx] -= batch;
    spawnStackAt(castle.team, kind, spawnCell(castle), batch);
    m_stats.recordRecruit((int)castle.team, (int)kind);
    std::printf("[war] recruit %s %s x%d  stock=%d  gold=%.0f\n",
                WarUnitType::teamName(castle.team), WarUnitType::name(kind),
                batch, castle.weekStock[idx], player->gold);
    std::fflush(stdout);
    return true;
}

void WarScene::applyUnitCommand(WarUnit& u, const WarMapUnitCommand& cmd,
                                const std::vector<WarUnit*>& spawned)
{
    const double tile = (double)WarCastleRules::tileSize();
    const auto worldOf = [tile](const WarWorldPoint& p) {
        return WarWorldPoint(p.first * tile, p.second * tile);
    };
    const auto targetId = [&spawned](int index) {
        return (index >= 0 && index < (int)spawned.size() && spawned[index])
            ? spawned[index]->id : -1;
    };

    switch (cmd.type) {
    case WarMapUnitCommand::Type::Guard: {
        WarGuardCommand c;
        c.source = WarCommandSource::Script;
        c.units.push_back(u.id);
        executeCommand(c);
        break;
    }
    case WarMapUnitCommand::Type::Hold: {
        WarHoldCommand c;
        c.source = WarCommandSource::Script;
        c.units.push_back(u.id);
        executeCommand(c);
        break;
    }
    case WarMapUnitCommand::Type::Move: {
        WarMoveCommand c;
        c.source = WarCommandSource::Script;
        c.units.push_back(u.id);
        c.hasPoint = true;
        c.point = worldOf(cmd.goal);
        executeCommand(c);
        break;
    }
    case WarMapUnitCommand::Type::AttackMove: {
        WarAttackMoveCommand c;
        c.source = WarCommandSource::Script;
        c.units.push_back(u.id);
        c.hasPoint = true;
        c.point = worldOf(cmd.goal);
        executeCommand(c);
        break;
    }
    case WarMapUnitCommand::Type::Patrol: {
        WarPatrolCommand c;
        c.source = WarCommandSource::Script;
        c.units.push_back(u.id);
        for (const WarWorldPoint& p : cmd.points)
            c.points.push_back(worldOf(p));
        // 固定图允许单点巡逻 (等价于停在原地), 命令层要求至少两点。
        if (c.points.size() == 1)
            c.points.push_back(c.points.front());
        executeCommand(c);
        break;
    }
    case WarMapUnitCommand::Type::AttackUnit: {
        WarAttackUnitCommand c;
        c.source = WarCommandSource::Script;
        c.units.push_back(u.id);
        c.targetId = targetId(cmd.target);
        executeCommand(c);
        break;
    }
    case WarMapUnitCommand::Type::Follow: {
        WarFollowCommand c;
        c.source = WarCommandSource::Script;
        c.units.push_back(u.id);
        c.targetId = targetId(cmd.target);
        executeCommand(c);
        break;
    }
    case WarMapUnitCommand::Type::Gather: {
        WarGatherCommand c;
        c.source = WarCommandSource::Script;
        c.units.push_back(u.id);
        c.mine = cmd.mine;
        executeCommand(c);
        break;
    }
    case WarMapUnitCommand::Type::AttackCastle: {
        WarAttackCastleCommand c;
        c.source = WarCommandSource::Script;
        c.units.push_back(u.id);
        c.castle = cmd.castle;
        executeCommand(c);
        break;
    }
    case WarMapUnitCommand::Type::None:
    default:
        break;
    }
}

void WarScene::spawnConfiguredUnits()
{
    const double tile = (double)WarCastleRules::tileSize();
    std::vector<WarUnit*> spawned(m_mapConfig.units.size(), nullptr);
    int blueHeroes = 0, redHeroes = 0;
    for (size_t i = 0; i < m_mapConfig.units.size(); ++i) {
        const WarMapUnitConfig& cfg = m_mapConfig.units[i];
        if (cfg.kind == WarUnitKind::Hero) {
            int& n = cfg.team == WarTeam::Blue ? blueHeroes : redHeroes;
            if (n >= 4) {
                std::printf("[war] WARN hero limit reached for %s\n",
                            WarUnitType::teamName(cfg.team));
                continue;
            }
            ++n;
        }
        const WarCell cell((int)std::floor(cfg.at.first), (int)std::floor(cfg.at.second));
        const WarWorldPoint exact(cfg.at.first * tile, cfg.at.second * tile);
        WarUnit* u = spawnUnitAt(cfg.team, cfg.kind, cell, &exact, cfg.id);
        if (!u) {
            std::printf("[war] WARN map unit %zu at (%.2f,%.2f) is not walkable\n",
                        i, cfg.at.first, cfg.at.second);
            continue;
        }
        spawned[i] = u;
        if (cfg.kind == WarUnitKind::Hero) {
            u->heroId = cfg.heroId;
            u->heroDef = u->heroId.empty()
                ? WarSkills::instance().hero(0)
                : WarSkills::instance().hero(u->heroId);
            if (u->heroDef)
                u->auraRadius = u->heroDef->auraRadius;
        }
    }
    for (size_t i = 0; i < m_mapConfig.units.size(); ++i) {
        if (!spawned[i])
            continue;
        for (const WarMapUnitCommand& cmd : m_mapConfig.units[i].commands)
            applyUnitCommand(*spawned[i], cmd, spawned);
    }
    for (const WarMapUnitCommand& cmd : m_mapConfig.commands) {
        for (size_t i = 0; i < m_mapConfig.units.size(); ++i) {
            if (m_mapConfig.units[i].id == cmd.unit && spawned[i]) {
                applyUnitCommand(*spawned[i], cmd, spawned);
                break;
            }
        }
    }
}

void WarScene::updateEconomy(double dt)
{
    for (Mine& m : m_mines) {
        // 谁有单位站在相邻格 (方格八邻), 就算谁在占领
        int t = -1;
        m_units.forEach([&](JZSprite& s) {
            const WarUnit& u = static_cast<const WarUnit&>(s);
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
                    if (t == (int)WarTeam::Blue)
                        ++m_envMinesGained;
                    if (oldOwner == (int)WarTeam::Blue)
                        ++m_envMinesLost;
                }
                std::printf("[war] mine (%d,%d) -> %s\n",
                            m.cell.first, m.cell.second, WarUnitType::teamName((WarTeam)t));
                std::fflush(stdout);
            }
        } else {
            m.capture = 0;
        }
    }

    // 每天结算一次: 城堡基础收入 + 每座归属矿的收入。
    const int day = (int)std::floor(m_elapsed / kSecondsPerDay);
    if (day <= m_lastIncomeDay)
        return;
    const int days = day - m_lastIncomeDay;
    m_lastIncomeDay = day;
    for (WarPlayer& p : m_players) {
        const int team = (int)p.team;
        if (team >= (int)m_castles.size() || m_castles[team].cells.empty())
            continue;              // 没有城堡的 player 不拿基础收入
        p.gold += days * WarCastleRules::baseIncomePerDay();
    }
    for (const Mine& m : m_mines) {
        if (m.owner < 0)
            continue;
        if (WarPlayer* owner = playerForTeam((WarTeam)m.owner))
            owner->gold += days * WarCastleRules::mineIncomePerDay();
    }
}

void WarScene::checkVictory()
{
    if (m_finished)
        return;

    const WarTeam winner = m_victory.team;
    switch (m_victory.type) {
    case WarMapVictoryConfig::Type::DestroyBuilding: {
        const int target = m_victory.building;
        if (target >= 0 && target < (int)m_castles.size() &&
            m_castles[target].hp <= 0)
            finishBattle(winner, "destroy_building");
        break;
    }
    case WarMapVictoryConfig::Type::EliminateAll: {
        bool enemyAlive = false;
        m_units.forEach([&](JZSprite& s) {
            const WarUnit& u = static_cast<const WarUnit&>(s);
            if (!u.dead && u.team != winner && (u.isHero || u.hp > 0)) {
                enemyAlive = true;
                return;
            }
        });
        if (!enemyAlive)
            finishBattle(winner, "eliminate_all");
        break;
    }
    case WarMapVictoryConfig::Type::ReachPoint: {
        const double tx = m_victory.goal.first * kTile;
        const double ty = m_victory.goal.second * kTile;
        const double rr = m_victory.radius * kTile;
        const double rr2 = rr * rr;
        m_units.forEach([&](JZSprite& s) {
            const WarUnit& u = static_cast<const WarUnit&>(s);
            if (u.dead || u.team != winner || (!u.isHero && u.hp <= 0) || m_finished)
                return;
            if (dist2(u.x, u.y, tx, ty) <= rr2)
                finishBattle(winner, "reach_point");
        });
        break;
    }
    case WarMapVictoryConfig::Type::SurviveTime:
        if (m_elapsed >= m_victory.seconds)
            finishBattle(winner, "survive_time");
        break;
    }
}

void WarScene::updateSpawning(double dt)
{
    (void)dt;
    if (m_finished || !m_weekNew)
        return;
    m_weekNew = false;

    // AI player 每周出一次兵: 在轮换表里挑首个"本周有产量且买得起"的兵种。
    for (WarPlayer& p : m_players) {
        if (p.human)
            continue;
        const int team = (int)p.team;
        if (team >= (int)m_castles.size() || m_castles[team].cells.empty())
            continue;
        if (unitCount(p.team) >= WarCastleRules::maxUnits())
            continue;
        ++p.spawnCount;
        static const WarUnitKind kPlan[4] = {
            WarUnitKind::Sword, WarUnitKind::Archer,
            WarUnitKind::Sword, WarUnitKind::Knight
        };
        for (int i = 0; i < 4; ++i) {
            const WarUnitKind k = kPlan[(p.spawnCount + (size_t)i) % 4];
            const int stock = m_castles[team].weekStock[(int)k];
            const int batch = WarUnitType::growth(k);
            if (WarCastleRules::hasUnitBuilding(m_castles[team], k) &&
                stock >= batch && p.gold >= (double)batch * WarUnitType::cost(k)) {
                WarRecruitCommand c;
                c.source = WarCommandSource::Ai;
                c.team = p.team;
                c.kind = k;
                executeCommand(c);
                break;
            }
        }
    }
}

WarPlayer* WarScene::playerForTeam(WarTeam team)
{
    const int i = (int)team;
    return i >= 0 && i < (int)m_players.size() ? &m_players[i] : nullptr;
}

const WarPlayer* WarScene::playerForTeam(WarTeam team) const
{
    const int i = (int)team;
    return i >= 0 && i < (int)m_players.size() ? &m_players[i] : nullptr;
}

// ============================================================================
// 战略层 (效用决策): 每个 player 一个 JZUtilityAI, 只做"造什么兵/攒钱"。
// 与单位层行为树彻底分离: 这里不下达任何单位指令, 只调用 recruit()。
// ============================================================================
void WarScene::attachStrategy()
{
    for (WarPlayer& p : m_players)
        p.strategy = WarUnitStrategy(this).create(p.team);
}

void WarScene::updateStrategy(double dt)
{
    if (m_finished)
        return;
    for (WarPlayer& p : m_players) {
        if (p.human || !p.strategy)
            continue;
        // 决策器自己节流 (thinkInterval), tick 返回 true = 本次执行了动作。
        JZUtilityAI* ai = p.strategy.get();
        const int before = ai->decisionCount();
        ai->tick(dt);
        if (ai->decisionCount() != before) {
            p.strategyChoice = ai->chosenName();
            p.strategyScore = ai->chosenScore();
        }
    }
}

void WarScene::updateBuffs(double dt)
{
    m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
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
        WarUnit& u = static_cast<WarUnit&>(s);
        if (u.dead || WarUnitBehavior::totalHp(u) >= WarUnitBehavior::maxTotalHp(u))
            return;
        if ((int)m_castles.size() <= (int)u.team || m_castles[(int)u.team].cells.empty())
            return;
        if (!nearCastle(u, m_castles[(int)u.team]))
            return;
        healUnit(u, WarCastleRules::healRate() * dt);
    });
}

void WarScene::updateUnits(double dt)
{
    m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
        if (u.dead) {
            setAction(u, "die");
            return;
        }
        if (u.moraleStun > 0) {
            u.moraleStun -= dt;
            if (u.action != "attack")
                setAction(u, "idle");
            return;
        }
        u.atkCd -= dt;
        u.repathCd -= dt;

        // 0) 电脑方决策树: 只下发 order; 1) 命令树: 按 order 选择目标/路径并调用结算 API。
        //    WarScene 不再做命令层面的分支, 只提供 moveTo/attackUnit/setAction 等结算。
        if (u.ai)
            u.ai->tick(dt);
        if (u.orders)
            u.orders->tick(dt);
    });

    // 死亡在 JZSprite::advance 播完 die 后由完成回调标记 remove。
    m_units.forEach([&](JZSprite& s) {
        WarUnit& u = static_cast<WarUnit&>(s);
        if (!u.dead && !u.isHero && u.hp <= 0) {
            u.dead = true;
            u.path.clear();
            u.action.clear();
            setAction(u, "die");
            std::printf("[war] unit %d (%s %s) down\n",
                        u.id, WarUnitType::teamName(u.team), WarUnitType::name(u.kind));
            std::fflush(stdout);
        }
    });
    m_units.removeIf([](JZSprite& s) { return static_cast<WarUnit&>(s).remove; });

    bool selectionChanged = false;
    for (size_t i = 0; i < m_selectedIds.size();) {
        WarUnit* u = findUnit(m_selectedIds[i]);
        if (!u || u->dead) {
            m_selectedIds.erase(m_selectedIds.begin() + i);
            selectionChanged = true;
        } else {
            ++i;
        }
    }
    if (selectionChanged) {
        m_selectedId = m_selectedIds.empty() ? -1 : m_selectedIds.front();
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

    // 鼠标靠近地图边缘自动滚屏: 越靠边越快; UI 上不触发。
    bool edgeHorizontal = false, edgeVertical = false;
    bool edgeTopLeft = false, edgeTopRight = false;
    if (!m_envServer && m_mouseSeen && !m_minimapDrag) {
        const JZPoint sp = mouseScreenPos();
        const double margin = 28.0;
        const double edgeSpeed = 760.0;
        const int w = width(), h = height();
        const JZRect recruitBar(16, h - 94, w - 32, 88);
        const JZRect mm = minimapRect();
        const auto inRect = [&sp](const JZRect& r, double pad) {
            return sp.x() >= r.x() - pad && sp.x() < r.x() + r.width() + pad &&
                   sp.y() >= r.y() - pad && sp.y() < r.y() + r.height() + pad;
        };
        // 小地图周围留出安全边: 右上角靠近边缘时也不滚屏, 避免误操作。
        const bool onUi = inRect(recruitBar, 0) || inRect(mm, margin);
        if (!onUi) {
            const double left = std::max(0.0, margin - sp.x());
            const double right = std::max(0.0, sp.x() - (w - margin));
            const double top = std::max(0.0, margin - sp.y());
            const double bottom = std::max(0.0, sp.y() - (h - margin));
            edgeHorizontal = left > 0 || right > 0;
            edgeVertical = top > 0 || bottom > 0;
            edgeTopLeft = top > 0 && left > 0;
            edgeTopRight = top > 0 && right > 0;
            dx += (right - left) / margin * edgeSpeed;
            dy += (bottom - top) / margin * edgeSpeed;
        }
    }

    if (edgeHorizontal || edgeVertical) {
        JZCursorShape shape = JZCursorShape::SizeAll;
        if (edgeHorizontal && !edgeVertical)
            shape = JZCursorShape::SizeHor;
        else if (edgeVertical && !edgeHorizontal)
            shape = JZCursorShape::SizeVer;
        else if (edgeTopLeft || edgeTopRight)
            shape = JZCursorShape::SizeFDiag;
        setCursor(JZCursor(shape));
    } else {
        unsetCursor();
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
    if (!m_envServer && !m_checkMode) {
        if (justPressed(JZKey::Key_R))
            resetBattle();
        // Z/X/C/V/B 招募对应 units.csv 顺序; 1-9 留给编组。
        const JZKey recruitKeys[] = { JZKey::Key_Z, JZKey::Key_X, JZKey::Key_C,
                                      JZKey::Key_V, JZKey::Key_B };
        for (int i = 0; i < (int)WarUnitKind::Hero; ++i) {
            if (!justPressed(recruitKeys[i]))
                continue;
            if (m_selectedCastle >= 0 &&
                m_castles[m_selectedCastle].team == WarTeam::Blue) {
                WarRecruitCommand c;
                c.source = WarCommandSource::Player;
                c.team = m_castles[m_selectedCastle].team;
                c.kind = (WarUnitKind)i;
                executeCommand(c);
            }
        }
        if (justPressed(JZKey::Key_T)) {
            WarAutoPilotCommand c;
            c.source = WarCommandSource::Player;
            c.on = !m_autoPilot;
            executeCommand(c);
        }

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
                    std::vector<int> merged = group;
                    for (WarUnit* u : selectedUnits()) {
                        if (std::find(merged.begin(), merged.end(), u->id) == merged.end())
                            merged.push_back(u->id);
                    }
                    if (!validControlGroup(merged)) {
                        std::printf("[war] group %d += rejected: max 8 units / 1 hero\n", i + 1);
                        std::fflush(stdout);
                    } else {
                        group = std::move(merged);
                        std::printf("[war] group %d += %zu units\n",
                                    i + 1, m_controlGroups[i].size());
                        std::fflush(stdout);
                    }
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
        // A/M/P 是左键修饰键; H/G 是无目标命令, 按下即生效。
        if (justPressed(JZKey::Key_H) || justPressed(JZKey::Key_G)) {
            const bool hold = justPressed(JZKey::Key_H);
            for (WarUnit* u : selectedUnits()) {
                if (hold) {
                    WarHoldCommand c;
                    c.source = WarCommandSource::Player;
                    c.units.push_back(u->id);
                    executeCommand(c);
                } else {
                    WarGuardCommand c;
                    c.source = WarCommandSource::Player;
                    c.units.push_back(u->id);
                    executeCommand(c);
                }
            }
            setSelection({});
        }
    }

    // RL 模式未 start / 断线: 保持画面响应, 但不推进任何对局逻辑。
    if (m_envServer && !(m_envStarted && m_envServer->hasClient())) {
        m_particles.update(dt);
        return;
    }

    // --test: 在所有对局逻辑推进前, 只下发本步到点的用例命令。
    if (m_checkMode && m_check)
        m_check->beginStep();

    m_elapsed += dt;
    // 7 天一周 / 4 周一月; 周一刷新每座城堡的本周产量。
    const int totalDays = (int)std::floor(m_elapsed / kSecondsPerDay);
    const int week = totalDays / kDaysPerWeek + 1;
    if (week != m_gameWeek) {
        m_gameWeek = week;
        m_weekNew = true;
        for (WarCastle& c : m_castles)
            if (!c.cells.empty())
                WarCastleRules::refreshWeekStock(c);
    }
    m_gameDay = totalDays % kDaysPerWeek + 1;
    m_gameMonth = (m_gameWeek - 1) / kWeeksPerMonth + 1;
    updateHeroAuras();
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
        updateFog();
        if (!m_checkMode)     // check 自己按帧判定, 不让常规胜负提前结算
            checkVictory();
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

    // --test: 所有逻辑推进完后再判定; 本例结束则切下一张图。
    if (m_checkMode && m_check) {
        if (!m_check->hasCases()) {
            m_check->reportAll();
            m_checkMode = false;
            m_check.reset();
            if (jzApp) jzApp->quit();
            return;
        }
        m_check->observe();
        if (m_check->caseFinished()) {
            m_check->reportCase();
            if (m_check->nextCase()) {
                resetBattle();     // 进入下一张用例图
            } else {
                m_check->reportAll();
                m_checkMode = false;
                m_check.reset();
                if (jzApp) jzApp->quit();   // 全部用例跑完, 直接退出程序
            }
        }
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

void WarScene::drawMine(JZPainter* p, const Mine& m) const
{
    double cx = 0, cy = 0;
    m_map.tileCenter(m.cell.first, m.cell.second, cx, cy);
    outline(p, m.cell.first, m.cell.second,
            m.owner >= 0 ? teamColor((WarTeam)m.owner) : JZColor(150, 150, 160), 1);

    if (!m_mineArt.isNull())
        p->drawPixmap(m_mineArt, (int)(cx - 24), (int)(cy - 30), 48, 38);
    if (m.owner >= 0) {
        p->setPen(JZPen(teamColor((WarTeam)m.owner), 2));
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
    for (const WarCastle& c : m_castles)
        m_castleRenderer.draw(p, c, m_map);

    m_units.draw(p);
    m_units.forEach([&](JZSprite& s) {
        const WarUnit& u = static_cast<const WarUnit&>(s);
        if (u.dead)
            return;
        if (!isWorldVisible(u.body(), 40))
            return;
        // 血条与星级由 WarUnit 的子 Sprite 绘制, 随单位子树一起排序。

        // 回血中: 头顶一个绿色小十字 (在自家城堡范围内且没满血)
        const bool ownCastle = (int)m_castles.size() > (int)u.team &&
                               !m_castles[(int)u.team].cells.empty();
        if (u.hp < u.maxHp && ownCastle && nearCastle(u, m_castles[(int)u.team])) {
            p->fillRect((int)u.x - 1, (int)u.y - 47, 3, 11, JZColor(90, 220, 120));
            p->fillRect((int)u.x - 5, (int)u.y - 43, 11, 3, JZColor(90, 220, 120));
        }

        if (isSelected(u.id)) {
            p->setPen(JZPen(JZColor(255, 225, 120), 2));
            p->drawEllipse((int)(u.x - 22), (int)(u.y - 22), 44, 44);
            // 指令线: 让"下发指令"立刻看得见
            if (u.order != WarOrder::Guard && u.pathGoal.first >= 0) {
                double gx = 0, gy = 0;
                m_map.tileCenter(u.pathGoal.first, u.pathGoal.second, gx, gy);
                p->setPen(JZPen(JZColor(255, 225, 120, 140), 1));
                p->drawLine((int)u.x, (int)u.y, (int)gx, (int)gy);
            }
        }
    });
    m_arrows.draw(p);   // 箭矢画在单位之上, 弧线飞行可见
    m_particles.draw(p, view);
    drawFog(p, view);   // 迷雾盖在最后: 未探索区域的单位/特效也不可见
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
    const double cellW = (double)iw / m_cols;
    const double cellH = (double)ih / m_rows;
    for (int r = 0; r < m_rows; ++r) {
        for (int c = 0; c < m_cols; ++c) {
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
    // 迷雾: 未探索格在小地图上盖黑, 标记也不画。
    if (m_fogEnabled) {
        for (int row = 0; row < m_rows; ++row) {
            for (int col = 0; col < m_cols; ++col) {
                if (isExplored(col, row))
                    continue;
                const int x0 = std::max(ix, (int)(ix + col * cellW));
                const int y0 = std::max(iy, (int)(iy + row * cellH));
                const int x1 = std::min(ix + iw, (int)std::ceil(ix + (col + 1) * cellW));
                const int y1 = std::min(iy + ih, (int)std::ceil(iy + (row + 1) * cellH));
                if (x1 > x0 && y1 > y0)
                    p->fillRect(x0, y0, x1 - x0, y1 - y0, JZColor(6, 9, 16));
            }
        }
    }
    // 金矿
    for (const Mine& m : m_mines) {
        if (!isExplored(m.cell.first, m.cell.second))
            continue;
        double cx = 0, cy = 0;
        m_map.tileCenter(m.cell.first, m.cell.second, cx, cy);
        double mx = 0, my = 0;
        toM(cx, cy, mx, my);
        p->fillRect((int)mx - 2, (int)my - 2, 5, 5,
                    m.owner >= 0 ? teamColor((WarTeam)m.owner) : JZColor(235, 200, 90));
    }
    // 城堡
    for (const WarCastle& c : m_castles) {
        if (c.cells.empty() || !isExplored(c.cells.front().first, c.cells.front().second))
            continue;
        double cx = 0, cy = 0;
        WarCastleRules::center(c, m_map, cx, cy);
        double mx = 0, my = 0;
        toM(cx, cy, mx, my);
        p->fillRect((int)mx - 4, (int)my - 4, 9, 8, teamColor(c.team));
    }
    // 部队
    m_units.forEach([&](JZSprite& s) {
        const WarUnit& u = static_cast<const WarUnit&>(s);
        if (u.dead || !isWorldExplored(u.x, u.y))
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

void WarScene::resizeEvent(JZResizeEvent* event)
{
    JZGameScene::resizeEvent(event);
    const JZRect full(0, 0, width(), height());
    if (m_statusHud) m_statusHud->setGeometry(full);
    if (m_recruitHud) m_recruitHud->setGeometry(full);
    if (m_minimapHud) m_minimapHud->setGeometry(full);
    if (m_overlayHud) m_overlayHud->setGeometry(full);
}

void WarScene::renderHud(JZPainter* p)
{
    (void)p;
    // HUD 已拆到 ui/war_hud.* 的 JWidget 子控件; 场景 paintEvent 不再直接绘制。
#if 0
    JZFont small(14);
    JZFont title(18);
    char titleBuf[96];

    p->fillRoundRect(12, 10, 372, 104, 8, JZColor(12, 18, 30, 218));
    p->setPen(JZPen(JZColor(64, 86, 120), 1));
    p->drawRoundRect(12, 10, 372, 104, 8);

    std::snprintf(titleBuf, sizeof(titleBuf), "Tile War - %s  seed %u",
                  m_mapConfig.name.empty() ? "custom" : m_mapConfig.name.c_str(), m_seed);
    p->setFont(title);
    p->setPen(JZPen(JZColor(232, 240, 255)));
    p->drawText(26, 18, titleBuf);
    char timeBuf[64];
    std::snprintf(timeBuf, sizeof(timeBuf), "M%d W%d D%d/7",
                  m_gameMonth, m_gameWeek, m_gameDay);
    p->setFont(small);
    p->setPen(JZPen(JZColor(180, 210, 240)));
    p->drawText(268, 18, timeBuf);

    p->setFont(small);
    char buf[160];
    const size_t blue = (size_t)unitCount(WarTeam::Blue);
    const size_t red = (size_t)unitCount(WarTeam::Red);
    // 战略决策名附在兵力行尾: 让"效用选了什么"在画面上可见 (后台模式看 debugText)。
    const WarPlayer* bluePlayer = playerForTeam(WarTeam::Blue);
    const WarPlayer* redPlayer = playerForTeam(WarTeam::Red);
    std::snprintf(buf, sizeof(buf), "BLUE  gold %4d  units %2zu  ai:%s",
                  bluePlayer ? (int)bluePlayer->gold : 0, blue,
                  bluePlayer ? bluePlayer->strategyChoice.c_str() : "-");
    p->setPen(JZPen(teamColor(WarTeam::Blue)));
    p->drawText(26, 44, buf);
    if (redPlayer) {
        std::snprintf(buf, sizeof(buf), "RED   gold %4d  units %2zu  ai:%s",
                      (int)redPlayer->gold, red, redPlayer->strategyChoice.c_str());
        p->setPen(JZPen(teamColor(WarTeam::Red)));
        p->drawText(26, 64, buf);
    } else {
        p->setPen(JZPen(JZColor(120, 130, 150)));
        p->drawText(26, 64, "RED   none");
    }

    // ---- 胜利目标 ----
    {
        char goal[160];
        const char* teamName = WarUnitType::teamName(m_victory.team);
        switch (m_victory.type) {
        case WarMapVictoryConfig::Type::DestroyBuilding:
            std::snprintf(goal, sizeof(goal), "GOAL %s: destroy castle %d",
                          teamName, m_victory.building);
            break;
        case WarMapVictoryConfig::Type::EliminateAll:
            std::snprintf(goal, sizeof(goal), "GOAL %s: eliminate all enemies", teamName);
            break;
        case WarMapVictoryConfig::Type::ReachPoint:
            std::snprintf(goal, sizeof(goal), "GOAL %s: reach (%.1f,%.1f) r%.1f",
                          teamName, m_victory.goal.first, m_victory.goal.second,
                          m_victory.radius);
            break;
        case WarMapVictoryConfig::Type::SurviveTime:
            std::snprintf(goal, sizeof(goal), "GOAL %s: survive %.0fs  (%.0f/%.0f)",
                          teamName, m_victory.seconds,
                          std::min(m_elapsed, m_victory.seconds), m_victory.seconds);
            break;
        }
        p->setPen(JZPen(JZColor(240, 215, 130)));
        p->drawText(26, 84, goal);
    }

    // ---- 选中信息 ----
    if (m_selectedIds.size() > 1) {
        std::snprintf(buf, sizeof(buf), "%zu units selected  (drag box / Shift click / double click)",
                      m_selectedIds.size());
    } else if (WarUnit* sel = findUnit(m_selectedId)) {
        std::snprintf(buf, sizeof(buf),
                      "%s  x%d  HP %d/%d  order %s  path %zu/%zu  star %d xp %.0f",
                      WarUnitType::name(sel->kind), sel->count,
                      (int)std::max(0.0, sel->hp), (int)sel->maxHp,
                      WarUnitType::orderName(sel->order),
                      sel->commandPath.empty() ? 0 : sel->commandIndex + 1,
                      sel->commandPath.size(), sel->star, sel->xp);
        p->setPen(JZPen(JZColor(255, 225, 120)));
        p->drawText(26, 102, buf);
    } else {
        p->setPen(JZPen(JZColor(150, 170, 200)));
        p->drawText(26, 102, "no unit selected");
    }

    // ---- 操作提示 ----
    p->setPen(JZPen(JZColor(150, 175, 210)));
    p->drawText(12, height() - 106,
                "R new map   Z/X/C/V/B recruit   T autopilot   left: select/drag/Shift/dblclick   "
                "edge scroll");
    p->drawText(12, height() - 88,
                "right: ground move / enemy attack / friend follow / mine gather   "
                "hold A/M/P + left: attack-move / move / patrol   H hold   G guard");

    if (m_dragSelecting) {
        const int x0 = std::min(m_dragStartScreen.x(), m_dragCurrentScreen.x());
        const int y0 = std::min(m_dragStartScreen.y(), m_dragCurrentScreen.y());
        const int x1 = std::max(m_dragStartScreen.x(), m_dragCurrentScreen.x());
        const int y1 = std::max(m_dragStartScreen.y(), m_dragCurrentScreen.y());
        p->fillRect(x0, y0, x1 - x0, y1 - y0, JZColor(120, 190, 255, 40));
        p->setPen(JZPen(JZColor(120, 190, 255), 1));
        p->drawRect(x0, y0, x1 - x0, y1 - y0);
    }

    // ---- 底部出兵栏: 选中己方城堡才显示, 数量 = 该城堡本周产量 ----
    p->fillRoundRect(16, height() - 94, width() - 32, 88, 10, JZColor(18, 24, 38));
    if (m_selectedCastle >= 0 && m_castles[m_selectedCastle].team == WarTeam::Blue) {
        const WarCastle& castle = m_castles[m_selectedCastle];
        const WarPlayer* owner = playerForTeam(WarTeam::Blue);
        for (int i = 0; i < (int)WarUnitKind::Hero; ++i) {
            const JZRect r = unitButtonRect(i);
            const int stock = castle.weekStock[i];
            const int batch = WarUnitType::growth((WarUnitKind)i);
            const int cost = batch * WarUnitType::cost((WarUnitKind)i);
            const bool afford = stock >= batch && owner && owner->gold >= cost;
            p->fillRect(r.x(), r.y(), r.width(), r.height(),
                        afford ? JZColor(30, 44, 68) : JZColor(26, 30, 40));
            p->setPen(JZPen(afford ? JZColor(96, 140, 200) : JZColor(60, 66, 80), 1));
            p->drawRect(r.x(), r.y(), r.width(), r.height());
            if (!m_unitIcons[i].isNull())
                p->drawPixmap(m_unitIcons[i], r.x() + 4, r.y() + 6, 54, 54);
            p->setFont(small);
            p->setPen(JZPen(afford ? JZColor::White : JZColor(120, 128, 145)));
            p->drawText(r.x() + 64, r.y() + 14, WarUnitType::name((WarUnitKind)i));
            char tip[64];
            std::snprintf(tip, sizeof(tip), "stock %d  +%d/click  %dg  key %c",
                          stock, batch, cost, kRecruitKeys[i]);
            p->setPen(JZPen(afford ? JZColor(235, 205, 120) : JZColor(110, 110, 120)));
            p->drawText(r.x() + 64, r.y() + 40, tip);
        }
    } else {
        p->setPen(JZPen(JZColor(120, 140, 170)));
        p->drawText(28, height() - 66, "click your castle to recruit this week's growth");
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
        std::snprintf(win, sizeof(win), "%s VICTORY", WarUnitType::teamName(m_winner));
        p->drawText(width() / 2 - 120, height() / 2 - 22, win);
        p->setFont(small);
        p->drawText(width() / 2 - 120, height() / 2 + 14, "Press R to restart");
    }
#endif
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
        for (int i = 0; i < (int)WarUnitKind::Hero; ++i) {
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
            sp.y() >= minimapUi.y() && sp.y() < minimapUi.y() + minimapUi.height()) {
            // 右键小地图: 选中单位直接移动到对应世界点。
            const JZPoint target = minimapToWorld(sp);
            if (!m_selectedIds.empty() && canOrderAt(target.x(), target.y()))
                orderAtWorldPoint(target, PointCommand::Move);
            return;
        }

        // 右键点到迷雾格: 不攻击/采集/移动, 也不给反馈。
        if (!canOrderAt(wp.x(), wp.y()))
            return;

        // 右键 = 取消上一条命令并给新目标:
        // 敌人→攻击, 友方→跟随, 矿→采集, 敌城→攻城, 空地→移动。
        m_dragSelecting = false;
        if (m_selectedIds.empty())
            return;

        // 右键反馈: 清掉旧命令路径/目标后, 在点击点放一个灰色小爆点。
        burstAt(wp.x(), wp.y(), 6, miniParticleArt().gray, 6, 0);

        // 右键是目标命令, 下令后保持当前选择。
        const auto units = selectedUnits();
        if (WarUnit* enemy = unitAt(wp.x(), wp.y(), (int)WarTeam::Red)) {
            WarAttackUnitCommand c;
            c.source = WarCommandSource::Player;
            c.targetId = enemy->id;
            for (WarUnit* u : units)
                c.units.push_back(u->id);
            executeCommand(c);
            return;
        }
        if (WarUnit* friend_ = unitAt(wp.x(), wp.y(), (int)WarTeam::Blue)) {
            WarFollowCommand c;
            c.source = WarCommandSource::Player;
            c.targetId = friend_->id;
            for (WarUnit* u : units) {
                if (u->id != friend_->id)   // 不跟自己
                    c.units.push_back(u->id);
            }
            executeCommand(c);
            return;
        }
        int col = 0, row = 0;
        if (!m_map.cellAtWorld(wp.x(), wp.y(), col, row))
            return;
        const int mine = mineIndexAt(col, row);
        if (mine >= 0) {
            WarGatherCommand c;
            c.source = WarCommandSource::Player;
            c.mine = mine;
            for (WarUnit* u : units)
                c.units.push_back(u->id);
            executeCommand(c);
            return;
        }
        const int castle = castleIndexAt(WarCell(col, row));
        const WarWorldPoint click(wp.x(), wp.y());
        if (castle >= 0 && m_castles[castle].team == WarTeam::Red) {
            for (WarUnit* u : units) {
                WarAttackMoveCommand c;
                c.source = WarCommandSource::Player;
                c.units.push_back(u->id);
                c.hasPoint = true;
                c.point = snapWorldGoal(*u, click);
                executeCommand(c);
            }
            return;
        }
        // 普通空地/不可走地形: 吸附到最近可站世界点后移动。
        for (WarUnit* u : units) {
            WarMoveCommand c;
            c.source = WarCommandSource::Player;
            c.units.push_back(u->id);
            c.hasPoint = true;
            c.point = snapWorldGoal(*u, click);
            executeCommand(c);
        }
        return;
    }
    if (event->button != JZMouseEvent::LeftButton)
        return;

    const JZPoint sp = event->screenPos;
    const JZPoint wp = event->scenePos;

    // 1) 底部招募按钮
    for (int i = 0; i < (int)WarUnitKind::Hero; ++i) {
        const JZRect r = unitButtonRect(i);
        if (sp.x() >= r.x() && sp.x() < r.x() + r.width() &&
            sp.y() >= r.y() && sp.y() < r.y() + r.height()) {
            if (m_selectedCastle >= 0 &&
                m_castles[m_selectedCastle].team == WarTeam::Blue) {
                WarRecruitCommand c;
                c.source = WarCommandSource::Player;
                c.team = m_castles[m_selectedCastle].team;
                c.kind = (WarUnitKind)i;
                executeCommand(c);
            }
            return;
        }
    }

    // 1.5) 托管开关
    {
        const JZRect r = autopilotRect();
        if (sp.x() >= r.x() && sp.x() < r.x() + r.width() &&
            sp.y() >= r.y() && sp.y() < r.y() + r.height()) {
            WarAutoPilotCommand c;
            c.source = WarCommandSource::Player;
            c.on = !m_autoPilot;
            executeCommand(c);
            return;
        }
    }

    // 2) 小地图: 按住 A/M/P 时左键下令; 否则点击/拖动跳转镜头。
    const JZRect mm = minimapRect();
    if (sp.x() >= mm.x() && sp.x() < mm.x() + mm.width() &&
        sp.y() >= mm.y() && sp.y() < mm.y() + mm.height()) {
        const JZPoint w = minimapToWorld(sp);
        const PointCommand cmd = heldPointCommand();
        if (cmd != PointCommand::None && !m_selectedIds.empty()) {
            if (canOrderAt(w.x(), w.y())) {
                orderAtWorldPoint(w, cmd);
                setSelection({});
            }
            return;
        }
        // 迷雾格仍允许拖镜头看地形, 但不能作为移动目标。
        camera().setPosition(w.x(), w.y());
        m_minimapDrag = true;
        return;
    }

    // 3) 点自己的部队 → 选中 / Shift 加减 / 双击选附近同类
    if (WarUnit* own = unitAt(wp.x(), wp.y(), (int)WarTeam::Blue, kSelectClickRadius)) {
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

    // 3.1) 点己方城堡 → 选中它, 底部显示出兵界面
    {
        int cc = 0, cr = 0;
        if (m_map.cellAtWorld(wp.x(), wp.y(), cc, cr)) {
            const int castle = castleIndexAt(WarCell(cc, cr));
            if (castle >= 0 && m_castles[castle].team == WarTeam::Blue) {
                m_selectedCastle = castle;
                setSelection({});
                return;
            }
        }
    }

    // 3.2) 按住 A/M/P + 左键: 点地命令; A/M 点敌人则是强制攻击。
    {
        const PointCommand cmd = heldPointCommand();
        if (cmd != PointCommand::None && !m_selectedIds.empty()) {
            if (!canOrderAt(wp.x(), wp.y()))
                return;
            if (cmd != PointCommand::Patrol) {
                if (WarUnit* enemy = unitAt(wp.x(), wp.y(), (int)WarTeam::Red)) {
                    WarAttackUnitCommand c;
                    c.source = WarCommandSource::Player;
                    c.targetId = enemy->id;
                    for (WarUnit* u : selectedUnits())
                        c.units.push_back(u->id);
                    executeCommand(c);
                    // A 点敌人是目标命令, 保持选择; M 点敌人按点地命令处理后取消选择。
                    if (cmd != PointCommand::AttackMove)
                        setSelection({});
                    return;
                }
                int ec = 0, er = 0;
                if (m_map.cellAtWorld(wp.x(), wp.y(), ec, er)) {
                    const int castle = castleIndexAt(WarCell(ec, er));
                    if (castle >= 0 && m_castles[castle].team == WarTeam::Red) {
                        const WarWorldPoint click(wp.x(), wp.y());
                        for (WarUnit* u : selectedUnits()) {
                            WarAttackMoveCommand c;
                            c.source = WarCommandSource::Player;
                            c.units.push_back(u->id);
                            c.hasPoint = true;
                            c.point = snapWorldGoal(*u, click);
                            executeCommand(c);
                        }
                        setSelection({});
                        return;
                    }
                }
            }
            orderAtWorldPoint(wp, cmd);
            setSelection({});
        }
    }

    // 4) 左键只做选择: 敌人/敌城/空地都不下令, 空地按下开始框选。
    //    主选中单位失效时改选同组仍存活的单位, 不清空当前选择目标。
    if (!findUnit(m_selectedId) && !m_selectedIds.empty()) {
        m_selectedId = m_selectedIds.front();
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

    // 左键单击空地: 取消选择, 不下令。
    setSelection({});
}

std::string WarScene::debugText() const
{
    int owned[2] = {0, 0};
    for (const Mine& m : m_mines)
        if (m.owner >= 0 && m.owner < 2)
            ++owned[m.owner];
    char buf[320];
    static const char* const kVictoryNames[] = {
        "destroy_building", "eliminate_all", "reach_point", "survive_time"
    };
    const int redHp = (m_castles.size() > 1 && !m_castles[1].cells.empty())
        ? std::max(0, m_castles[1].hp) : 0;
    const int blueHp = (!m_castles.empty() && !m_castles[0].cells.empty())
        ? std::max(0, m_castles[0].hp) : 0;
    const WarPlayer* redPlayer = playerForTeam(WarTeam::Red);
    const WarPlayer* bluePlayer = playerForTeam(WarTeam::Blue);
    std::snprintf(buf, sizeof(buf),
                  "\nSeed %u  bridges %zu  Units %zu  WarCastle %d/%d  Mine %d/%d  Cam %.0f,%.0f"
                  "\nGoal %s team=%s  Strat RED %s %.2f  BLUE %s %.2f",
                  m_seed, m_bridgeRows.size(), m_units.size(), redHp, blueHp,
                  owned[0], owned[1], camera().x(), camera().y(),
                  kVictoryNames[(int)m_victory.type],
                  WarUnitType::teamName(m_victory.team),
                  redPlayer ? redPlayer->strategyChoice.c_str() : "",
                  redPlayer ? redPlayer->strategyScore : 0.0,
                  bluePlayer ? bluePlayer->strategyChoice.c_str() : "",
                  bluePlayer ? bluePlayer->strategyScore : 0.0);
    return JZGameScene::debugText() + buf;
}
