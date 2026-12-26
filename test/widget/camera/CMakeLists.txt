# JZCamera 拍照测试(Windows 真机摄像头, DirectShow 后端)。
#
# 需要本机有视频采集设备 -> **不注册 ctest**(同 test/test_ble_win 的处理):
# 无摄像头的机器/CI 上跑必然是"no video capture device", 不该算测试失败。
# 手动运行:
#   build/test/bin/Debug/test_camera.exe
#   build/test/bin/Debug/test_camera.exe --test JZCamera.capture_save_photo
# 退出码非 0 = 有失败项; 照片落在 exe 边的 camera_out/。
add_executable(test_camera main.cpp)
target_link_libraries(test_camera JZFramework)

# 拍照界面(实时预览 + 点按钮拍照): 需要桌面会话 + 真机摄像头, 不注册 ctest。
add_executable(test_camera_gui gui_main.cpp)
target_link_libraries(test_camera_gui JZFramework)
