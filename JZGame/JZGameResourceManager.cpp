#include "JZGameResourceManager.h"

#include "JZFile.h"
#include "JZImage.h"
#include "JZJson.h"
#include "JZResources.h"
#include "JZXml.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace {

JZDomElement elementAfterKey(const JZDomNode& parent, const std::string& key)
{
    JZDomNodeList list = parent.childNodes();
    for (int i = 0; i + 1 < list.count(); ++i) {
        JZDomNode k = list.item(i);
        if (!k.isElement() || k.toElement().tagName() != "key")
            continue;
        if (k.toElement().text() != key)
            continue;
        for (int j = i + 1; j < list.count(); ++j) {
            JZDomNode v = list.item(j);
            if (v.isElement())
                return v.toElement();
        }
    }
    return JZDomElement();
}

// plist 里的数字可能是整数 ("{48,64}") 也可能是浮点 ("{48.00,64.00}" / "{-1.50,2.00}",
// TexturePacker 的 format 3 就这么写), 所以整条扫描必须交给 strtod:
// 原来用 strtol 时 "{-1.50,2.00}" 会被切成 [-1, 50, 2, 0], offset/sourceSize 全错位。
std::vector<double> parseNumbers(const std::string& s)
{
    std::vector<double> nums;
    for (size_t i = 0; i < s.size();) {
        const char c = s[i];
        if (c == '-' || c == '+' || c == '.' || (c >= '0' && c <= '9')) {
            char* end = nullptr;
            const double v = std::strtod(s.c_str() + i, &end);
            if (end == s.c_str() + i) { ++i; continue; }
            nums.push_back(v);
            i = (size_t)(end - s.c_str());
        } else {
            ++i;
        }
    }
    return nums;
}

std::vector<int> parseInts(const std::string& s)
{
    std::vector<int> nums;
    for (double v : parseNumbers(s))
        nums.push_back((int)std::lround(v));
    return nums;
}

JZRect parseCGRect(const std::string& s)
{
    const std::vector<int> nums = parseInts(s);
    return nums.size() >= 4
        ? JZRect(nums[0], nums[1], nums[2], nums[3]) : JZRect();
}

std::string jsonString(const Json::Value& v, const char* key,
                       const std::string& def = std::string())
{
    return v.isMember(key) && v[key].isString() ? v[key].asString() : def;
}

} // namespace

JZGameResourceManager* JZGameResourceManager::instance()
{
    // 函数内 static: 初始化线程安全 (C++11 magic static), 首次并发调用不会建出两份。
    // 刻意不释放 (与旧实现一致): 清图集时可能还有控件持有 pixmap, 交给进程退出回收。
    static JZGameResourceManager* inst = new JZGameResourceManager();
    return inst;
}

void JZGameResourceManager::addSearchPath(const std::string& dir)
{
    if (!dir.empty())
        m_paths.push_back(dir);
}

std::string JZGameResourceManager::resolve(const std::string& rel) const
{
    for (const std::string& dir : m_paths) {
        const std::string path = dir + "/" + rel;
        JZFile f;
        if (f.open(path, "rb")) return path;
    }
    if (!m_baseDir.empty()) {
        const std::string path = m_baseDir + "/" + rel;
        JZFile f;
        if (f.open(path, "rb")) return path;
    }
    return rel;
}

std::string JZGameResourceManager::dirOf(const std::string& path)
{
    const size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? std::string() : path.substr(0, p);
}

std::string JZGameResourceManager::joinPath(const std::string& dir,
                                             const std::string& rel)
{
    if (rel.empty())
        return dir;
    if (dir.empty() || rel[0] == '/' || rel[0] == '\\' ||
        (rel.size() > 1 && rel[1] == ':'))
        return rel;
    return dir + "/" + rel;
}

bool JZGameResourceManager::readFile(const std::string& rel, std::string& bytes) const
{
    // find() 在资源不存在时会打 warning; 磁盘资源走这里只是探测, 先用静默的 contains()
    // 判断, 命中后再 find(), 免得每次加载普通文件都刷一堆 "jzres_xxx_init()" 警告。
    JZResources* res = JZResources::instance();
    if (res && res->contains(rel)) {
        const JZResourceData* d = res->find(rel);
        if (d && d->data && d->size > 0) {
            bytes.assign((const char*)d->data, (size_t)d->size);
            return true;
        }
    }
    JZFile f;
    if (!f.open(resolve(rel), "rb"))
        return false;
    const JZByteArray data = f.readAll();
    if (data.isEmpty())
        return false;
    bytes.assign(data.data(), (size_t)data.size());
    return true;
}

JZPixmap JZGameResourceManager::loadPixmap(const PixDef& def)
{
    std::string bytes;
    if (!readFile(def.file, bytes))
        return JZPixmap();
    JZImage img(bytes.data(), (int)bytes.size());
    if (img.isNull())
        return JZPixmap();
    return JZPixmap::fromImage(img);
}

bool JZGameResourceManager::loadPlist(const std::string& rel,
                                       const std::string& atlasKey, const PixDef& def)
{
    std::string text;
    if (!readFile(rel, text))
        return false;
    JZDomDocument doc;
    if (!doc.setContent(text))
        return false;
    JZDomElement root = doc.documentElement();
    // 标准 plist 的根是 <plist>, 真正的 <dict> 在下一层。
    if (root.tagName() != "dict") {
        JZDomNodeList top = root.childNodes();
        for (int i = 0; i < top.count(); ++i) {
            JZDomNode n = top.item(i);
            if (n.isElement() && n.toElement().tagName() == "dict") {
                root = n.toElement();
                break;
            }
        }
    }

    JZDomElement frames = elementAfterKey(root, "frames");
    if (frames.isNull())
        return false;
    JZDomNodeList kids = frames.childNodes();
    std::string name;
    for (int i = 0; i < kids.count(); ++i) {
        JZDomNode n = kids.item(i);
        if (!n.isElement())
            continue;
        JZDomElement e = n.toElement();
        if (e.tagName() == "key") {
            name = e.text();
        } else if (e.tagName() == "dict" && !name.empty()) {
            JZAnimFrame f;
            f.source = parseCGRect(elementAfterKey(e, "frame").text());

            const JZDomElement rotated = elementAfterKey(e, "rotated");
            f.rotated = !rotated.isNull() && rotated.tagName() == "true";

            const std::vector<int> size = parseInts(elementAfterKey(e, "sourceSize").text());
            if (size.size() >= 2) {
                f.sourceW = size[0];
                f.sourceH = size[1];
            }
            f.sourceColorRect = parseCGRect(elementAfterKey(e, "sourceColorRect").text());
            const std::vector<int> offset = parseInts(elementAfterKey(e, "offset").text());
            if (offset.size() >= 2) {
                f.offsetX = offset[0];
                f.offsetY = offset[1];
            }
            m_plistFrames[rel + "/" + name] = f;
            name.clear();
        }
    }

    JZDomElement meta = elementAfterKey(root, "metadata");
    const std::string tex = elementAfterKey(meta, "textureFileName").text();
    // textureFileName 是各 plist 自己写的名字, 可能重复或与 manifest key 撞名;
    // 加 atlasKey 前缀隔离命名空间, 避免两张不同图串到同一张位图。
    const std::string texKey = atlasKey + "|tex|" + (tex.empty() ? rel : tex);
    if (!m_pixmaps.count(texKey))
        m_pixmaps[texKey] = loadPixmap(def);
    if (!m_pixmaps[texKey].isNull())
        m_pixmaps[atlasKey] = m_pixmaps[texKey];
    return !m_pixmaps[texKey].isNull();
}

bool JZGameResourceManager::loadManifest(const std::string& file)
{
    std::string text;
    if (!readFile(file, text))
        return false;
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(text, root) || !root.isObject())
        return false;
    clear();
    m_pixDefs.clear();
    m_clipDefs.clear();
    m_actionDefs.clear();
    m_plistFiles.clear();
    m_animationFiles.clear();
    m_loadedAnimations.clear();
    m_manifestDir = dirOf(file);
    m_terrainPath = joinPath(m_manifestDir, jsonString(root, "terrain"));

    const Json::Value& textures = root["textures"];
    for (const std::string& key : textures.getMemberNames()) {
        PixDef def;
        def.file = joinPath(m_manifestDir, jsonString(textures[key], "file"));
        m_pixDefs[key] = def;
    }
    const Json::Value& atlases = root["atlases"];
    for (const std::string& key : atlases.getMemberNames()) {
        PixDef def;
        def.file = joinPath(m_manifestDir, jsonString(atlases[key], "texture"));
        m_pixDefs[key] = def;
        m_plistFiles[key] = joinPath(m_manifestDir, jsonString(atlases[key], "plist"));
    }

    // manifest 只做索引: 别名 -> 动画 JSON 路径。真正的 clip/loop/actionSet 在文件里。
    const Json::Value& animations = root["animations"];
    for (const std::string& alias : animations.getMemberNames()) {
        const Json::Value& v = animations[alias];
        const std::string rel = v.isString() ? v.asString() : jsonString(v, "file");
        if (!rel.empty())
            m_animationFiles[alias] = joinPath(m_manifestDir, rel);
    }
    return true;
}

bool JZGameResourceManager::loadAnimation(const std::string& alias)
{
    if (m_loadedAnimations.count(alias))
        return true;
    const auto it = m_animationFiles.find(alias);
    if (it == m_animationFiles.end())
        return false;

    const std::string animFile = it->second;
    std::string text;
    if (!readFile(animFile, text))
        return false;
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(text, root) || !root.isObject())
        return false;

    // 动画文件里的 texture/plist 都相对它自己所在目录, 不相对 manifest。
    const std::string animDir = dirOf(animFile);
    const std::string texRel = joinPath(animDir, jsonString(root, "texture"));
    const std::string plistRel = joinPath(animDir, jsonString(root, "plist"));
    const std::string atlasKey = animFile;
    PixDef pix;
    pix.file = texRel;
    m_pixDefs[atlasKey] = pix;
    m_plistFiles[atlasKey] = plistRel;
    if (!loadPlist(plistRel, atlasKey, pix))
        return false;

    const Json::Value& clips = root["clips"];
    for (const std::string& name : clips.getMemberNames()) {
        const Json::Value& v = clips[name];
        ClipDef def;
        def.atlas = atlasKey;
        def.texture = texRel;
        def.loop = v.isMember("loop") && v["loop"].asBool();
        def.duration = v.isMember("duration") && v["duration"].isNumeric()
                     ? v["duration"].asDouble() : 0.1;
        const Json::Value& frames = v["frames"];
        for (const Json::Value& f : frames) {
            std::string frame = f.isString() ? f.asString() : jsonString(f, "name");
            if (frame.empty())
                frame = jsonString(f, "frame");
            if (frame.empty())
                continue;
            double fd = 0.0;
            if (f.isObject()) {
                if (f.isMember("duration") && f["duration"].isNumeric())
                    fd = f["duration"].asDouble();
                else if (f.isMember("delay") && f["delay"].isNumeric())
                    fd = f["delay"].asDouble();
            }
            def.frames.push_back(frame);
            def.frameDurations.push_back(fd);
        }
        m_clipDefs[alias + "/" + name] = def;
    }

    const Json::Value& sets = root["actionSets"];
    for (const std::string& setName : sets.getMemberNames()) {
        std::map<std::string, ActionDef> actions;
        const Json::Value& v = sets[setName];
        for (const std::string& actionName : v.getMemberNames()) {
            const Json::Value& av = v[actionName];
            ActionDef def;
            def.clip = jsonString(av, "clip");
            const std::string qualified = alias + "/" + def.clip;
            if (m_clipDefs.count(qualified))
                def.clip = qualified;
            def.loopSpecified = av.isMember("loop");
            def.loop = def.loopSpecified && av["loop"].asBool();
            def.speed = av.isMember("speed") && av["speed"].isNumeric()
                      ? av["speed"].asDouble() : 1.0;
            const Json::Value& ev = av["events"];
            for (const std::string& frame : ev.getMemberNames())
                def.events[std::atoi(frame.c_str())] = ev[frame].asString();
            actions[actionName] = def;
        }
        m_actionDefs[alias + "/" + setName] = actions;
        if (setName == alias)
            m_actionDefs[alias] = actions;   // war 用短名 actions("sword_blue")
    }
    m_loadedAnimations.insert(alias);
    return true;
}

JZPixmap JZGameResourceManager::pixmap(const std::string& key)
{
    auto it = m_pixmaps.find(key);
    if (it != m_pixmaps.end())
        return it->second;

    const auto pit = m_pixDefs.find(key);
    if (pit == m_pixDefs.end())
        return JZPixmap();
    if (m_plistFiles.count(key)) {
        loadPlist(m_plistFiles[key], key, pit->second);
        auto found = m_pixmaps.find(key);
        return found == m_pixmaps.end() ? JZPixmap() : found->second;
    }
    JZPixmap p = loadPixmap(pit->second);
    m_pixmaps[key] = p;
    return p;
}

namespace {

void rgbToHsv(float r, float g, float b, float& h, float& s, float& v)
{
    const float mx = std::max(r, std::max(g, b));
    const float mn = std::min(r, std::min(g, b));
    v = mx;
    const float d = mx - mn;
    s = mx <= 0.0f ? 0.0f : d / mx;
    if (d <= 0.0f) {
        h = 0.0f;
        return;
    }
    if (mx == r)
        h = (g - b) / d + (g < b ? 6.0f : 0.0f);
    else if (mx == g)
        h = (b - r) / d + 2.0f;
    else
        h = (r - g) / d + 4.0f;
    h /= 6.0f;
}

void hsvToRgb(float h, float s, float v, float& r, float& g, float& b)
{
    const float i = std::floor(h * 6.0f);
    const float f = h * 6.0f - i;
    const float p = v * (1.0f - s);
    const float q = v * (1.0f - f * s);
    const float t = v * (1.0f - (1.0f - f) * s);
    switch ((int)i % 6) {
    case 0: r = v; g = t; b = p; break;
    case 1: r = q; g = v; b = p; break;
    case 2: r = p; g = v; b = t; break;
    case 3: r = p; g = q; b = v; break;
    case 4: r = t; g = p; b = v; break;
    default: r = v; g = p; b = q; break;
    }
}

} // namespace

JZPixmap JZGameResourceManager::pixmapTinted(const std::string& key, double hueDeltaDeg,
                                              double hueMinDeg, double hueMaxDeg)
{
    // 缓存键必须带上完整浮点参数: 只按 (key, delta) 存会串味, 四舍五入到整数
    // 又会让相近但不同的区间共用同一张图。17 位精度保证 double 往返唯一。
    std::ostringstream ss;
    ss << key << "|tint|" << std::setprecision(17)
       << hueDeltaDeg << '|' << hueMinDeg << '|' << hueMaxDeg;
    const std::string cacheKey = ss.str();
    auto cached = m_pixmaps.find(cacheKey);
    if (cached != m_pixmaps.end())
        return cached->second;

    // 源图取**缓存里的** pixmap (putPixmap 运行期注入的也认), 不再回读文件,
    // 否则运行期注入的位图会被忽略。
    JZPixmap src = pixmap(key);
    if (src.isNull())
        return JZPixmap();
    const auto data = src.data();
    if (!data || !data->pixels())
        return src;

    const int w = data->width();
    const int h = data->height();
    std::vector<uint8_t> px((size_t)w * (size_t)h * 4);
    std::memcpy(px.data(), data->pixels(), px.size());

    for (size_t i = 0, n = (size_t)w * (size_t)h; i < n; ++i) {
        uint8_t* p = px.data() + i * 4;    // 32bppPARGB: B,G,R,A 且 RGB 已预乘 alpha
        const float a = p[3] / 255.0f;
        if (a <= 0.0f)
            continue;
        // 预乘色先还原成直通色再做色相旋转 (直接转预乘值会偏暗/偏色), 染完乘回去。
        float r = std::min(p[2] / 255.0f / a, 1.0f);
        float g = std::min(p[1] / 255.0f / a, 1.0f);
        float b = std::min(p[0] / 255.0f / a, 1.0f);
        float hue = 0, s = 0, v = 0;
        rgbToHsv(r, g, b, hue, s, v);
        const double hdeg = hue * 360.0;
        // 只染目标色相区间且颜色足够鲜艳的像素, 皮肤/木/铁保持原样
        if (s > 0.12f && hdeg >= hueMinDeg && hdeg <= hueMaxDeg) {
            const double nh = std::fmod(hdeg + hueDeltaDeg + 360.0, 360.0);
            hsvToRgb((float)(nh / 360.0), s, v, r, g, b);
            p[0] = (uint8_t)std::lround(std::min(b * a, 1.0f) * 255.0f);
            p[1] = (uint8_t)std::lround(std::min(g * a, 1.0f) * 255.0f);
            p[2] = (uint8_t)std::lround(std::min(r * a, 1.0f) * 255.0f);
        }
    }

    auto outData = std::make_shared<JZPixmapData>();
    outData->setPixels(w, h, std::move(px));
    JZPixmap out = JZPixmap::fromData(outData);
    m_pixmaps[cacheKey] = out;
    return out;
}

JZPixmap JZGameResourceManager::buildClipTexture(const ClipDef& def) const
{
    if (!def.atlas.empty())
        return m_pixmaps.count(def.atlas) ? m_pixmaps.at(def.atlas) : JZPixmap();
    return m_pixmaps.count(def.texture) ? m_pixmaps.at(def.texture) : JZPixmap();
}

std::shared_ptr<const JZAnimClip> JZGameResourceManager::clip(const std::string& key)
{
    auto it = m_clips.find(key);
    if (it != m_clips.end())
        return it->second;

    // 限定名 "别名/帧组": 第一次用到时加载对应动画文件。
    const size_t slash = key.find('/');
    if (slash != std::string::npos) {
        const std::string alias = key.substr(0, slash);
        if (m_animationFiles.count(alias) && !m_loadedAnimations.count(alias))
            loadAnimation(alias);
    }
    const auto itDef = m_clipDefs.find(key);
    if (itDef == m_clipDefs.end())
        return nullptr;

    ClipDef def = itDef->second;
    if (!def.atlas.empty() && !m_plistFiles.count(def.atlas))
        return nullptr;
    if (!def.atlas.empty() && !m_pixmaps.count(def.atlas))
        loadPlist(m_plistFiles[def.atlas], def.atlas, m_pixDefs[def.atlas]);
    if (!def.atlas.empty() && !def.frames.empty() && !m_pixmaps.count(def.atlas))
        return nullptr;
    if (def.atlas.empty() && !m_pixmaps.count(def.texture))
        pixmap(def.texture);

    JZAnimClip c;
    c.texture = buildClipTexture(def);
    if (c.texture.isNull())
        return nullptr;
    c.loop = def.loop;

    if (!def.atlas.empty()) {
        for (size_t i = 0; i < def.frames.size(); ++i) {
            const std::string key = m_plistFiles[def.atlas] + "/" + def.frames[i];
            if (!m_plistFrames.count(key))
                continue;
            JZAnimFrame f = m_plistFrames[key];
            const double fd = i < def.frameDurations.size() ? def.frameDurations[i] : 0.0;
            f.duration = fd > 0 ? fd : def.duration;
            c.frames.push_back(f);
        }
    } else if (def.frameW > 0 && def.frameH > 0 && def.count > 0) {
        c = JZAnimClip::fromGrid(c.texture, def.frameW, def.frameH,
                                 def.count, def.duration, def.loop);
    }
    if (c.isEmpty())
        return nullptr;

    std::shared_ptr<const JZAnimClip> out(new JZAnimClip(c));
    m_clips[key] = out;
    return out;
}

std::shared_ptr<const JZSpriteActionSet> JZGameResourceManager::actions(const std::string& key)
{
    auto it = m_actionSets.find(key);
    if (it != m_actionSets.end())
        return it->second;
    // v2: 短名就是 manifest 里的动画别名, 第一次用到才读那个动画文件。
    if (m_actionDefs.find(key) == m_actionDefs.end() && m_animationFiles.count(key))
        loadAnimation(key);
    const auto itDef = m_actionDefs.find(key);
    if (itDef == m_actionDefs.end())
        return nullptr;

    JZSpriteActionSet set;
    for (const auto& pair : itDef->second) {
        const ActionDef& def = pair.second;
        JZSpriteAction a;
        a.name = pair.first;
        a.clip = clip(def.clip);
        // 动作没写 loop 就跟随它引用的 clip; clip 也没有则按 false。
        a.loop = def.loopSpecified ? def.loop : (a.clip ? a.clip->loop : false);
        a.speed = def.speed;
        a.events = def.events;
        if (!a.clip)
            continue;
        // loop/speed 是播放参数, 存到 clip 的副本上 (clip 本身是共享数据)。
        if (a.loop != a.clip->loop || a.speed != 1.0) {
            JZAnimClip adjusted = *a.clip;
            adjusted.loop = a.loop;
            a.clip.reset(new JZAnimClip(adjusted));
        }
        set.add(a);
    }
    std::shared_ptr<const JZSpriteActionSet> out(new JZSpriteActionSet(set));
    m_actionSets[key] = out;
    return out;
}

std::vector<std::string> JZGameResourceManager::invalidateForTexture(const std::string& key)
{
    // pixmap / clip / action 的 key 是三套命名空间, 不能直接拿同一个 key 去 erase。
    // 先找出所有引用这张纹理/图集的 clip, 再连带失效用到它们的 action。
    std::vector<std::string> affectedClips;
    for (const auto& pair : m_clipDefs) {
        if (pair.second.atlas == key || pair.second.texture == key) {
            affectedClips.push_back(pair.first);
            m_clips.erase(pair.first);
        }
    }
    for (auto it = m_actionSets.begin(); it != m_actionSets.end();) {
        const auto found = m_actionDefs.find(it->first);
        bool uses = false;
        if (found != m_actionDefs.end()) {
            for (const auto& action : found->second) {
                if (std::find(affectedClips.begin(), affectedClips.end(),
                              action.second.clip) != affectedClips.end()) {
                    uses = true;
                    break;
                }
            }
        }
        if (uses)
            it = m_actionSets.erase(it);
        else
            ++it;
    }
    return affectedClips;
}

void JZGameResourceManager::putPixmap(const std::string& key, const JZPixmap& p)
{
    m_pixmaps[key] = p;
    invalidateForTexture(key);   // 运行期换纹理后, 旧 clip/action 缓存必须重建
}

void JZGameResourceManager::reload(const std::string& key)
{
    m_pixmaps.erase(key);
    for (auto it = m_pixmaps.begin(); it != m_pixmaps.end();) {
        if (it->first.find(key + "|tint|") == 0)
            it = m_pixmaps.erase(it);
        else
            ++it;
    }
    if (m_plistFiles.count(key)) {
        const std::string prefix = m_plistFiles[key] + "/";
        for (auto it = m_plistFrames.begin(); it != m_plistFrames.end();) {
            if (it->first.compare(0, prefix.size(), prefix) == 0)
                it = m_plistFrames.erase(it);
            else
                ++it;
        }
    }

    const std::vector<std::string> affectedClips = invalidateForTexture(key);
    pixmap(key);
    for (const std::string& clipKey : affectedClips)
        clip(clipKey);
}

void JZGameResourceManager::clear()
{
    m_pixmaps.clear();
    m_plistFrames.clear();
    m_clips.clear();
    m_actionSets.clear();
    m_animationFiles.clear();
    m_loadedAnimations.clear();
    m_manifestDir.clear();
    m_terrainPath.clear();
}
