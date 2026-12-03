// =============================================================================
// Android 侧缺口的两个入口 (与 browser/JZRenderOpsBrowser.cpp 同构)
//
// 1) jzRenderLayerToImage: Windows 下由 JZD2DBackend 用 WIC 位图做离屏合成。
//    Android 的 JZAndroidRenderBackend 目前只有占位实现, 这条路尚未打通 ——
//    先返回 false, 别静默出空图。落地时可用 Skia Bitmap 后端或软光栅补上。
//
// 2) jzres_emoji_init: 表情图片由 .qrc 生成的静态库提供(Windows 构建里是
//    JZWidget_emoji_resources), Android 分支先不把那份资源打进来, 这里给空实现。
// =============================================================================
#if defined(__ANDROID__)

#include "JZRenderBackend.h"
#include "JZImage.h"

bool jzRenderLayerToImage(JZImage& image, JZLayer* layer, float scale)
{
    (void)image;
    (void)layer;
    (void)scale;
    return false;
}

// 返回 int(与资源库生成的签名一致), 不是 void
int jzres_emoji_init()
{
    return 0;
}

#endif // __ANDROID__
