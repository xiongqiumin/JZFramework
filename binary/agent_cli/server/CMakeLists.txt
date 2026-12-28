# ---------------------------------------------------------------------------
# JZAgentHttpServer —— agent_cli 管理服务器
#   控制面(hub) + 后台网页/管理 API + 本机 agent_cli 子进程监管。
#   内网穿透由独立的 jzfrps / jzfrpc 进程负责, 不在本 target 内。
# ---------------------------------------------------------------------------
add_executable(agent_cli_server
    main.cpp
    # ---- 门面: 装配子模块 + 路由表 ----
    JZAgentHttpServer.h
    JZAgentHttpServer.cpp
    # ---- 子模块共享: 状态包 / HTTP 出入口的机械逻辑 / 模块基类 ----
    JZServerContext.h
    JZServerModule.h
    JZHttpUtil.h
    JZHttpUtil.cpp
    # ---- 子模块(各管一个域) ----
    JZAuthModule.h
    JZAuthModule.cpp
    JZStreamModule.h
    JZStreamModule.cpp
    JZTaskService.h
    JZTaskService.cpp
    JZAgentModule.h
    JZAgentModule.cpp
    JZFsModule.h
    JZFsModule.cpp
    JZSiteModule.h
    JZSiteModule.cpp
    JZChatModule.h
    JZChatModule.cpp
    JZKnowledgeModule.h
    JZKnowledgeModule.cpp
    # ---- cli 通信(控制面 + 任务记录 + 在线表) ----
    JZAgentCliServer.h
    JZAgentCliServer.cpp
    # ---- 落盘/号池/鉴权原语/页面运行时 ----
    JZAccountPool.h
    JZAccountPool.cpp
    JZAgentTaskStore.h
    JZAgentTaskStore.cpp
    JZAgentChatStore.h
    JZAgentChatStore.cpp
    # 知识库落盘(knowledge.db): 表结构 + 切块 + 关键词检索
    JZKnowledgeStore.h
    JZKnowledgeStore.cpp
    JZAgentAuth.h
    JZAgentAuth.cpp
    JZSiteRuntime.h
    JZSiteRuntime.cpp
    JZInprocCli.h
    JZInprocCli.cpp
    JZServerExtraTools.h
    JZServerExtraTools.cpp
)

# agent_cli_core: inproc 模式**源码引用** cli(跑在同进程的线程里); process 模式仍 exec 独立 exe
# agent_tool: server 内置 agent 复用同一份终端/文件工具(与 agent_cli 一致)
# jz_hub_proto 经 agent_cli_packet PUBLIC 带出(ctx 与协议共用一套 jz_hub 结构)
target_link_libraries(agent_cli_server PRIVATE agent_cli_core agent_cli_packet agent_tool)

# 管理台网页: 唯一网页源在 binary/agent_cli/server/webui,
#   拷到 <exeDir>/server_web/; 再把仓库唯一的视觉层 web/ui 拷进 server_web/ui。
# standalone cli 不再带网页。
add_custom_command(TARGET agent_cli_server POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}/webui
        $<TARGET_FILE_DIR:agent_cli_server>/server_web
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${JZFRAMEWORK_ROOT_DIR}/web/ui
        $<TARGET_FILE_DIR:agent_cli_server>/server_web/ui
    COMMENT "copy server web (server_web/ + shared ui/)")

# 内置 skills: 拷到 <exeDir>/skills/(部署时铺给 bot 的 <工作区>/.jzagent/skills)
#   源在 binary/agent_cli/skills/<名字>/skill.md —— 与 JZAgent 的加载格式一致。
add_custom_command(TARGET agent_cli_server POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${JZFRAMEWORK_ROOT_DIR}/binary/agent_cli/skills
        $<TARGET_FILE_DIR:agent_cli_server>/skills
    COMMENT "copy built-in skills (skills/<name>/skill.md)")

# 初始化账号库: 随 exe 拷到 <exeDir>/tools/, 现场直接
#   python tools/init_db.py --data <exeDir>/data
add_custom_command(TARGET agent_cli_server POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
        $<TARGET_FILE_DIR:agent_cli_server>/tools
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/init_db.py
        $<TARGET_FILE_DIR:agent_cli_server>/tools/init_db.py
    COMMENT "copy init_db.py")

# 与 agent_cli 同一套静态资源预压缩(见 cmake/precompress_static.py)。
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_custom_command(TARGET agent_cli_server POST_BUILD
        COMMAND ${Python3_EXECUTABLE} ${JZFRAMEWORK_ROOT_DIR}/cmake/precompress_static.py
            $<TARGET_FILE_DIR:agent_cli_server>/server_web
        COMMENT "precompress server web assets (gzip)")
endif()
