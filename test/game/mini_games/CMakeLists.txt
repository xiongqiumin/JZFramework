# 小游戏合集: 一个 JZGameView + 选择场景 + 三个玩法场景 (Danmaku/Shooter/Mario)
add_executable(test_game_mini_games
    main.cpp
    danmaku/danmaku_scene.cpp
    shooter/shooter_scene.cpp
    mario/mario_scene.cpp
    hex/hex_scene.cpp
)
target_link_libraries(test_game_mini_games JZGame)

# 六边形战棋素材 (由 qwen-image 网页同款 /generate/b64 接口生成)
add_custom_command(TARGET test_game_mini_games POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:test_game_mini_games>/hex_assets"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/hex/assets"
            "$<TARGET_FILE_DIR:test_game_mini_games>/hex_assets")
