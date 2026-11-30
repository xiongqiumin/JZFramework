# 小游戏合集: 一个 JZGameView + 选择场景 + 三个玩法场景 (Danmaku/Shooter/Mario)
add_executable(test_game_mini_games
    main.cpp
    danmaku/danmaku_scene.cpp
    shooter/shooter_scene.cpp
    mario/mario_scene.cpp
    war/war_scene.cpp
    war/rect_map_gen.cpp
)
target_link_libraries(test_game_mini_games JZGame)

# 随机地图战棋素材: 不入库, 由 h3tool/export_war_assets.py 生成 (没有 H3 数据时生成占位素材)。
# 目录不存在就跳过拷贝, 不影响编译。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/war/assets")
add_custom_command(TARGET test_game_mini_games POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:test_game_mini_games>/war_assets"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/war/assets"
            "$<TARGET_FILE_DIR:test_game_mini_games>/war_assets")
endif()
