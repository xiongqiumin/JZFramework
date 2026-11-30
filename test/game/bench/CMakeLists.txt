add_executable(sprite_bench sprite_bench.cpp)
# JZGame 单独 DLL (JZSprite/JZScene 的容量基准)
target_link_libraries(sprite_bench JZGame)

# A* 寻路基准: 耗时 + 进程私有字节/提交峰值 (Windows GetProcessMemoryInfo)
add_executable(path_bench path_bench.cpp)
target_link_libraries(path_bench JZGame Psapi)
