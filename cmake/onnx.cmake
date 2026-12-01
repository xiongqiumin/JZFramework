# ============================================================================
# ONNX Runtime 配置 (可选依赖)
# ============================================================================
# 用 ONNX Runtime 官方 CMake config 探测。找不到就跳过, **不 REQUIRED**
# (没装 ONNX Runtime 不影响任何别的模块)。
#
# 覆盖方式:
#   cmake -S . -B build -Donnxruntime_DIR=<onnxruntimeConfig.cmake所在目录>
# 或通过 CMAKE_PREFIX_PATH 指定搜索前缀。
#
# 用法 (在需要它的 target 上):
#   jz_onnx_enable(<target>)   # 加 JZ_ONNX=1 + 头/库
#     ⚠ 用到它的源文件请用 `#if JZ_ONNX` 守卫, 保证没装时也能编过。
# ============================================================================

include_guard(GLOBAL)

find_package(onnxruntime QUIET CONFIG)

set(JZ_ONNXRUNTIME_FOUND FALSE)
set(JZ_ONNXRUNTIME_VERSION "")
set(JZ_ONNXRUNTIME_INCLUDE_DIR "")
set(JZ_ONNXRUNTIME_LIBS "")

if(onnxruntime_FOUND)
    set(JZ_ONNXRUNTIME_VERSION "${onnxruntime_VERSION}")
    set(JZ_ONNXRUNTIME_INCLUDE_DIR "${onnxruntime_INCLUDE_DIRS}")

    if(TARGET onnxruntime::onnxruntime)
        set(JZ_ONNXRUNTIME_LIBS onnxruntime::onnxruntime)
        if(NOT JZ_ONNXRUNTIME_INCLUDE_DIR)
            get_target_property(JZ_ONNXRUNTIME_INCLUDE_DIR
                                onnxruntime::onnxruntime INTERFACE_INCLUDE_DIRECTORIES)
        endif()
    elseif(TARGET onnxruntime)
        set(JZ_ONNXRUNTIME_LIBS onnxruntime)
        if(NOT JZ_ONNXRUNTIME_INCLUDE_DIR)
            get_target_property(JZ_ONNXRUNTIME_INCLUDE_DIR
                                onnxruntime INTERFACE_INCLUDE_DIRECTORIES)
        endif()
    else()
        set(JZ_ONNXRUNTIME_LIBS "${onnxruntime_LIBRARIES}")
    endif()

    if(JZ_ONNXRUNTIME_LIBS)
        set(JZ_ONNXRUNTIME_FOUND TRUE)
        message(STATUS "[onnx] found ${JZ_ONNXRUNTIME_VERSION}")
    else()
        message(STATUS "[onnx] package found but no import target/library")
    endif()
else()
    message(STATUS "[onnx] 未找到 ONNX Runtime (设置 onnxruntime_DIR 或 "
                   "CMAKE_PREFIX_PATH 可启用)")
endif()

# 把一个 target 接上 ONNX Runtime (找不到则只提示)。
function(jz_onnx_enable target)
    if(NOT TARGET ${target})
        message(WARNING "[onnx] jz_onnx_enable: 目标 ${target} 不存在")
        return()
    endif()
    if(NOT JZ_ONNXRUNTIME_FOUND)
        message(STATUS "[onnx] 跳过 ${target}: 未找到 ONNX Runtime")
        return()
    endif()

    # 属性式追加, 兼容 target_link_libraries 的关键字/plain 两种签名。
    set_property(TARGET ${target} APPEND PROPERTY COMPILE_DEFINITIONS JZ_ONNX=1)
    if(JZ_ONNXRUNTIME_INCLUDE_DIR)
        set_property(TARGET ${target} APPEND PROPERTY INCLUDE_DIRECTORIES
                     ${JZ_ONNXRUNTIME_INCLUDE_DIR})
    endif()
    set_property(TARGET ${target} APPEND PROPERTY LINK_LIBRARIES
                 ${JZ_ONNXRUNTIME_LIBS})

    message(STATUS "[onnx] ${target} <- ${JZ_ONNXRUNTIME_VERSION}")
endfunction()
