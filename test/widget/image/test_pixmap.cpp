// widget_image 区域的统一入口: 多个纯 CPU 绘制用例共用一个 main。
// JZPixmap 的往返自检在 test/widget/widget/pixmap_check.cpp(只走公开 API);
// 平台内部像素布局不再对外, 这里不再直接读 JZPixmapData 的字节。

#include <cstdio>


extern int test_widget_printer();
extern int test_widget_painter();
extern int test_widget_svg();
extern int test_widget_vertex();

int main()
{
    int failed = 0;
    std::printf("\n===== [widget_image] printer =====\n");
    failed += test_widget_printer();
    std::printf("\n===== [widget_image] painter =====\n");
    failed += test_widget_painter();
    std::printf("\n===== [widget_image] svg =====\n");
    failed += test_widget_svg();
    std::printf("\n===== [widget_image] vertex =====\n");
    failed += test_widget_vertex();
    std::printf("\n[widget_image] %s (%d case(s) failed)\n", failed ? "HAS FAIL" : "ALL PASS", failed);
    return failed == 0 ? 0 : 1;
}
