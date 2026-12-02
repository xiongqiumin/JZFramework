// =============================================================================
// 浏览器(WASM)侧缺口的两个入口
//
// 1) jzRenderLayerToImage: Windows 下由 JZD2DBackend 用 WIC 位图做离屏合成
//    (JZPainter(JZImage&) -> 渲染层 -> 读回像素)。Canvas2D 后端目前只有
//    "C++ 任务 -> canvas" 单向通路, 读回要 getImageData, 还没实现 ——
//    所以 wasm 下这条路径直接报"不支持", 别静默出空图。
//    要支持时在 JZCanvas2DBackend 里加 readPixels(canvas -> RGBA) 即可。
//
// 2) jzres_emoji_init: 表情图片由 .qrc 生成的静态库提供(Windows 构建里是
//    JZWidget_emoji_resources), wasm 构建不把那份资源打进来, 这里给空实现。
// =============================================================================
#if defined(__EMSCRIPTEN__)

#include "JZRenderBackend.h"
#include "JZImage.h"
#include "JZDebug.h"

bool jzRenderLayerToImage(JZImage &image, JZLayer *layer, float scale)
{
    (void)image;
    (void)layer;
    (void)scale;
    jzWarning() << "jzRenderLayerToImage: 浏览器环境尚未实现(请直接画到窗口 device)";
    return false;
}

// ⚠ 返回 int(与资源库生成的签名一致), 不是 void
int jzres_emoji_init()
{
    // 没有表情资源包: emoji 走普通文本绘制
    return 0;
}

#endif  // __EMSCRIPTEN__
