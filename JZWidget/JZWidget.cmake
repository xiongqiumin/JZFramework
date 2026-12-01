# JZWidget 目前仅支持 Windows 平台 (GDI+ 渲染后端 / 原生窗口)。
# 非 Windows 平台暂不编译此模块。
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
    JZRect.h
    JZRect.cpp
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
    JZMimeData.h
    JZMimeData.cpp
    JZDragEvent.h
    JZDragEvent.cpp
    JZRenderBackend.h
    # Direct2D 渲染后端 (唯一): 窗口走 HwndRenderTarget, 离屏走 WicBitmapRenderTarget
    JZD2DBackend.h
    JZD2DBackend.cpp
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
    JZPixmap.h
    JZPixmap.cpp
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
    # 真窗口后端在本模块; 虚拟桌面的后端在 binary/virtual_device(应用侧, 不属于框架核心)。
    JZWindowBackend.h
    JZWin32WindowBackend.h
    JZWin32WindowBackend.cpp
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
