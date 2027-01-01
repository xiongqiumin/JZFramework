# JZWidget 平台支持:
#   · Windows     : Direct2D 渲染后端 + JZWin32WindowBackend(真窗口), 见下方主源列表;
#   · WASM/浏览器 : Canvas2D 渲染后端 + JZBrowserWindowBackend(见 browser/), 走 EMSCRIPTEN 分支;
#   · Android     : JZAndroidRenderBackend + JZAndroidWindowBackend(见 android/), 走 ANDROID 分支
#                   (与 WASM 共用下面这份源列表; 手势在 Java 侧识别后经 JNI 投递, 见 JZGestureEvent);
#   · 其它平台    : 暂不编译此模块。
# 浏览器(WASM) 与 Android 共用同一份源列表: 两者都是"业务线程 + UI/主线程回放"模型,
# 控件树 / 绘制任务 / 事件 / 布局 / 动画 完全一致, 差异只在平台后端(见本段末尾的内层 if)。
if(EMSCRIPTEN OR ANDROID)
    # ---- 浏览器 (WASM) 平台 ----
    # 渲染 = Canvas2D (把 JZDrawTask 回放到 canvas 2D 上下文), 窗口 = canvas + 透明 textarea
    # (输入法交给浏览器, composition 事件翻成 JZImeEvent), 重绘 = requestAnimationFrame。
    #
    # 现状: 整棵控件树 + 全部控件都已纳入本分支(与 Windows 主列表一一对应), 只排除三处:
    #   · windows/ 下两个后端 (Direct2D / Win32 窗口) —— 浏览器换 browser/ 的后端;
    #   · JZScreen.cpp —— 显示器枚举/抓屏, 浏览器版是 browser/JZScreenBrowser.cpp;
    #   · JZUiMcpTools.cpp —— 依赖 JZMcpServer 模块(wasm 不编)。
    # 平台差异都收在源文件内部的 #if 分支里(见各文件注释):
    #   IME 组字窗/候选窗 -> 交给代理 textarea; 剪贴板 -> 待接 navigator.clipboard(现为空);
    #   文件对话框 -> 空实现(返回"取消"); 键码统一用 JZKey::Key_*(不再引 windows.h)。
    # 多线程(-pthread)时: 业务线程的后端是 JZMainThreadRenderBackend —— render() 里
    # 把 JZLayer 交给主线程的 JZCanvas2DBackend 回放并**同步等待**, 不做 drawList 序列化。
    # 平台无关的那批(控件树/绘制任务/事件/布局/动画/窗口壳): 它们内部只调后端接口,
    # 没有一处 Win32。仍带 Win32 实现的文件先不放进来(JZScreen 显示器枚举/抓屏、
    # JZAbstractTextEdit 的 IMM、菜单/下拉弹出窗、系统对话框、打印、Direct2D 后端),
    # 逐个处理完再加 —— 每加一批都要求"能编过"。
    set(JZ_WASM_CORE_SOURCES
        JZColor.h           JZColor.cpp
        JZDrawTask.h        JZDrawTask.cpp
        JZLayer.h           JZLayer.cpp
        JZSize.h            JZSize.cpp
        JZPoint.h           JZPoint.cpp
        JZPointF.h          JZPointF.cpp
        JZRect.h            JZRect.cpp
        JZRectF.h           JZRectF.cpp
        JZKeyEvent.h        JZKeyEvent.cpp
        JZKeySequence.h     JZKeySequence.cpp
        JZImeEvent.h        JZImeEvent.cpp
        JZMouseEvent.h      JZMouseEvent.cpp
        JZGestureEvent.h    JZGestureEvent.cpp
        JZPainterEvent.h    JZPainterEvent.cpp
        JZResizeEvent.h     JZResizeEvent.cpp
        JZShowEvent.h       JZShowEvent.cpp
        JZHideEvent.h       JZHideEvent.cpp
        JZCloseEvent.h      JZCloseEvent.cpp
        JZDragEvent.h       JZDragEvent.cpp
        JZMimeData.h        JZMimeData.cpp
        JZRenderBackend.h
        JZPainter.h         JZPainter.cpp
        JZStylePainter.h    JZStylePainter.cpp
        JZLayout.h          JZLayout.cpp
        JZWidget.h          JZWidget.cpp
        JZWindow.h          JZWindow.cpp
        JZWindowBackend.h
        # JZWidget.cpp 直接用到这三者(动作/样式表/设备渲染转发), 都是纯逻辑
        JZAction.h              JZAction.cpp
        JZStyleSheetParser.h    JZStyleSheetParser.cpp
        JZDisplayDevice.h       JZDisplayDevice.cpp
        JZRenderDevice.h        JZRenderDevice.cpp
        # 图像: stb 实现(跨平台), 绘制/纹理/抓图都要它
        JZImage.h               JZImage.cpp
        JZStbImage.cpp
        # 笔/刷/字体/样式表/像素图: 纯数据对象
        JZPen.h                 JZPen.cpp
        JZBrush.h               JZBrush.cpp
        JZFont.h                JZFont.cpp
        JZStyleSet.h            JZStyleSet.cpp
        # JZPixmap: 对外只读的显示位图; 像素载体与格式是平台私有的
        #   (windows|android|browser/JZPixmap*.cpp 各一份, 三平台共用 JZPixmapInternal 的换算)
        JZPixmap.h              JZPixmap.cpp
        JZPixmapInternal.h      JZPixmapInternal.cpp
        # 窗口宿主开关 + 表情切分
        JZWindowHost.h          JZWindowHost.cpp
        JZEmoji.h               JZEmoji.cpp
        JZEmojiImageMap.h       JZEmojiImageMap.cpp
        JZTextEmoji.h           JZTextEmoji.cpp
        JZMenu.h                JZMenu.cpp
        # 字体度量门面(估算兜底) + 图片解码(stb) + SVG
        JZFontMetrics.h         JZFontMetrics.cpp
        JZImageReader.h         JZImageReader.cpp
        JZSvg.h                 JZSvg.cpp
        # 屏幕/离屏合成入口是平台相关的, 见本段末尾的内层 if
    )
    convert_to_abs_paths(JZ_WASM_CORE_SOURCES)
    target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZ_WASM_CORE_SOURCES})

    # ---- 控件层: 与 Windows 主列表逐项对应(顺序也照抄, 便于对照维护) ----
    # 这些控件本身没有一处 Win32 调用: 窗口/弹层/菜单都走 JZWindow 后端,
    # 键码/屏幕尺寸走 JZKey / JZScreen, 系统对话框见 JZFileDialog 的平台分支。
    set(JZ_WASM_WIDGET_SOURCES
        JZAbstractAnimation.h   JZAbstractAnimation.cpp
        JZPropertyAnimation.h   JZPropertyAnimation.cpp
        JZAnimationGroup.h      JZAnimationGroup.cpp
        JZPushButton.h          JZPushButton.cpp
        JZLabel.h               JZLabel.cpp
        JZImageLabel.h          JZImageLabel.cpp
        JZImageWriter.h         JZImageWriter.cpp
        JZMainWindow.h          JZMainWindow.cpp
        JZChart.h               JZChart.cpp
        JZDialog.h              JZDialog.cpp
        JZMessageBox.h          JZMessageBox.cpp
        JZStackedWidget.h       JZStackedWidget.cpp
        JZTabWidget.h           JZTabWidget.cpp
        JZAiDriver.h            JZAiDriver.cpp
        JZScrollArea.h          JZScrollArea.cpp
        JZAbstractViewWidget.h  JZAbstractViewWidget.cpp
        JZListWidget.h          JZListWidget.cpp
        JZSlider.h              JZSlider.cpp
        JZSpinBox.h             JZSpinBox.cpp
        JZScrollBar.h           JZScrollBar.cpp
        JZGroupBox.h            JZGroupBox.cpp
        JZSplitter.h            JZSplitter.cpp
        JZProgressBar.h         JZProgressBar.cpp
        JZSwitch.h              JZSwitch.cpp
        JZCheckbox.h            JZCheckbox.cpp
        JZRadioButton.h         JZRadioButton.cpp
        JZButtonGroup.h         JZButtonGroup.cpp
        JZComboBox.h            JZComboBox.cpp
        JZUndoStack.h           JZUndoStack.cpp
        JZTextImageMap.h        JZTextImageMap.cpp
        JZAbstractTextEdit.h    JZAbstractTextEdit.cpp
        JZLineEdit.h            JZLineEdit.cpp
        JZTextEdit.h            JZTextEdit.cpp
        JZTableWidget.h         JZTableWidget.cpp
        JZTreeWidget.h          JZTreeWidget.cpp
        JZMenuBar.h             JZMenuBar.cpp
        # 系统集成: Windows 走 shell/打印/文件对话框, 浏览器走文件内 #if 分支
        JZDesktopServices.h     JZDesktopServices.cpp
        JZPrinter.h             JZPrinter.cpp
        JZFileDialog.h          JZFileDialog.cpp
        JZDateEdit.h            JZDateEdit.cpp
        JZDoubleSpinBox.h       JZDoubleSpinBox.cpp
        # .ui 的解析/方言 + C++ 建控件(与 Windows 分支同一套)
        JZUiParser.h            JZUiParser.cpp
        JZUiLoader.h            JZUiLoader.cpp
        JZUiCppGen.h            JZUiCppGen.cpp
    )
    convert_to_abs_paths(JZ_WASM_WIDGET_SOURCES)
    target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZ_WASM_WIDGET_SOURCES})

    # ---- 平台后端 (两者同构: 业务线程 + UI/主线程回放) ----
    if(EMSCRIPTEN)
        set(JZ_PLATFORM_SOURCES
            browser/JZCanvas2DBackend.h
            browser/JZCanvas2DBackend.cpp
            browser/JZMainThreadRenderBackend.h
            browser/JZMainThreadRenderBackend.cpp
            browser/JZBrowserWindowBackend.h
            browser/JZBrowserWindowBackend.cpp
            # 字体度量: Canvas TextMetrics -> JZFontMetrics(对称 Windows 的 D2DFontEngine)
            browser/JZCanvas2DFontEngine.h
            browser/JZCanvas2DFontEngine.cpp
            # 屏幕: 浏览器版(屏幕 = 页面指定区域/视口), 离屏合成与表情资源的 wasm 入口
            browser/JZScreenBrowser.cpp
            browser/JZRenderOpsBrowser.cpp
            # JZPixmap 的浏览器实现(像素载体/格式只在这个文件里)
            browser/JZPixmapBrowser.cpp
        )
        # ⚠ 不嵌 emoji 图集(Twemoji PNG): 浏览器 Canvas2D 的 fillText 直接画系统彩色 emoji,
        #   JZEmojiImageMap 在 __EMSCRIPTEN__ 下恒返回"没这张图", 绘制走字体降级(见该 .cpp)。
        #   省下 ~470KB 资源 + 每条 emoji 的解码/缩放缓存; Windows 分支仍保留图集
        #   (D2D 1.0 画不出彩色字形, 要直画需换 D2D 1.1 DeviceContext + ENABLE_COLOR_FONT)。
    else()
        # ---- Android: JNI 桥 + UI 线程 Canvas2D 回放 ----
        # 多窗口: handle 注册表(对称 wasm 的 backendOf), 每只 JZWindow 一只 JZSurfaceView;
        #   输入/渲染都按 handle 路由, Java 侧 JZActivity 用 FrameLayout 管 z-order。
        # Java 桥源码在 android/java/com/jz/framework/*.java, 由 Android 工程编译(见 cmake/android.cmake)。
        set(JZ_PLATFORM_SOURCES
            android/JZAndroidWindowBackend.h
            android/JZAndroidWindowBackend.cpp
            android/JZAndroidRenderBackend.h
            android/JZAndroidRenderBackend.cpp
            android/JZAndroidMainThreadRenderBackend.h
            android/JZAndroidMainThreadRenderBackend.cpp
            android/JZAndroidJni.h
            android/JZAndroidJni.cpp
            android/JZAndroidJniNative.cpp
            android/JZAndroidRenderSync.h
            android/JZScreenAndroid.cpp
            android/JZRenderOpsAndroid.cpp
            # 字体度量: Java Paint.measureText -> JZFontMetrics(对称 wasm 的 Canvas TextMetrics)
            android/JZAndroidFontEngine.h
            android/JZAndroidFontEngine.cpp
            # JZPixmap 的 Android 实现(像素载体/格式只在这个文件里)
            android/JZPixmapAndroid.cpp
        )
        # Android 仍需要内置 emoji 图集: Java 侧 Canvas 画彩色 emoji 尚未验证,
        # 先用与 Windows 同一份资源(JZEmojiImageMap 的"跳过图集"分支只对 __EMSCRIPTEN__)。
        jz_add_resources(JZWidget_emoji_resources ${CMAKE_CURRENT_LIST_DIR}/assets/emoji/emoji.qrc)
        target_link_libraries(${JZ_MODULE_TARGET} PUBLIC JZWidget_emoji_resources)
    endif()
    convert_to_abs_paths(JZ_PLATFORM_SOURCES)
    target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZ_PLATFORM_SOURCES})
    target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")

    if(EMSCRIPTEN)
        # 前端桥: 页面里必须先加载这两个 JS, 再加载 wasm 产物(顺序任意, 二者互不依赖)。
        set(JZ_BROWSER_WEB_DIR "${CMAKE_BINARY_DIR}/web")
        add_custom_target(JZWidget_web_bridge
            COMMAND ${CMAKE_COMMAND} -E make_directory "${JZ_BROWSER_WEB_DIR}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${CMAKE_CURRENT_LIST_DIR}/browser/jz_canvas2d_bridge.js"
                    "${CMAKE_CURRENT_LIST_DIR}/browser/jz_browser_bridge.js"
                    "${JZ_BROWSER_WEB_DIR}/"
            COMMENT "[JZWidget] 拷贝浏览器桥 (JZCanvas2D / JZBrowser) 到 web/")
        add_dependencies(${JZ_MODULE_TARGET} JZWidget_web_bridge)
        message(STATUS "[JZWidget] EMSCRIPTEN -> Canvas2D backend + browser window backend")
    else()
        message(STATUS "[JZWidget] ANDROID -> JNI bridge + UI-thread Canvas2D backend (android/)")
    endif()
    return()
endif()

# ---------------------------------------------------------------------------
# Linux / headless 分支 (本机 g++/clang 直接构建; 交叉/安卓/wasm 都在上面 return)
#
# 与 Windows 主列表同一套公共源 (控件树/绘制任务/事件/布局/动画一份), 平台差异:
#   · 渲染后端   = JZSoftwareBackend (纯软件 CPU 光栅 + stb_truetype 字体, 见根目录文件头注释);
#   · 窗口后端   = linux/JZLinuxWindowBackend (headless: 离屏帧缓冲, show=doPaint);
#   · JZPixmap   = linux/JZPixmapSoftware.cpp (32bppPARGB, 与 JZPixmapWin32 同构);
#   · JZScreen   = linux/JZScreenLinux.cpp (虚拟屏, 尺寸/DPI 可经环境变量配置);
#   · 字体度量   = JZSoftwareFontEngine (扫 /usr/share/fonts, 注册进 JZFontMetrics)。
# 没有 X11/Wayland 依赖: 无 DISPLAY 也能完整跑窗口链路 (AI 截图/虚拟设备同款形态)。
if(UNIX AND NOT APPLE AND NOT EMSCRIPTEN AND NOT ANDROID)
    # ---- 公共源 (与 Windows 主列表逐项对应; 排除 windows/ 平台实现) ----
    set(JZ_LINUX_CORE_SOURCES
        JZColor.h           JZColor.cpp
        JZDrawTask.h        JZDrawTask.cpp
        JZLayer.h           JZLayer.cpp
        JZSize.h            JZSize.cpp
        JZPoint.h           JZPoint.cpp
        JZPointF.h          JZPointF.cpp
        JZRect.h            JZRect.cpp
        JZRectF.h           JZRectF.cpp
        JZKeyEvent.h        JZKeyEvent.cpp
        JZKeySequence.h     JZKeySequence.cpp
        JZImeEvent.h        JZImeEvent.cpp
        JZMouseEvent.h      JZMouseEvent.cpp
        JZGestureEvent.h    JZGestureEvent.cpp
        JZPainterEvent.h    JZPainterEvent.cpp
        JZResizeEvent.h     JZResizeEvent.cpp
        JZShowEvent.h       JZShowEvent.cpp
        JZHideEvent.h       JZHideEvent.cpp
        JZCloseEvent.h      JZCloseEvent.cpp
        JZDragEvent.h       JZDragEvent.cpp
        JZMimeData.h        JZMimeData.cpp
        JZRenderBackend.h
        JZPainter.h         JZPainter.cpp
        JZStylePainter.h    JZStylePainter.cpp
        JZLayout.h          JZLayout.cpp
        JZWidget.h          JZWidget.cpp
        JZWindow.h          JZWindow.cpp
        JZWindowBackend.h
        JZAction.h              JZAction.cpp
        JZStyleSheetParser.h    JZStyleSheetParser.cpp
        JZDisplayDevice.h       JZDisplayDevice.cpp
        JZRenderDevice.h        JZRenderDevice.cpp
        # 图像: stb 实现(跨平台), 绘制/纹理/抓图都要它
        JZImage.h               JZImage.cpp
        JZStbImage.cpp
        # 笔/刷/字体/样式表/像素图: 纯数据对象
        JZPen.h                 JZPen.cpp
        JZBrush.h               JZBrush.cpp
        JZFont.h                JZFont.cpp
        JZStyleSet.h            JZStyleSet.cpp
        # JZPixmap: 对外只读的显示位图; Linux 实现 = linux/JZPixmapSoftware.cpp
        JZPixmap.h              JZPixmap.cpp
        JZPixmapInternal.h      JZPixmapInternal.cpp
        # 窗口宿主开关 + 表情切分
        JZWindowHost.h          JZWindowHost.cpp
        JZEmoji.h               JZEmoji.cpp
        JZEmojiImageMap.h       JZEmojiImageMap.cpp
        JZTextEmoji.h           JZTextEmoji.cpp
        JZMenu.h                JZMenu.cpp
        # 字体度量门面(估算兜底) + 图片解码(stb) + SVG
        JZFontMetrics.h         JZFontMetrics.cpp
        JZImageReader.h         JZImageReader.cpp
        JZSvg.h                 JZSvg.cpp
    )

    set(JZ_LINUX_WIDGET_SOURCES
        JZAbstractAnimation.h   JZAbstractAnimation.cpp
        JZPropertyAnimation.h   JZPropertyAnimation.cpp
        JZAnimationGroup.h      JZAnimationGroup.cpp
        JZPushButton.h          JZPushButton.cpp
        JZLabel.h               JZLabel.cpp
        JZImageLabel.h          JZImageLabel.cpp
        JZImageWriter.h         JZImageWriter.cpp
        JZMainWindow.h          JZMainWindow.cpp
        JZChart.h               JZChart.cpp
        JZDialog.h              JZDialog.cpp
        JZMessageBox.h          JZMessageBox.cpp
        JZStackedWidget.h       JZStackedWidget.cpp
        JZTabWidget.h           JZTabWidget.cpp
        JZAiDriver.h            JZAiDriver.cpp
        JZScrollArea.h          JZScrollArea.cpp
        JZAbstractViewWidget.h  JZAbstractViewWidget.cpp
        JZListWidget.h          JZListWidget.cpp
        JZSlider.h              JZSlider.cpp
        JZSpinBox.h             JZSpinBox.cpp
        JZScrollBar.h           JZScrollBar.cpp
        JZGroupBox.h            JZGroupBox.cpp
        JZSplitter.h            JZSplitter.cpp
        JZProgressBar.h         JZProgressBar.cpp
        JZSwitch.h              JZSwitch.cpp
        JZCheckbox.h            JZCheckbox.cpp
        JZRadioButton.h         JZRadioButton.cpp
        JZButtonGroup.h         JZButtonGroup.cpp
        JZComboBox.h            JZComboBox.cpp
        JZUndoStack.h           JZUndoStack.cpp
        JZTextImageMap.h        JZTextImageMap.cpp
        JZAbstractTextEdit.h    JZAbstractTextEdit.cpp
        JZLineEdit.h            JZLineEdit.cpp
        JZTextEdit.h            JZTextEdit.cpp
        JZTableWidget.h         JZTableWidget.cpp
        JZTreeWidget.h          JZTreeWidget.cpp
        JZMenuBar.h             JZMenuBar.cpp
        # 系统集成 (Linux 版多为空实现/文件内分支, 见各 .cpp)
        JZDesktopServices.h     JZDesktopServices.cpp
        JZPrinter.h             JZPrinter.cpp
        JZFileDialog.h          JZFileDialog.cpp
        JZDateEdit.h            JZDateEdit.cpp
        JZDoubleSpinBox.h       JZDoubleSpinBox.cpp
        # .ui 的解析/方言 + C++ 建控件 (与 Windows 分支同一套)
        JZUiParser.h            JZUiParser.cpp
        JZUiLoader.h            JZUiLoader.cpp
        JZUiCppGen.h            JZUiCppGen.cpp
    )

    # ---- Linux 平台后端 (linux/ 子目录 = 一个平台一份实现) ----
    set(JZ_LINUX_PLATFORM_SOURCES
        # 纯软件渲染后端 + vendored stb_truetype (见 JZSoftwareBackend.h)
        JZSoftwareBackend.h
        JZSoftwareBackend.cpp
        stb/stb_truetype.h
        # headless 窗口后端
        linux/JZLinuxWindowBackend.h
        linux/JZLinuxWindowBackend.cpp
        # JZPixmap 的 Linux 实现 (像素载体/格式只在这个文件里)
        linux/JZPixmapSoftware.cpp
        # 屏幕: 虚拟屏 (尺寸/DPI 可经 JZ_SCREEN_* 环境变量配置)
        linux/JZScreenLinux.cpp
    )

    convert_to_abs_paths(JZ_LINUX_CORE_SOURCES)
    convert_to_abs_paths(JZ_LINUX_WIDGET_SOURCES)
    convert_to_abs_paths(JZ_LINUX_PLATFORM_SOURCES)
    target_sources(${JZ_MODULE_TARGET} PRIVATE
        ${JZ_LINUX_CORE_SOURCES}
        ${JZ_LINUX_WIDGET_SOURCES}
        ${JZ_LINUX_PLATFORM_SOURCES})

    # stb_truetype.h 在 JZWidget/stb/ 下, JZSoftwareBackend.cpp 用 "stb/stb_truetype.h"
    # 引用 => include 目录要含 JZWidget/ 本身 (上面 target_include_directories 已加)。
    target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")

    # 内置 emoji 位图资源 (与 Windows 分支同一份; JZEmojiImageMap 非 __EMSCRIPTEN__
    # 都要它 —— Linux 的 JZSoftwareBackend 画不了彩色 emoji 字形, 走图集位图)。
    jz_add_resources(JZWidget_emoji_resources ${CMAKE_CURRENT_LIST_DIR}/assets/emoji/emoji.qrc)
    target_link_libraries(${JZ_MODULE_TARGET} PUBLIC JZWidget_emoji_resources)

    # AI/MCP 工具桥 (与 Windows 分支同条件)
    if(HAS_JZMcpServer)
        set(JZ_AI_SOURCES
            JZUiMcpTools.h
            JZUiMcpTools.cpp
        )
        convert_to_abs_paths(JZ_AI_SOURCES)
        target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZ_AI_SOURCES})
        message(STATUS "[JZWidget] JZMcpServer enabled -> AI MCP tools (JZUiMcpBridge) added")
    endif()

    message(STATUS "[JZWidget] LINUX -> JZSoftwareBackend (CPU raster + stb_truetype) + headless window backend")
    return()
endif()

if(NOT WIN32)
    return()
endif()

set(JZ_SOURCES
    JZColor.h
    JZColor.cpp
    JZDrawTask.h
    JZDrawTask.cpp
    JZLayer.h
    JZLayer.cpp
    JZSize.h
    JZSize.cpp
    JZPoint.h
    JZPoint.cpp
    JZPointF.h
    JZPointF.cpp
    JZRect.h
    JZRect.cpp
    JZRectF.h
    JZRectF.cpp
    JZKeyEvent.h
    JZKeyEvent.cpp
    JZKeySequence.h
    JZKeySequence.cpp
    JZImeEvent.h
    JZImeEvent.cpp
    JZPen.h
    JZPen.cpp
    JZBrush.h
    JZBrush.cpp
    JZFont.h
    JZFont.cpp
    JZFontMetrics.h
    JZFontMetrics.cpp
    JZStyleSet.h
    JZStyleSet.cpp
    JZStyleSheetParser.h
    JZStyleSheetParser.cpp
    JZStylePainter.h
    JZStylePainter.cpp
    JZPainter.h
    JZPainter.cpp
    JZPrinter.h
    JZPrinter.cpp
    JZPainterEvent.h
    JZPainterEvent.cpp
    JZResizeEvent.h
    JZResizeEvent.cpp
    JZShowEvent.h
    JZShowEvent.cpp
	JZHideEvent.h
	JZHideEvent.cpp
    JZCloseEvent.h
    JZCloseEvent.cpp
    JZMouseEvent.h
    JZMouseEvent.cpp
    JZGestureEvent.h
    JZGestureEvent.cpp
    JZMimeData.h
    JZMimeData.cpp
    JZDragEvent.h
    JZDragEvent.cpp
    JZRenderBackend.h
    # Direct2D 渲染后端 (唯一): 窗口走 HwndRenderTarget, 离屏走 WicBitmapRenderTarget
    # 平台实现放在 windows/ 子目录 (与 browser/ 同构: 一个子目录 = 一种后端实现)
    windows/JZD2DBackend.h
    windows/JZD2DBackend.cpp
    # JZPixmap 的 Windows 实现: 像素是 32bppPARGB(D2D 直接吃), 细节只在这个文件里
    windows/JZPixmapWin32.cpp
    JZLayout.h
    JZLayout.cpp
    JZAbstractAnimation.h
    JZAbstractAnimation.cpp
    JZPropertyAnimation.h
    JZPropertyAnimation.cpp
    JZAnimationGroup.h
    JZAnimationGroup.cpp
    JZWidget.h
    JZWidget.cpp
    JZPushButton.h
    JZPushButton.cpp
    JZLabel.h
    JZLabel.cpp
	JZImageLabel.h
	JZImageLabel.cpp
    JZImage.h
    JZImage.cpp
    # JZPixmap: 对外只读的显示位图; 像素载体/格式由各平台子目录实现
    JZPixmap.h
    JZPixmap.cpp
    JZPixmapInternal.h
    JZPixmapInternal.cpp
    JZImageReader.h
    JZImageReader.cpp
    JZSvg.h
    JZSvg.cpp
    JZImageWriter.h
    JZImageWriter.cpp
    JZStbImage.cpp
    JZMainWindow.h
    JZMainWindow.cpp
    JZWindow.h
    JZWindow.cpp    
    # 平台窗口后端: JZWindow 只持"一个后端"(句柄也由后端给出)。
    # 接口 JZWindowBackend.h 留在模块根(跨平台); 真窗口实现在 windows/。
    # 虚拟桌面的后端在 binary/virtual_device(应用侧, 不属于框架核心)。
    JZWindowBackend.h
    windows/JZWin32WindowBackend.h
    windows/JZWin32WindowBackend.cpp
    # 窗口宿主: "之后新建的窗口归谁托管"的开关 (装上虚拟桌面 => JS 建的窗口也是虚拟的)
    JZWindowHost.h
    JZWindowHost.cpp
    JZChart.h
    JZChart.cpp
    JZDialog.h
    JZDialog.cpp
    JZMessageBox.h
    JZMessageBox.cpp
    JZDisplayDevice.h
    JZDisplayDevice.cpp
    JZRenderDevice.h
    JZRenderDevice.cpp
    JZScreen.h
    JZScreen.cpp
    JZStackedWidget.h
    JZStackedWidget.cpp
    JZTabWidget.h
    JZTabWidget.cpp
    JZAiDriver.h
    JZAiDriver.cpp
    JZScrollArea.h
    JZScrollArea.cpp
    JZAbstractViewWidget.h
    JZAbstractViewWidget.cpp
    JZListWidget.h
    JZListWidget.cpp
    JZSlider.h
    JZSlider.cpp
    JZSpinBox.h
    JZSpinBox.cpp
    JZScrollBar.h
    JZScrollBar.cpp
    JZGroupBox.h
    JZGroupBox.cpp
    JZSplitter.h
    JZSplitter.cpp
    JZProgressBar.h
    JZProgressBar.cpp
    JZSwitch.h
    JZSwitch.cpp
    JZCheckbox.h
    JZCheckbox.cpp
    JZRadioButton.h
    JZRadioButton.cpp
    JZButtonGroup.h
    JZButtonGroup.cpp
    JZComboBox.h
    JZComboBox.cpp    
    JZUndoStack.h
    JZUndoStack.cpp
    JZTextImageMap.h
    JZTextImageMap.cpp
    JZEmoji.h
    JZEmoji.cpp
    JZEmojiImageMap.h
    JZEmojiImageMap.cpp
    JZTextEmoji.h
    JZTextEmoji.cpp
    JZAbstractTextEdit.h
    JZAbstractTextEdit.cpp
    JZLineEdit.h
    JZLineEdit.cpp
    JZTextEdit.h
    JZTextEdit.cpp    
    JZTableWidget.h
	JZTableWidget.cpp
    JZTreeWidget.h
    JZTreeWidget.cpp
    JZDesktopServices.h
    JZDesktopServices.cpp
    JZAction.h
    JZAction.cpp
    JZMenu.h
    JZMenu.cpp
    JZMenuBar.h
    JZMenuBar.cpp
    JZFileDialog.h
    JZFileDialog.cpp
)

convert_to_abs_paths(JZ_SOURCES)

# 添加到目标
target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZ_SOURCES})

target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")

# 内置 emoji 位图资源 (Twemoji 72x72 PNG, ~230KB): assets/emoji/emoji.qrc
# -> 静态库 JZWidget_emoji_resources (暴露 jzres_emoji_init())。
# JZEmojiImageMap 首次查图时会懒调用该 init, 使用方无需手动初始化。
# 注意: 必须用 PUBLIC 传递, 否则链接 JZFramework 的可执行文件不会把该静态库
#       拉进来, jzres_emoji_init() 会变成未定义(运行期查不到资源)。
jz_add_resources(JZWidget_emoji_resources ${CMAKE_CURRENT_LIST_DIR}/assets/emoji/emoji.qrc)
target_link_libraries(${JZ_MODULE_TARGET} PUBLIC JZWidget_emoji_resources)

# ---- AI/MCP 工具桥 (可选): JZMcpServer 模块参与构建时, 把语义树/截图/驱动
#      暴露为 MCP 工具 (get_ui_state / ui_screenshot / ui_invoke)。
#      与模块顺序无关: HAS_JZMcpServer 是 jzframework_use_modules 开头就定好的全局缓存变量
#      (见 JZFramework.cmake "模块启用状态")。
if(HAS_JZMcpServer)
    set(JZ_AI_SOURCES
        JZUiMcpTools.h
        JZUiMcpTools.cpp
    )
    convert_to_abs_paths(JZ_AI_SOURCES)
    target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZ_AI_SOURCES})
    message(STATUS "[JZWidget] JZMcpServer enabled -> AI MCP tools (JZUiMcpBridge) added")
endif()

if(WIN32)
    # Direct2D 绘图后端 (唯一): 窗口 HwndRenderTarget + 离屏 WicBitmapRenderTarget
    #   d2d1         : D2D 工厂/渲染目标
    #   dwrite       : 文本 (D2D 不画字, 排版与字形由 DirectWrite 提供)
    #   dxgi         : HwndRenderTarget 内部交换链 (老 SDK 不自动带, 显式链上更稳)
    #   windowscodecs: WIC 位图 (离屏目标靠它建 IWICBitmap; 需要 COM 初始化)
    #   gdiplus      : 渲染已不用 (旧后端已删), 但图片编解码/缩放仍依赖, 暂留
    target_link_libraries(${JZ_MODULE_TARGET} PRIVATE
        gdiplus imm32 shell32 comdlg32 ole32 d2d1 dwrite dxgi windowscodecs)
else()
    # 非 Windows 平台暂无渲染后端, 控件树逻辑层可编译运行
    message(STATUS "[JZWidget] No render backend on this platform (logic only)")
endif()

# ---- UI 定义加载器: 解析/方言(JZUiParser) + C++ 侧建控件(JZUiLoader) ----
# 与 JS 侧 JZJSEngine/JZJSUiLoader 共用同一份解析与方言(见 JZUiParser.h), 只把"生成控件"分开。
set(JZ_UI_LOADER_SOURCES
    JZUiParser.h
    JZUiParser.cpp
    JZUiLoader.h
    JZUiLoader.cpp
)
convert_to_abs_paths(JZ_UI_LOADER_SOURCES)
target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZ_UI_LOADER_SOURCES})

# ---- .ui -> C++ 代码生成器(与 JZUiParser 同一套方言; 构建期由 tools/jz_uic 驱动) ----
set(JZ_UI_CPP_GEN_SOURCES
    JZUiCppGen.h
    JZUiCppGen.cpp
)
convert_to_abs_paths(JZ_UI_CPP_GEN_SOURCES)
target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZ_UI_CPP_GEN_SOURCES})

# ---- 日期编辑框: 接口先落地, 实现留空(见 JZDateEdit.h) ----
set(JZ_DATE_EDIT_SOURCES
    JZDateEdit.h
    JZDateEdit.cpp
)
convert_to_abs_paths(JZ_DATE_EDIT_SOURCES)
target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZ_DATE_EDIT_SOURCES})

# ---- 小数步进框(对齐 Qt QDoubleSpinBox; 见 JZDoubleSpinBox.h) ----
set(JZ_DOUBLE_SPIN_BOX_SOURCES
    JZDoubleSpinBox.h
    JZDoubleSpinBox.cpp
)
convert_to_abs_paths(JZ_DOUBLE_SPIN_BOX_SOURCES)
target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZ_DOUBLE_SPIN_BOX_SOURCES})
