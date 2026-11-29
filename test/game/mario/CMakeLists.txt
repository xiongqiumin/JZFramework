# 超级玛丽式平台跳跃 demo: 消费 JZGame.dll (TileMap / 序列动画 / 输入边沿)。
add_executable(test_game_mario main.cpp mario_game.cpp mario_scenes.cpp)
target_link_libraries(test_game_mario JZGame)
