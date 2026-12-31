# ==================== 生成 jz_version.h ====================
#   - 配置阶段立即生成一次 jz_version.h (保证新 build 目录就有头文件);
#   - 增量构建时仅当模板/生成脚本变化才重新生成 (configure_file 内容变才刷时间戳);
#   - 提供 `version` target 手动刷新构建版本:
#       cmake --build <build> --target version
#     刷新后 jz_version.h 时间戳变新 -> JZGlobal.cpp 重编 -> -v 反映当次构建。
#
# 用法: 在顶层或 JZFramework.cmake 中 include 本文件, 生成头文件输出到
#       ${JZ_VERSION_OUTPUT_DIR} (默认 ${CMAKE_BINARY_DIR}/generated),
#       并挂载到 JZFramework 的 PUBLIC 包含目录。
#
# 提供宏(见 jz_version.h.in):
#   JZ_GIT_VERSION / JZ_GIT_COMMIT / JZ_GIT_BRANCH / JZ_GIT_DIRTY / JZ_BUILD_TIME

set(JZ_VERSION_TEMPLATE "${CMAKE_CURRENT_LIST_DIR}/jz_version.h.in")
set(JZ_VERSION_GEN_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/jz_version_gen.cmake")

if(NOT DEFINED JZ_VERSION_OUTPUT_DIR)
    set(JZ_VERSION_OUTPUT_DIR "${CMAKE_BINARY_DIR}/generated")
endif()
set(JZ_VERSION_HEADER "${JZ_VERSION_OUTPUT_DIR}/jz_version.h")

set(_jz_version_args
    -DJZFRAMEWORK_ROOT_DIR=${JZFRAMEWORK_ROOT_DIR}
    -DINPUT_FILE=${JZ_VERSION_TEMPLATE}
    -DOUTPUT_FILE=${JZ_VERSION_HEADER})

# ---- 生成命令: 仅当模板/脚本变化时重跑 ----
add_custom_command(
    OUTPUT "${JZ_VERSION_HEADER}"
    COMMAND "${CMAKE_COMMAND}" ${_jz_version_args} -P "${JZ_VERSION_GEN_SCRIPT}"
    MAIN_DEPENDENCY "${JZ_VERSION_TEMPLATE}"
    DEPENDS "${JZ_VERSION_GEN_SCRIPT}"
    COMMENT "[JZFramework] Generating version header from git..."
    VERBATIM
    WORKING_DIRECTORY "${JZFRAMEWORK_ROOT_DIR}"
)

# ---- 配置阶段立即生成一次 ----
execute_process(
    COMMAND "${CMAKE_COMMAND}" ${_jz_version_args} -P "${JZ_VERSION_GEN_SCRIPT}"
    WORKING_DIRECTORY "${JZFRAMEWORK_ROOT_DIR}"
    RESULT_VARIABLE _jz_version_result
)
if(NOT _jz_version_result EQUAL 0)
    message(WARNING "[JZFramework] Failed to generate ${JZ_VERSION_HEADER}")
endif()

# ---- 手动刷新入口: cmake --build <build> --target version ----
# 直接重跑生成脚本刷新 jz_version.h(UTC 构建时间每次都变 -> 内容变 -> 时间戳新),
# 生成头纳入 JZFramework 依赖图, 使 JZGlobal.cpp 随之重编。
add_custom_target(version
    COMMAND "${CMAKE_COMMAND}" ${_jz_version_args} -P "${JZ_VERSION_GEN_SCRIPT}"
    COMMENT "[JZFramework] Refreshing version header..."
    VERBATIM
    WORKING_DIRECTORY "${JZFRAMEWORK_ROOT_DIR}"
)
if(TARGET JZFramework)
    target_include_directories(JZFramework PUBLIC "${JZ_VERSION_OUTPUT_DIR}")
    target_sources(JZFramework PRIVATE "${JZ_VERSION_HEADER}")
endif()

message(STATUS "[JZFramework] Generated version header: ${JZ_VERSION_HEADER}")
