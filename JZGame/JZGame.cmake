# ============================================================================
# JZGame: 2D 游戏层 —— 基于 JZWidget 的控件/绘制/键盘/定时器 + 2D 滚屏相机
#
# 自 2026-11-27 起**单独编成 JZGame.dll**, 以"共享模块"形式加入构建:
#     jzframework_use_modules(... SHARED_MODULES JZGame)
# 与普通模块(编进 JZFramework)的区别:
#   * 导出面只有本模块的类(JZGAME_API, 见 JZGameGlobal.h), 核心库的导出表不受影响;
#   * 只有真做 2D 游戏/游戏控件的程序才拖这个 DLL (核心库的消费方无感);
#   * 依赖方向: JZGame -> JZFramework(单向), 核心库**不反向依赖** JZGame。
#
# ⚠ 本模块只在 Windows 下构建 (JZWidget 本身只有 Windows 实现)。
# ⚠ target 由**本文件**创建(而不是 jzframework_use_modules 统一创建): 只有这里才知道
#   "依赖齐了没/能不能建", 提前 return 就不会留下一个空 DLL 目标。
# ============================================================================
if(NOT WIN32 AND NOT EMSCRIPTEN)
    message(STATUS "[JZGame] 跳过: 仅 Windows 与 WASM(Emscripten) 构建 (JZWidget 只有这两种实现)")
    return()
endif()

if(NOT HAS_JZWidget)
    message(STATUS "[JZGame] 跳过: 需要 JZWidget")
    return()
endif()

set(JZGame_SOURCES
    JZGameGlobal.h
    JZAnimClip.h          # 序列动画剪辑 (共享数据)
    # 场景(自带循环/相机/HUD) + 轻量精灵层
    JZGameScene.h
    JZGameScene.cpp
    # 帧同步(回包驱动 lockstep): 命令/回包协议 + frame server + loopback + 确定性 RNG
    JZFrameSync.h
    JZFrameSync.cpp
    JZSceneMouseEvent.h   # 场景坐标的鼠标事件 (等价 QGraphicsSceneMouseEvent)
    JZSpriteLayer.h
    JZSpriteLayer.cpp
    # 宿主控件: 直接继承 JZWidget, 主循环 + 场景栈都在类内 (菜单/关卡/暂停)
    JZGameView.h
    JZGameView.cpp
    # 滚屏: 独立相机工具类 (由宿主自己喂视口 / applyTo)
    JZCamera2D.h
    JZCamera2D.cpp
    # 瓦片地图: 图集取块 + 一层网格 + 实心标记 (绘制 / 碰撞查询)
    JZTileMap.h
    JZTileMap.cpp
    # 六边形地图: 标准 axial(q,r) 存储 + Pointy/Flat 几何 (与 Rect/Iso 分开)
    JZHexMap.h
    JZHexMap.cpp
    # 邻接自动选砖: 语义图 -> 渲染 tile id (道路 16 / 区域过渡 8邻-47)
    JZTileAutoTiler.h
    JZTileAutoTiler.cpp
    # 逐格 A* 寻路 (矩形 4/8 向 + 六边形 6 向独立实现)
    JZTilePathFinder.h
    JZTilePathFinder.cpp
    JZHexPathFinder.h
    JZHexPathFinder.cpp
    # 大地图自动分区 + 门户关键点 + 两级寻路 (Rect/Iso + Hex 两套)
    JZTileRegionGraph.h
    JZTileRegionGraph.cpp
    JZHexRegionGraph.h
    JZHexRegionGraph.cpp
    # 行为树: 黑板(世界认知) + 节点(Sequence/Selector/效用) + 执行器(思考节流)
    JZBehaviorBoard.h
    JZBehaviorBoard.cpp
    JZBehaviorNode.h
    JZBehaviorNode.cpp
    JZBehaviorTree.h
    JZBehaviorTree.cpp
    # 效用决策 (战略层): 独立考虑因素/响应曲线/惯性/冷却, 不依赖行为树
    JZUtilityAI.h
    JZUtilityAI.cpp
    # 2D 基础: 碰撞体(AABB) / 精确形状 / 图元族 / 动画播放器 / 带动画的精灵
    #   图元族对齐 QGraphicsItem: 基类 + 形状基类 + Rect/Ellipse/Pixmap 三个叶子
    JZShape2D.h
    JZShape2D.cpp
    # 物理: 宽相空间索引 + 运动学移动(轴分离扫掠) + 射线 + 接触/触发
    JZSpatialIndex.h
    JZSpatialIndex.cpp
    JZPhysics.h
    JZPhysics.cpp
    JZSprite.h
    JZSprite.cpp
    JZSpriteItems.h       # 图元族: 形状基类 + Rect/Ellipse/Line/Pixmap/Text
    JZSpriteItems.cpp
    JZAnimPlayer.h
    JZAnimPlayer.cpp
    JZAnimatedSprite.h
    JZAnimatedSprite.cpp
    JZSpriteAction.h
    JZSpriteAction.cpp
    # 粒子池: POD 粒子 + 图集 + update/draw (表现层, 不参与碰撞)
    JZParticle.h
    JZParticle.cpp
    # 资源管理器: manifest(JSON) + plist 图集 + 命名动作表
    JZGameResourceManager.h
    JZGameResourceManager.cpp
    # 音频: 音效 + BGM (设备输出 + 混音线程 + WAV 解码)
    JZGameAudio.h
    JZGameAudio.cpp
)
if(EMSCRIPTEN)
    # 音频输出走 JZAudio 的设备层(混音线程 + 设备回调), wasm 侧还没接 WebAudio;
    # 先摘掉, 等 JZAudio 有浏览器后端再打开。
    list(REMOVE_ITEM JZGame_SOURCES JZGameAudio.cpp)
endif()

convert_to_abs_paths(JZGame_SOURCES)

# WASM: 浏览器侧没有 DLL 那套, 编成静态库由宿主链进最终 .wasm/.js。
if(EMSCRIPTEN)
    add_library(${JZ_MODULE_TARGET} STATIC ${JZGame_SOURCES})
else()
    add_library(${JZ_MODULE_TARGET} SHARED ${JZGame_SOURCES})
endif()
add_library(JZFramework::JZGame ALIAS ${JZ_MODULE_TARGET})

target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")

# PUBLIC: 公共头里直接出现 JZWidget/JZPainter/JZTimer ⇒ 消费方也要拿到框架的 include
# 与编译宏(JZFRAMEWORK_DYNAMIC/JSON_DLL/HAS_*)。
target_link_libraries(${JZ_MODULE_TARGET} PUBLIC JZFramework)

# 使用方看到 JZGAME_DYNAMIC ⇒ JZGAME_API 展开成 dllimport (建库侧由 CMake 自动定义的
# JZGame_EXPORTS 决定 dllexport, 见 JZGameGlobal.h)。
target_compile_definitions(${JZ_MODULE_TARGET} PUBLIC JZGAME_DYNAMIC)

# Debug 产物 JZGamed.dll, 与 JZFrameworkd.dll 同一套命名习惯 (可同前缀共存)。
set_target_properties(${JZ_MODULE_TARGET} PROPERTIES DEBUG_POSTFIX "d")

# 运行期落点: 与 JZFramework 一样拷到两个 exe 目录 (Windows 没有 RPATH)。
# ⚠ add_custom_command(TARGET ...) 必须在本 target 所在目录调用 —— 本文件就是在这里
#   被 include 的(根 CMakeLists 作用域), 满足要求。
if(WIN32)
    foreach(_jzg_dir "${CMAKE_BINARY_DIR}/test/bin/$<CONFIG>"
                     "${CMAKE_BINARY_DIR}/binary/bin/$<CONFIG>")
        add_custom_command(TARGET ${JZ_MODULE_TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_jzg_dir}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:${JZ_MODULE_TARGET}>" "${_jzg_dir}"
            COMMENT "Copy JZGame runtime into ${_jzg_dir}")
    endforeach()
    unset(_jzg_dir)
endif()
