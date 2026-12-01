# ============================================================================
# OpenCV 配置 (可选依赖: 只服务 computer use 的像素族兜底)
# ============================================================================
# 用 OpenCV 官方 CMake config 探测。找不到就跳过, 不影响其它模块。
# 版本限定 4.x: 本工程是 C++14, OpenCV 5 要求 C++17。
#
# 覆盖方式:
#   cmake -S . -B build -DOpenCV_DIR=<OpenCVConfig.cmake所在目录>
# 或通过 CMAKE_PREFIX_PATH 指定搜索前缀。
#
# 用法 (在需要它的 target 上):
#   jz_opencv_enable(<target>)   # 加 JZ_CU_OPENCV=1 + 头/库
#
# 注: 探测结果用普通变量, include_guard(GLOBAL) 保证本文件只跑一次。
# ============================================================================

include_guard(GLOBAL)

find_package(OpenCV 4 QUIET)

set(JZ_OPENCV_FOUND FALSE)
set(JZ_OPENCV_VERSION "")
set(JZ_OPENCV_INCLUDE_DIRS "")
set(JZ_OPENCV_LIBS "")

if(OpenCV_FOUND)
    set(JZ_OPENCV_FOUND TRUE)
    set(JZ_OPENCV_VERSION "${OpenCV_VERSION}")
    set(JZ_OPENCV_INCLUDE_DIRS "${OpenCV_INCLUDE_DIRS}")
    set(JZ_OPENCV_LIBS "${OpenCV_LIBS}")
    message(STATUS "[opencv] found ${OpenCV_VERSION}")
else()
    message(STATUS "[opencv] 未找到 OpenCV 4 (像素族兜底不可用; "
                   "设置 OpenCV_DIR 或 CMAKE_PREFIX_PATH 可启用)")
endif()

# 把一个 target 接上 OpenCV (找不到时只提示)。
function(jz_opencv_enable target)
    if(NOT TARGET ${target})
        message(WARNING "[opencv] jz_opencv_enable: 目标 ${target} 不存在")
        return()
    endif()
    if(NOT JZ_OPENCV_FOUND)
        message(STATUS "[opencv] 跳过 ${target}: 未找到 OpenCV")
        return()
    endif()

    # 用属性式追加: 本仓库里 target_link_libraries 既有关键字签名也有 plain 签名,
    # 同一 target 不能混用; 属性式等价于 PRIVATE 且对两种签名都成立。
    set_property(TARGET ${target} APPEND PROPERTY COMPILE_DEFINITIONS JZ_CU_OPENCV=1)
    set_property(TARGET ${target} APPEND PROPERTY INCLUDE_DIRECTORIES ${JZ_OPENCV_INCLUDE_DIRS})

    if(TARGET OpenCV::opencv_world)
        set_property(TARGET ${target} APPEND PROPERTY LINK_LIBRARIES OpenCV::opencv_world)
    else()
        set_property(TARGET ${target} APPEND PROPERTY LINK_LIBRARIES ${JZ_OPENCV_LIBS})
    endif()

    message(STATUS "[opencv] ${target} <- ${JZ_OPENCV_VERSION}")
endfunction()
