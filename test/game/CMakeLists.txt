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
    timer_test.cpp)
target_link_libraries(test_game JZGame)
add_test(NAME game.test_game COMMAND test_game)
set_tests_properties(game.test_game PROPERTIES TIMEOUT 300)

# ---- war 数据层单测: 用例在 war/test/, 独立 exe (不进 ctest) ----
add_executable(test_game_war_test
    war/test/main.cpp
    war/test/war_skills_test.cpp
    war/test/war_stats_test.cpp
    war/war_skills.cpp
    war/war_stats.cpp
    war/war_map_config.cpp)
target_include_directories(test_game_war_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/war)
target_link_libraries(test_game_war_test JZGame)
add_custom_command(TARGET test_game_war_test POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/war/assets"
            "$<TARGET_FILE_DIR:test_game_war_test>/war_assets")

# 单位"局部绕路"复现台: 蓝方从左走到右, 红方从右走到左 (相向而行)。
# 独立窗口程序, 不挂 ctest (看现象用; --auto 时判定完自己关窗)。
#   test_game_path_cross --shot out.png --auto
# unit_local_path.cpp 是局部寻路的共用实现, war 场景也用同一份。
add_executable(test_game_path_cross path_cross_demo.cpp unit_local_path.cpp)
target_link_libraries(test_game_path_cross JZGame)

# ---- Tile War 独立 exe: 启动即最大化; 不进 mini_games 合集 ----
add_executable(test_game_war
    war/war_main.cpp
    war/war_scene.cpp
    war/war_castle.cpp
    war/war_unit.cpp
    war/war_unit_types.cpp
    war/war_unit_behavior.cpp
    war/war_unit_ai.cpp
    war/war_command.cpp
    war/war_command.h
    war/war_loading_scene.cpp
    war/war_loading_scene.h
    war/war_env_server.cpp
    war/war_env_server.h
    war/war_random_map.cpp
    war/war_random_map.h
    war/ui/war_hud.cpp
    war/ui/war_hud.h
    war/war_skills.cpp
    war/war_stats.cpp
    war/war_map_config.cpp
    war/war_map_config.h
    war/war_player.h
    war/check/war_path_check.cpp
    war/check/war_path_check.h
    unit_local_path.cpp
)
target_link_libraries(test_game_war JZGame JZAppMain)
target_include_directories(test_game_war PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(test_game_war PROPERTIES WIN32_EXECUTABLE TRUE)

# war 资源: 按分组整目录拷 (data/ terrain/ castles/ units/ + manifest.json)。
# 由 war/tools/export_assets.py 从 H3 数据离线导出, 缺则启动时报错。
# 先清空目标目录: copy_directory 不会删除源里已经没有的旧文件 (如旧 grid 帧条)。
add_custom_command(TARGET test_game_war POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E remove_directory
            "$<TARGET_FILE_DIR:test_game_war>/war_assets"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/war/assets"
            "$<TARGET_FILE_DIR:test_game_war>/war_assets"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/war/maps"
            "$<TARGET_FILE_DIR:test_game_war>/maps"
    COMMAND ${CMAKE_COMMAND} -E remove_directory
            "$<TARGET_FILE_DIR:test_game_war>/check"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/war/check"
            "$<TARGET_FILE_DIR:test_game_war>/check")
