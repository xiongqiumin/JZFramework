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
    scene_stack_test.cpp
    timer_test.cpp
    war_skills_test.cpp
    war_stats_test.cpp
    mini_games/war/war_skills.cpp
    mini_games/war/war_stats.cpp
    mini_games/war/war_map_config.cpp)
target_include_directories(test_game PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/mini_games/war
                                              ${CMAKE_CURRENT_SOURCE_DIR}/mini_games)
target_link_libraries(test_game JZGame)
add_custom_command(TARGET test_game POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/mini_games/war/assets"
            "$<TARGET_FILE_DIR:test_game>/war_assets")
add_test(NAME game.test_game COMMAND test_game)
set_tests_properties(game.test_game PROPERTIES TIMEOUT 300)

# 单位"局部绕路"复现台: 蓝方从左走到右, 红方从右走到左 (相向而行)。
# 独立窗口程序, 不挂 ctest (看现象用; --auto 时判定完自己关窗)。
#   test_game_path_cross --shot out.png --auto
# unit_local_path.cpp 是局部寻路的共用实现, mini_games 的 war 场景也用同一份。
add_executable(test_game_path_cross path_cross_demo.cpp unit_local_path.cpp)
target_link_libraries(test_game_path_cross JZGame)
