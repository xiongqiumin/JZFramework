# ---------------------------------------------------------------------------
# agent_cli —— 通过 HTTP 暴露任务提交的 agent
#
# 自己跑一个 JZAgent(直接驱动本地 agent_tool 工具), 通过 HTTP(POST /task + 内置
# 聊天式网页控制台 GET /) 对外暴露。与 agent_node 的区别见 JZAgentCli.h / main.cpp
# 头部注释。
#
# 工具实现全部来自 binary/agent_tool(与本地 code_agent / 远端 agent_node 共用同一份),
# JZAgent 来自 JZFramework。
# ---------------------------------------------------------------------------
# ---------------------------------------------------------------------------
# agent_cli_core —— cli 的"可嵌入"部分(源码引用)
#
# 除了独立 exe, agent_cli_server 也需要它: inproc 模式下 server 把一台 cli 起在
# **同进程的一个线程**里(不再 exec agent_cli.exe), 用同一份代码、同一份配置解析。
# 所以这里必须是静态库, 而不是只编进 exe 的源文件。
# ---------------------------------------------------------------------------
add_library(agent_cli_core STATIC
    JZAgentCli.h
    JZAgentCli.cpp
    JZAgentCliTask.h
    JZAgentCliTask.cpp
    JZGoalAgent.h
    JZGoalAgent.cpp
    JZCliExtraTool.h
    JZCliExtraTool.cpp
    JZNodeLink.h
    JZNodeLink.cpp
    JZHubLink.h
    JZHubLink.cpp
    JZContextCache.h
    JZContextCache.cpp
    JZCliConfigIO.h
    JZCliConfigIO.cpp
)
target_link_libraries(agent_cli_core PUBLIC agent_cli_packet agent_tool)
target_include_directories(agent_cli_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(agent_cli
    main.cpp
)

# 控制面载荷结构: hub_protocol.proto -> jz_hub_pb.h/.cpp (JZDataStream 二进制读写)
# 放顶层: cli 与 server 都要用同一套结构, 协议库 PUBLIC 带出去。
jz_add_proto_json(jz_hub_proto hub_protocol.proto)

# ---------------------------------------------------------------------------
# agent_cli_packet —— 这一族的**线上协议**(执行面 + 控制面)共用静态库
#
# 为什么是静态库而不是放进 JZAgent 模块(以前就放在那儿):
#   * 这两个协议只有 agent_cli / agent_node / agent_cli_server / agent_cli_test 用,
#     框架(JZFramework.dll)里没有任何代码引用它们 ⇒ 放进去等于白占导出面;
#   * 静态库直接编进各自 exe, 互不共享状态, 也就不需要 JZFRAMEWORK_API(见头文件里的说明)。
# 内容: 包类(JZNetPack 派生) + 两个幂等注册函数 JZAgentNodePacketInit/JZAgentHubPacketInit。
# ---------------------------------------------------------------------------
add_library(agent_cli_packet STATIC
    JZAgentHubPacket.h
    JZAgentHubPacket.cpp
    JZAgentNodePacket.h
    JZAgentNodePacket.cpp
)
target_link_libraries(agent_cli_packet PUBLIC JZFramework jz_hub_proto)
# PUBLIC: server/ node/ test/ 这几个子目录里的源文件都按裸名 include 这两个头。
target_include_directories(agent_cli_packet PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(agent_cli PRIVATE agent_cli_core agent_cli_packet agent_tool)

# ---------------------------------------------------------------------------
# agent_cli_console —— 本地命令行控制台(不连 server)
#
# agent_cli 本身是"由 server 调度、只从控制面收任务"的执行代理; 想在本机直接跑一条
# 任务或交互式试一下时不该起 server。本 exe 复用同一套 agent_cli_core: 走 jzCliLoadConfig
# + JZAgentCli::submitTaskForHost, 进程内跑任务并把思考/回复/工具调用打到终端。
# 配置里的 server.* 被忽略; 模型用配置的 llm.models[] 或 --model* 指定。
# ---------------------------------------------------------------------------
add_executable(agent_cli_console
    console/main.cpp
    console/JZConsoleConfig.cpp
)
target_link_libraries(agent_cli_console PRIVATE agent_cli_core agent_cli_packet agent_tool)

# 测试用的大模型接入配置: 测试脚本**不写死**任何端点, 一律读 exe 同目录的 test_llm.json。
# 这里只是"没有就铺一份样例"(见 cmake/copy_if_absent.cmake); 已存在的不覆盖 ——
# 换端点改的是 exe 目录那份, 不是仓库里的模板(test/test_llm.json)。
add_custom_command(TARGET agent_cli POST_BUILD
    COMMAND ${CMAKE_COMMAND}
        -Dsrc=${CMAKE_CURRENT_SOURCE_DIR}/test/test_llm.json
        -Ddst=$<TARGET_FILE_DIR:agent_cli>/test_llm.json
        -P ${JZFRAMEWORK_ROOT_DIR}/cmake/copy_if_absent.cmake
    COMMENT "Place test_llm.json next to agent_cli (sample if absent)")

# ---------------------------------------------------------------------------
# agent_cli_desktop —— Windows 桌面版(托盘常驻的壳)
#
# cli **跑在本进程的一个线程里**(见 desktop_cli/CliThread.xx), 不再 exec agent_cli.exe:
#   · 配置编辑器 + 日志框 + 托盘都在这个 exe 里;
#   · "启动/停止" = 起/停那个线程; agent 卡死压不住界面, 界面卡死也压不住 agent
#     (各跑各的事件循环, 同一进程)。
# 因此要链接 agent_cli_core —— 与独立 exe / agent_cli_server 的 inproc 模式同一份实现。
# ---------------------------------------------------------------------------
if(WIN32)
    add_executable(agent_cli_desktop WIN32
        desktop_cli/main.cpp
        desktop_cli/DesktopCliWindow.h
        desktop_cli/DesktopCliWindow.cpp
        desktop_cli/CliThread.h
        desktop_cli/CliThread.cpp
    )
    target_link_libraries(agent_cli_desktop PRIVATE agent_cli_core JZFramework shell32 user32)
endif()

# test: --loop 端到端等测试(见 test/CMakeLists.txt; 测试脚本与它的验证程序都放在那里)
#   评测程序 agent_cli_test(复用 benchmark/ 用例评测 JZAgentCli)也在 test/ 下面,
#   由 test/CMakeLists.txt 自己 add_subdirectory —— 与其它测试脚本同一处管理。
add_subdirectory(test)

# JZAgentHttpServer: FRP 服务端(frps) —— 与 agent_cli(client 角色 = frpc)配对
add_subdirectory(server)

# node/: 远端被控端(原 binary/agent_node) —— 与 cli 配对的另一半, 放在同一棵树里
add_subdirectory(node)

# mobile/: 手机壳(Android WebView, 只打开 server 网页; 纯 Java 不链 JZFramework)
# 不参与 CMake/VS 构建 —— 用 binary/agent_cli/mobile/build_apk.py 打 APK(见 docs/mobile-ui-design.md §11)。
