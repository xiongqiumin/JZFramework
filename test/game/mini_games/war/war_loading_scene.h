#ifndef WAR_LOADING_SCENE_H_
#define WAR_LOADING_SCENE_H_

#include "JZGameScene.h"

#include <functional>

class WarScene;

// war 素材加载画面: 分步驱动 WarScene::loadNextStep(), 每步之间让进度条画出来,
// 全部完成后把自己替换成 WarScene (不留在场景栈里)。
class WarLoadingScene : public JZGameScene
{
public:
    // factory 负责创建并配置 WarScene (auto/war-env/shot 等)。
    explicit WarLoadingScene(std::function<WarScene*()> factory);
    ~WarLoadingScene() override;

    void onShow() override;
    void update(double dt) override;
    void renderBackground(JZPainter* p) override;

private:
    void loadNext();

    std::function<WarScene*()> m_factory;
    WarScene* m_war = nullptr;
    int m_step = 0;         // 已完成步数
    double m_elapsed = 0;
    bool m_done = false;
};

#endif // WAR_LOADING_SCENE_H_
