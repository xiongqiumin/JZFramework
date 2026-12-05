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
// 非全局: 由使用方持有实例; loadManifest(file) 后, 所有相对路径都以
// manifest 所在目录为根 (先查 JZResources 打包资源)。
class JZGAME_API JZGameResourceManager
{
public:
    JZGameResourceManager() = default;
    JZ_DISABLE_COPY(JZGameResourceManager)

    bool loadManifest(const std::string& file);
    std::string terrainPath() const { return m_terrainPath; }   // v2: terrain 描述文件

    JZPixmap pixmap(const std::string& key);
    // 返回管理器持有的对象; clear()/reload()/putPixmap() 后旧指针失效。
    const JZAnimClip* clip(const std::string& key);
    const JZSpriteActionSet* actions(const std::string& key);
    // 分别列出三类资源名; clip/actionSet 名字会先按需读入动画文件, 保证完整。
    std::vector<std::string> pixmapNameList() const;
    std::vector<std::string> clipNameList();
    std::vector<std::string> actionSetNameList();

    // 运行时注入已经预处理好的位图 (如切掉暗底)
    void putPixmap(const std::string& key, const JZPixmap& p);
    void reload(const std::string& key);
    void clear();

    // 按同一套路径规则读任意资源字节: JZResources 打包资源 -> manifest 所在目录。
    bool readFile(const std::string& rel, std::string& bytes) const;

private:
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

    std::string m_manifestDir;                              // manifest 所在目录 (所有相对路径的根)
    std::string m_terrainPath;                              // terrain 描述文件
    std::map<std::string, std::string> m_animationFiles;     // 别名 -> 动画 JSON (相对 manifest)
    std::set<std::string> m_loadedAnimations;
    std::map<std::string, PixDef> m_pixDefs;
    std::map<std::string, ClipDef> m_clipDefs;
    std::map<std::string, std::map<std::string, ActionDef>> m_actionDefs;
    std::map<std::string, std::string> m_plistFiles;   // atlasKey -> plist 文件
    std::map<std::string, JZPixmap> m_pixmaps;
    std::map<std::string, JZAnimFrame> m_plistFrames;   // "plist路径/frameName" -> 帧元数据
    std::map<std::string, JZAnimClip> m_clips;                    // 管理器持有, 指针稳定
    std::map<std::string, JZSpriteActionSet> m_actionSets;        // 管理器持有, 指针稳定
};

#endif // JZ_GAME_RESOURCE_MANAGER_H_
