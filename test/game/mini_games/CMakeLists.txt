# 小游戏合集: 一个 JZGameView + 选择场景 + 三个玩法场景 (Danmaku/Shooter/Mario/Fruit)
add_executable(test_game_mini_games
    main.cpp
    danmaku/danmaku_scene.cpp
    shooter/shooter_scene.cpp
    mario/mario_scene.cpp
    fruit/fruit_scene.cpp
)
target_link_libraries(test_game_mini_games JZGame)
# war 场景里 #include "unit_local_path.h" (在 test/game 下)
target_include_directories(test_game_mini_games PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)

# ---- Tile War 独立 exe: 启动即最大化; 已从 mini_games 合集移除 ----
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
    ../unit_local_path.cpp
)
target_link_libraries(test_game_war JZGame JZAppMain)
target_include_directories(test_game_war PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
set_target_properties(test_game_war PROPERTIES WIN32_EXECUTABLE TRUE)

# war 资源: 按分组整目录拷 (data/ terrain/ castles/ units/ + manifest.json)。
# 由 tools/export_assets.py 从 H3 数据离线导出, 缺则启动时报错。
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
