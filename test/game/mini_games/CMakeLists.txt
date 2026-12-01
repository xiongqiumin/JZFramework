# 小游戏合集: 一个 JZGameView + 选择场景 + 三个玩法场景 (Danmaku/Shooter/Mario)
add_executable(test_game_mini_games
    main.cpp
    danmaku/danmaku_scene.cpp
    shooter/shooter_scene.cpp
    mario/mario_scene.cpp
    war/war_scene.cpp
    fruit/fruit_scene.cpp
    war/rect_map_gen.cpp
    ../unit_local_path.cpp      # 局部寻路: 与 test_game_path_cross 共用同一份实现
)
target_link_libraries(test_game_mini_games JZGame)
# war 场景里 #include "unit_local_path.h" (在 test/game 下)
target_include_directories(test_game_mini_games PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)

# 随机地图战棋素材: 不入库, 由 war/tools/export_assets.py 从 H3 数据导出。
# 只有 manifest.json 存在才拷贝; 现在默认走 war 场景的 JZSvg 现场生成, 不空拷目录。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/war/assets/manifest.json")
add_custom_command(TARGET test_game_mini_games POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:test_game_mini_games>/war_assets"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/war/assets"
            "$<TARGET_FILE_DIR:test_game_mini_games>/war_assets")
endif()
