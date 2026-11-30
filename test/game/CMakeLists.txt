# JZGame 测试目录 (test/CMakeLists.txt 里 HAS_JZGame 才进来)
#
# 注: JZGame 是**单独 DLL**, 所以这里每个 exe 都链 JZGame (它 PUBLIC 链 JZFramework,
# 框架的头/宏会一起带出); 运行期 JZGame.cmake 已把 JZGame[d].dll 拷到 test/bin/<配置>。
# 小游戏合集: 三个玩法目录都在 mini_games 下, 统一一个 exe。
add_subdirectory(mini_games)
add_subdirectory(bench)

# JZTileMap 六边形几何自检 (纯数学, 不需要窗口/应用)。
add_executable(hex_map_test hex_map_test.cpp)
target_link_libraries(hex_map_test JZGame)
add_test(NAME game.hex_map COMMAND hex_map_test)
set_tests_properties(game.hex_map PROPERTIES TIMEOUT 60)

# 逐格 A* 寻路自检 (矩形 4/8 向 + 六边形 6 向)。
add_executable(tile_path_test tile_path_test.cpp)
target_link_libraries(tile_path_test JZGame)
add_test(NAME game.tile_path COMMAND tile_path_test)
set_tests_properties(game.tile_path PROPERTIES TIMEOUT 60)

# 大地图自动分区 + 门户关键点 + 两级寻路自检。
add_executable(region_graph_test region_graph_test.cpp)
target_link_libraries(region_graph_test JZGame)
add_test(NAME game.region_graph COMMAND region_graph_test)
set_tests_properties(game.region_graph PROPERTIES TIMEOUT 60)

# 资源管理器(manifest/plist) + 命名播放项自检。
add_executable(resource_action_test resource_action_test.cpp)
target_link_libraries(resource_action_test JZGame)
add_test(NAME game.resource_action COMMAND resource_action_test)
set_tests_properties(game.resource_action PROPERTIES TIMEOUT 60)

# 精确碰撞自检: Rect/Circle/Capsule + 精灵两层判定 (body 粗筛 -> shapeWorld)。
add_executable(shape_test shape_test.cpp)
target_link_libraries(shape_test JZGame)
add_test(NAME game.shape COMMAND shape_test)
set_tests_properties(game.shape PROPERTIES TIMEOUT 60)

# 行为树自检: Sequence/Selector 的 Running 记忆/条件重估/打断 + 效用选择 + 黑板。
add_executable(behavior_test behavior_test.cpp)
target_link_libraries(behavior_test JZGame)
add_test(NAME game.behavior COMMAND behavior_test)
set_tests_properties(game.behavior PROPERTIES TIMEOUT 60)
