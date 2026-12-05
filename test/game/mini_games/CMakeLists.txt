# 小游戏合集: 一个 JZGameView + 选择场景 + 三个玩法场景 (Danmaku/Shooter/Mario)
add_executable(test_game_mini_games
    main.cpp
    danmaku/danmaku_scene.cpp
    shooter/shooter_scene.cpp
    mario/mario_scene.cpp
    war/war_scene.cpp
    war/war_castle.cpp
    war/war_unit.cpp
    war/war_unit_types.cpp
    war/war_unit_behavior.cpp
    war/war_unit_ai.cpp
    war/war_loading_scene.cpp
    war/war_loading_scene.h
    war/war_env_server.cpp
    war/war_env_server.h
    fruit/fruit_scene.cpp
    war/rect_map_gen.cpp
    war/war_skills.cpp          # 玩法数据: CSV 兵种/技能/升星表
    war/war_stats.cpp           # 战斗统计: 调参数据支撑
    ../unit_local_path.cpp      # 局部寻路: 与 test_game_path_cross 共用同一份实现
)
target_link_libraries(test_game_mini_games JZGame)
# war 场景里 #include "unit_local_path.h" (在 test/game 下)
target_include_directories(test_game_mini_games PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)

# war 资源: 按分组整目录拷 (data/ terrain/ castles/ units/ + manifest.json)。
# 由 tools/gen_placeholder_assets.py 或 tools/export_assets.py 离线生成, 缺则启动时报错。
# 先清空目标目录: copy_directory 不会删除源里已经没有的旧文件 (如旧 grid 帧条)。
add_custom_command(TARGET test_game_mini_games POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E remove_directory
            "$<TARGET_FILE_DIR:test_game_mini_games>/war_assets"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/war/assets"
            "$<TARGET_FILE_DIR:test_game_mini_games>/war_assets")
