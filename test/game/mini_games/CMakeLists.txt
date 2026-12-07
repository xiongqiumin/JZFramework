# 小游戏合集: 一个 JZGameView + 选择场景 + 三个玩法场景 (Danmaku/Shooter/Mario/Fruit)
add_executable(test_game_mini_games
    main.cpp
    danmaku/danmaku_scene.cpp
    shooter/shooter_scene.cpp
    mario/mario_scene.cpp
    fruit/fruit_scene.cpp
)
target_link_libraries(test_game_mini_games JZGame)

