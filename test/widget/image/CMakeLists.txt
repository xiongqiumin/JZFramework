# 目标名不能叫 test_image: test/agent 下已有同名可执行目标 (CMP0002 全局唯一)。
add_executable(test_imageio test_image.cpp)
target_link_libraries(test_imageio JZFramework)

# 纯 CPU 图像/绘制测试: 一个区域一个 exe / 一条 ctest
add_executable(test_widget_image
    test_pixmap.cpp
    test_jzprinter.cpp
    test_painter.cpp
    test_svg.cpp
    test_vertex.cpp)
target_link_libraries(test_widget_image JZFramework)
add_test(NAME widget.test_widget_image COMMAND test_widget_image)
set_tests_properties(widget.test_widget_image PROPERTIES TIMEOUT 300)
