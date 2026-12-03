set(JZCrashReport_SOURCES    
    JZCrashReport.h
    JZCrashReport.cpp
    JZCrashReportPost.h
    JZCrashReportPost.cpp
)

if(WIN32)
    list(APPEND JZCrashReport_SOURCES
        JZCrashReportWindows.cpp
    )
elseif(ANDROID)
    # Android = Linux 内核(信号/backtrace 同 Linux 版), 但落盘目录用应用数据目录,
    # platform 标记为 "android", 见 JZCrashReportAndroid.cpp。
    # JZCrashReportPost.cpp 依赖 JZNet(JZNetworkAccessManager), Android 构建未纳入 JZNet,
    # 所以这里去掉上报器 —— 崩溃信息仍落盘 + 走 callback(可由宿主自行上报)。
    list(REMOVE_ITEM JZCrashReport_SOURCES JZCrashReportPost.cpp)
    list(APPEND JZCrashReport_SOURCES
        JZCrashReportAndroid.cpp
    )
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND JZCrashReport_SOURCES
        JZCrashReportLinux.cpp
    )
elseif(DEFINED ESP_PLATFORM OR DEFINED CONFIG_IDF_TARGET)
    list(APPEND JZCrashReport_SOURCES
        JZCrashReportEsp32.cpp
    )
endif()

convert_to_abs_paths(JZCrashReport_SOURCES)

# 添加到目标
target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZCrashReport_SOURCES})
target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")

# Windows: dbghelp 用于崩溃时符号化堆栈 + MiniDumpWriteDump
if(WIN32)
    target_link_libraries(${JZ_MODULE_TARGET} PRIVATE dbghelp)
endif()