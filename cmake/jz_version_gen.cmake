# 由 cmake -P 调用: 抓取 git 信息 + UTC 构建时间, 生成 jz_version.h。
# 入参: JZFRAMEWORK_ROOT_DIR / INPUT_FILE / OUTPUT_FILE
# 宏名见 jz_version.h.in。
find_package(Git QUIET)
if(Git_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} describe --tags --always --dirty
        OUTPUT_VARIABLE JZ_GIT_VERSION
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
        WORKING_DIRECTORY ${JZFRAMEWORK_ROOT_DIR})
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
        OUTPUT_VARIABLE JZ_GIT_COMMIT
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
        WORKING_DIRECTORY ${JZFRAMEWORK_ROOT_DIR})
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --abbrev-ref HEAD
        OUTPUT_VARIABLE JZ_GIT_BRANCH
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
        WORKING_DIRECTORY ${JZFRAMEWORK_ROOT_DIR})
    execute_process(
        COMMAND ${GIT_EXECUTABLE} status --porcelain
        OUTPUT_VARIABLE _jz_git_status
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
        WORKING_DIRECTORY ${JZFRAMEWORK_ROOT_DIR})
    if(_jz_git_status STREQUAL "")
        set(JZ_GIT_DIRTY 0)
    else()
        set(JZ_GIT_DIRTY 1)
    endif()
else()
    set(JZ_GIT_VERSION "unknown")
    set(JZ_GIT_COMMIT "unknown")
    set(JZ_GIT_BRANCH "unknown")
    set(JZ_GIT_DIRTY 0)
endif()

foreach(_v JZ_GIT_VERSION JZ_GIT_COMMIT JZ_GIT_BRANCH)
    if(NOT ${_v})
        set(${_v} "unknown")
    endif()
endforeach()

string(TIMESTAMP JZ_BUILD_TIME "%Y-%m-%d %H:%M:%S" UTC)
get_filename_component(_out_dir "${OUTPUT_FILE}" DIRECTORY)
file(MAKE_DIRECTORY "${_out_dir}")
# configure_file 仅在内容变化时才刷新目标文件时间戳
configure_file("${INPUT_FILE}" "${OUTPUT_FILE}" @ONLY)
