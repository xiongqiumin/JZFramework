// 资源管理器 + 命名播放项自检: manifest / plist(旋转+裁剪) / 帧事件 / 打断丢弃旧事件。
#include "JZGameResourceManager.h"
#include "JZSprite.h"
#include "JZSpriteItems.h"
#include "JZAnimatedSprite.h"
#include "JZBrush.h"
#include "JZColor.h"
#include "JZImage.h"
#include "JZPainter.h"
#include "JZPlatform.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

void writeText(const std::string& file, const std::string& text)
{
    std::ofstream f(file.c_str(), std::ios::binary);
    f.write(text.data(), (std::streamsize)text.size());
}

JZColor pixel(const JZImage& img, int x, int y)
{
    const auto data = img.data();
    const uint8_t* p = data->pixels() + ((size_t)y * img.width() + x) * 4;
    return JZColor(p[0], p[1], p[2], p[3]);
}

} // namespace

int test_game_resource_action()
{
    const std::string dir = JZPlatform::applicationDirPath() + "/";
    const std::string atlas = dir + "ra_test_atlas.png";
    const std::string plist = dir + "ra_test.plist";
    const std::string manifest = dir + "ra_test_manifest.json";
    const std::string animation = dir + "ra_test_animation.json";
    const std::string rotPng = dir + "ra_test_rot.png";

    {
        JZImage img = JZImage::create(32, 16);
        {
            JZPainter p(img);
            p.fillRect(0, 0, 16, 16, JZColor(200, 60, 60));
            p.fillRect(16, 0, 16, 16, JZColor(60, 200, 60));
        }
        img.save(atlas);
    }

    // rot: 左半红/右半蓝, rotated=true -> 绘制后红应在左、蓝在右。
    {
        JZImage img = JZImage::create(16, 16);
        {
            JZPainter p(img);
            p.fillRect(0, 0, 8, 16, JZColor(220, 40, 40));
            p.fillRect(8, 0, 8, 16, JZColor(40, 80, 220));
        }
        img.save(rotPng);
    }

    writeText(plist,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>\n"
        "<key>frames</key><dict>\n"
        "<key>walk_0</key><dict><key>frame</key><string>{{0,0},{16,16}}</string></dict>\n"
        "<key>walk_1</key><dict><key>frame</key><string>{{16,0},{16,16}}</string></dict>\n"
        "<key>rot</key><dict>"
        "<key>frame</key><string>{{0,0},{16,16}}</string>"
        "<key>rotated</key><true/>"
        "<key>sourceSize</key><string>{16,16}</string>"
        "<key>sourceColorRect</key><string>{{0,0},{16,16}}</string>"
        "<key>offset</key><string>{0,0}</string></dict>\n"
        "<key>trim</key><dict>"
        "<key>frame</key><string>{{16,0},{8,16}}</string>"
        "<key>rotated</key><false/>"
        "<key>sourceSize</key><string>{16,16}</string>"
        "<key>sourceColorRect</key><string>{{8,0},{8,16}}</string>"
        "<key>offset</key><string>{4,0}</string></dict>\n"
        "</dict>\n"
        "<key>metadata</key><dict>"
        "<key>textureFileName</key><string>ra_test_atlas.png</string>"
        "</dict></dict></plist>\n");

    writeText(manifest,
        "{\"version\":2,\"atlases\":{\"sheet\":{\"texture\":\"ra_test_atlas.png\","
        "\"plist\":\"ra_test.plist\"}},"
        "\"animations\":{\"hero\":\"ra_test_animation.json\"}}");
    writeText(animation,
        "{\"texture\":\"ra_test_atlas.png\",\"plist\":\"ra_test.plist\","
        "\"clips\":{"
        "\"walk\":{\"frames\":[\"walk_0\",\"walk_1\"],\"duration\":1.0,\"loop\":true},"
        "\"die\":{\"frames\":[\"walk_1\"],\"duration\":1.0,\"loop\":false},"
        "\"rot\":{\"frames\":[\"rot\"],\"duration\":1.0},"
        "\"trim\":{\"frames\":[\"trim\"],\"duration\":1.0},"
        "\"mixed\":{\"frames\":[\"walk_0\","
        "{\"name\":\"walk_1\",\"duration\":0.25},"
        "{\"frame\":\"walk_0\",\"delay\":0.4}],"
        "\"duration\":1.0,\"loop\":false}},"
        "\"actionSets\":{\"hero\":{"
        "\"attack\":{\"clip\":\"walk\",\"events\":{\"1\":\"hit\"}},"
        "\"die\":{\"clip\":\"die\"},"
        "\"stop\":{\"clip\":\"walk\",\"loop\":false},"
        "\"mixed\":{\"clip\":\"mixed\"}}}}");

    JZGameResourceManager manager;
    JZGameResourceManager* res = &manager;
    check(res->loadManifest(manifest), "manifest loads");
    const auto pixmapNames = res->pixmapNameList();
    const auto clipNames = res->clipNameList();
    const auto actionSetNames = res->actionSetNameList();
    check(std::find(pixmapNames.begin(), pixmapNames.end(), "sheet") != pixmapNames.end(),
          "pixmapNameList lists pixmap keys");
    check(std::find(clipNames.begin(), clipNames.end(), "hero/walk") != clipNames.end(),
          "clipNameList lists clips from lazily loaded animations");
    check(std::find(actionSetNames.begin(), actionSetNames.end(), "hero") != actionSetNames.end(),
          "actionSetNameList lists action sets");
    const JZPixmap tex = res->pixmap("sheet");
    check(!tex.isNull() && tex.width() == 32, "plist atlas texture loads");
    auto clip = res->clip("hero/walk");
    check(clip && clip->frameCount() == 2, "plist frames become a clip");
    check(clip->frames[1].source == JZRect(16, 0, 16, 16), "plist frame rect is exact");

    auto mixed = res->clip("hero/mixed");
    check(mixed && mixed->frameCount() == 3, "mixed frame formats produce a clip");
    check(mixed && mixed->frames[0].duration == 1.0 &&
          mixed->frames[1].duration == 0.25 &&
          mixed->frames[2].duration == 0.4,
          "per-frame duration overrides clip default (duration/delay keys)");

    auto rotClip = res->clip("hero/rot");
    check(rotClip && rotClip->frameCount() == 1 && rotClip->frames[0].rotated,
          "rotated flag is parsed");
    auto trimClip = res->clip("hero/trim");
    check(trimClip && trimClip->frameCount() == 1 &&
          trimClip->frames[0].sourceW == 16 &&
          trimClip->frames[0].sourceColorRect == JZRect(8, 0, 8, 16) &&
          trimClip->frames[0].offsetX == 4,
          "trim metadata is parsed");

    // 渲染验证: rotated 帧红在左、trim 帧绿色落在右半边。
    JZPixmap rotPix = JZPixmap::fromImage(JZImage(rotPng));
    JZAnimClip rotData = *rotClip;
    rotData.texture = rotPix;
    JZAnimatedSprite drawn;
    drawn.width = drawn.height = 16;
    drawn.x = drawn.y = 32;
    drawn.setAnimation(&rotData, false);
    {
        JZImage canvas = JZImage::create(64, 64);
        {
            JZPainter p(canvas);
            drawn.draw(&p);
        }
        // 逆时针转 90°: 原图右半(蓝)落到上边, 左半(红)落到下边。
        const JZColor top = pixel(canvas, 32, 27);
        const JZColor bottom = pixel(canvas, 32, 37);
        check(top.blue() > top.red() && bottom.red() > bottom.blue(),
              "rotated frame renders with correct orientation");
    }
    {
        JZImage canvas = JZImage::create(64, 64);
        {
            JZPainter p(canvas);
            JZAnimatedSprite t;
            t.width = t.height = 16;
            t.x = t.y = 32;
            t.setAnimation(trimClip, false);
            t.draw(&p);
        }
        const JZColor left = pixel(canvas, 27, 32);
        const JZColor right = pixel(canvas, 37, 32);
        check(right.green() > right.red() && left.red() < 100,
              "trimmed frame keeps its offset inside the full sprite box");
    }

    // flipX: 左红右蓝的图, 镜像后应左蓝右红, 且锚点(中心)位置不变。
    {
        JZAnimClip mirrorClip;
        mirrorClip.texture = rotPix;
        JZAnimFrame mf;
        mf.source = JZRect(0, 0, 16, 16);
        mirrorClip.frames.push_back(mf);

        JZImage canvas = JZImage::create(64, 64);
        {
            JZPainter p(canvas);
            JZAnimatedSprite m;
            m.width = m.height = 16;
            m.x = m.y = 32;
            m.flipX = true;
            m.setAnimation(&mirrorClip, false);
            m.draw(&p);
        }
        const JZColor left = pixel(canvas, 27, 32);
        const JZColor right = pixel(canvas, 37, 32);
        check(left.blue() > left.red() && right.red() > right.blue(),
              "flipX mirrors the sprite horizontally");
        const JZRectF b = [] {
            JZRectSprite m;
            m.width = m.height = 16;
            m.x = m.y = 32;
            m.flipX = true;
            return m.body();
        }();
        check(b.x() == 24 && b.width() == 16, "flipX keeps the centered anchor in place");
    }

    auto actions = res->actions("hero");
    check(actions && actions->find("attack") && actions->find("die"),
          "action set built from manifest");

    JZAnimatedSprite hero;
    hero.setActionSet(actions);
    check(hero.playAction("attack"), "playAction by name works");
    check(hero.currentAction() == "attack", "current action name tracks");

    int hits = 0, finished = 0;
    hero.setActionEventCallback([&](const std::string& ev, int) {
        if (ev == "hit") ++hits;
    });
    hero.setActionFinishedCallback([&](const std::string& name) {
        if (name == "die") ++finished;
    });

    hero.advance(1.1);
    check(hits == 1, "attack hit frame fires once");

    check(hero.playAction("die"), "die interrupts attack");
    hero.advance(1.1);
    check(hits == 1, "stale attack event is dropped after switch");
    check(finished == 1, "die completion fires once");
    check(hero.isActionFinished(), "action finished flag set");

    JZAnimatedSprite stopSprite;
    stopSprite.setActionSet(actions);
    check(stopSprite.playAction("stop"), "loop override action plays");
    stopSprite.advance(2.2);
    check(stopSprite.isActionFinished(), "action loop:false overrides looping clip");

    JZAnimatedSprite mixedSprite;
    mixedSprite.setActionSet(actions);
    int mixedFinished = 0;
    mixedSprite.setActionFinishedCallback([&](const std::string& name) {
        if (name == "mixed") ++mixedFinished;
    });
    check(mixedSprite.playAction("mixed"), "mixed action plays");
    mixedSprite.advance(1.1);
    check(mixedFinished == 0, "mixed clip stays on frame 1 for its own duration");
    mixedSprite.advance(0.3);
    check(mixedFinished == 0, "mixed clip stays on frame 2 for its own duration");
    mixedSprite.advance(0.3);
    check(mixedFinished == 1, "mixed clip ends at the sum of per-frame durations");

    std::printf("resource_action_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
