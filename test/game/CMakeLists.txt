# JZGame 测试目录 (test/CMakeLists.txt 里 HAS_JZGame 才进来)
#
# 注: JZGame 是**单独 DLL**, 所以这里每个 exe 都链 JZGame (它 PUBLIC 链 JZFramework,
# 框架的头/宏会一起带出); 运行期 JZGame.cmake 已把 JZGame[d].dll 拷到 test/bin/<配置>。
# 小游戏合集: 三个玩法目录都在 mini_games 下, 统一一个 exe。
add_subdirectory(mini_games)
add_subdirectory(bench)

# ---- ctest: 一个区域一个 exe / 一条, 进程内顺序跑全部自检 ----
add_executable(test_game
    main.cpp
    hex_map_test.cpp
    tile_path_test.cpp
    region_graph_test.cpp
    behavior_test.cpp
    shape_test.cpp
    physics_test.cpp
    resource_action_test.cpp
    scene_stack_test.cpp)
target_link_libraries(test_game JZGame)
add_test(NAME game.test_game COMMAND test_game)
set_tests_properties(game.test_game PROPERTIES TIMEOUT 300)
