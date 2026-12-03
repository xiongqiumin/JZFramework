#ifndef JZ_GAME_RESOURCE_MANAGER_H_
#define JZ_GAME_RESOURCE_MANAGER_H_
#pragma once

#include "JZGameGlobal.h"
#include "JZJson/JZJson.h"
#include "JZAnimClip.h"
#include "JZPixmap.h"
#include "JZSpriteAction.h"

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

// 游戏资源管理器: manifest(JSON) + plist 图集 + 按 key 缓存。
// 查找顺序: JZResources(打包资源) -> addSearchPath 列表 -> baseDir。
class JZGAME_API JZGameResourceManager
{
public:
    static JZGameResourceManager* instance();

    void setBaseDir(const std::string& dir) { m_baseDir = dir; }
    void addSearchPath(const std::string& dir);

    bool loadManifest(const std::string& file);
    std::string terrainPath() const { return m_terrainPath; }   // v2: terrain 描述文件

    JZPixmap pixmap(const std::string& key);
    std::shared_ptr<const JZAnimClip> clip(const std::string& key);
    std::shared_ptr<const JZSpriteActionSet> actions(const std::string& key);

    // 运行时注入已经预处理好的位图 (如切掉暗底)
    void putPixmap(const std::string& key, const JZPixmap& p);
    void reload(const std::string& key);
    void clear();

    // 按同一套路径规则读任意资源字节: JZResources 打包资源 -> 搜索路径 -> baseDir。
    // 给音频/JSON 等共用 (JZGameAudio 就是这么拿 WAV 的), 不必各自重写路径解析。
    bool readFile(const std::string& rel, std::string& bytes) const;

    // 色相染色: 只旋转 [hueMinDeg, hueMaxDeg] 区间内、饱和度足够的像素,
    // 其余颜色 (皮肤/木头/金属) 保持不变。典型用法: 蓝队素材 -> 红队 (hueDelta≈140)。
    // 结果按 (key, delta) 缓存, 只做一次; 之后绘制仍是零逐像素开销的贴图。
    JZPixmap pixmapTinted(const std::string& key, double hueDeltaDeg,
                          double hueMinDeg = 170.0, double hueMaxDeg = 290.0);

private:
    JZGameResourceManager() = default;
    JZ_DISABLE_COPY(JZGameResourceManager)

    struct PixDef {
        std::string file;
    };
    struct ClipDef {
        std::string texture;      // pixmap key 或 atlas key
        std::string atlas;        // 非空 = 从 plist 帧构造
        std::vector<std::string> frames;
        std::vector<double> frameDurations;  // 与 frames 一一对应; <=0 表示用 duration
        int frameW = 0, frameH = 0, count = 0;
        double duration = 0.1;
        bool loop = false;   // 缺省不循环, 见 JZAnimClip::loop
    };
    struct ActionDef {
        std::string clip;
        bool loop = false;
        bool loopSpecified = false;   // 未写 loop 时沿用 clip 自己的 loop
        double speed = 1.0;
        std::map<int, std::string> events;
    };

    std::string resolve(const std::string& rel) const;
    static std::string dirOf(const std::string& path);
    static std::string joinPath(const std::string& dir, const std::string& rel);
    JZPixmap loadPixmap(const PixDef& def);
    bool loadPlist(const std::string& rel, const std::string& atlasKey, const PixDef& def);
    JZPixmap buildClipTexture(const ClipDef& def) const;
    std::vector<std::string> invalidateForTexture(const std::string& key);
    bool loadAnimation(const std::string& alias);

    std::string m_baseDir;
    std::vector<std::string> m_paths;
    std::string m_manifestDir;                              // v2: manifest 所在目录
    std::string m_terrainPath;                              // v2: terrain 描述文件
    std::map<std::string, std::string> m_animationFiles;     // 别名 -> 动画 JSON (相对 baseDir)
    std::set<std::string> m_loadedAnimations;
    std::map<std::string, PixDef> m_pixDefs;
    std::map<std::string, ClipDef> m_clipDefs;
    std::map<std::string, std::map<std::string, ActionDef>> m_actionDefs;
    std::map<std::string, std::string> m_plistFiles;   // atlasKey -> plist 文件
    std::map<std::string, JZPixmap> m_pixmaps;
    std::map<std::string, JZAnimFrame> m_plistFrames;   // "plist路径/frameName" -> 帧元数据
    std::map<std::string, std::shared_ptr<const JZAnimClip>> m_clips;
    std::map<std::string, std::shared_ptr<const JZSpriteActionSet>> m_actionSets;
};

#endif // JZ_GAME_RESOURCE_MANAGER_H_
