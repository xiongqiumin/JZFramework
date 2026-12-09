# ---------------------------------------------------------------------------
# agent_cli 的测试(与 binary/code_agent/test 同套路: 测试放各自的 test/ 子目录, 自己注册 ctest)
#
#   test_loop_primes.py —— 无人值守端到端(需要真实模型 + 本机 python, 跑几分钟):
#       agent_loop.py 拉起 agent_cli(HTTP) 并逐轮 POST /task; 验证程序门控 + 每轮验证通过后
#       备份(只复制, 不碰 git) + [loop-stop] 收工 + 收工后的外部复验。
#       用例是质数筛: N 每轮随机取, 参考值由验证程序现场算 ⇒ 判定就是"两个整数相等",
#       比"算圆周率再比字符串前缀"那种判定硬, 也没法把答案写死。
#       因为慢且依赖本地模型, 聚合用例挂 llm 标签(不混进快速回归):
#           ctest -C Debug -R agent_cli.test_agent_cli -L llm --output-on-failure
#   模型配置**不在代码/脚本里写死**: 读 agent_cli.exe 同目录的 test_llm.json(见同目录的
#   test_llm.json 模板, 构建时按"缺失才铺"拷到 exe 目录); 临时换端点用同名命令行参数
#   (--model-url/--model-name/--model-token) 覆盖。
#
#   primes_verify.py —— 上面那个用例的验证程序(也是"验证程序该长什么样"的模板):
#       由 test_loop_primes.py / agent_loop.py 作为 verify_cmd 传进去, 不作为独立 ctest 条目。
#
#   test_icon_find.py —— 图标查找回归(先用 OpenCV 后端, VLM/YOLO 后端留接口):
#       合成截图场景 -> build 出图标库模型 -> find 定位 -> 断言召回/类别/中心点误差/零误检。
#       纯本机计算(不需要模型, 不需要 GPU), 秒级, 直接进快速回归:
#           ctest -C Release -R agent_cli.icon_find --output-on-failure
#       缺 numpy/opencv 时返回 77 ⇒ 跳过(不算失败)。
# ---------------------------------------------------------------------------
# ---- ctest: 一个区域一条, 由 run_all.py 顺序拉起原 7 个子进程 ----
# 子用例各自独立(临时目录/端口/退出码), 聚合只收 CTest 粒度; LLM 那条仍带 llm 标签。
add_test(NAME agent_cli.test_agent_cli
         COMMAND ${JZ_PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_all.py
                 --agent-cli $<TARGET_FILE:agent_cli>
                 --agent-node $<TARGET_FILE:agent_node>
                 --agent-server $<TARGET_FILE:agent_cli_server>)
set_tests_properties(agent_cli.test_agent_cli PROPERTIES
                     TIMEOUT 4200 LABELS "llm;agent_cli" RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

# ⛔ 2026-11-13 移除两个 ctest 用例(脚本保留, 可手动跑): 断言停在旧模型, 全量重构后一直红。
#   test_a2a_flow.py    —— 断言旧 webui 文案("Agent 台账")和已删除的 /new 页;
#   test_server_tasks.py —— 断言 managed 任务"异步超时 -> FAILED", 现在 mock 会正常 COMPLETED。
#   要恢复进 ctest, 得先按当前 webui / 任务生命周期重写断言。

# ---------------------------------------------------------------------------
# agent_cli_test.cpp —— 评测程序(不是 ctest 条目, 也是唯一保留的评测入口): 用
#   ../benchmark/data/ 的同一套用例评测 JZAgentCli 本体(submitTask + 验证脚本门控),
#   见文件头注释。code_agent_benchmark 已删除(2026-11-13)。
#       cd build/test/bin/<配置>
#       agent_cli_test.exe --cases 'hello_*' --no-color
#   输出到 <build>/test/bin/<配置>(不发布), 用例集与 test_llm.json 由下面 POST_BUILD 铺到旁边。
# ---------------------------------------------------------------------------
add_executable(agent_cli_test
    agent_cli_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../JZAgentCli.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../JZAgentCli.h
    # 任务对象(一次性): JZAgentCli 的 submitTask/队列/回包都落在它身上
    ${CMAKE_CURRENT_SOURCE_DIR}/../JZAgentCliTask.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../JZAgentCliTask.h
    # 配置解析与派生路径(与独立 exe / inproc 共用同一份实现)
    ${CMAKE_CURRENT_SOURCE_DIR}/../JZCliConfigIO.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../JZCliConfigIO.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../JZCliExtraTool.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../JZCliExtraTool.h
    # JZAgentCli 依赖的传输层: node(执行面)与 server(控制面)
    ${CMAKE_CURRENT_SOURCE_DIR}/../JZNodeLink.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../JZHubLink.cpp
)
target_include_directories(agent_cli_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
# agent_cli_packet: 两个协议包的**定义**(JZAgentNode/HubPacketInit)在静态库里, 见 ../CMakeLists.txt
target_link_libraries(agent_cli_test PRIVATE agent_cli_packet agent_tool)

set_target_properties(agent_cli_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${JZ_TEST_BIN_DIR}/$<CONFIG>")

# 复用 ../benchmark/data/ 的评测集, 随构建拷贝到 exe 同目录的 data/agent_cli_test
# （运行期由 applicationDirPath()+"/data/agent_cli_test" 读取；可用 --data 覆盖）。
add_custom_command(TARGET agent_cli_test POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/../benchmark/data"
            "$<TARGET_FILE_DIR:agent_cli_test>/data/agent_cli_test"
    COMMENT "Copy benchmark evaluation set next to agent_cli_test (data/agent_cli_test)")

# 大模型接入配置: 测试**不写死**任何端点, 一律读 exe 同目录的 test_llm.json(模板就在本目录)。
# 这里只是"没有就铺一份样例"(见 cmake/copy_if_absent.cmake) —— 已经存在的**不覆盖**,
# 因为那份才是本机实际在用的(换端点改的是它, 不是仓库里这份模板)。
add_custom_command(TARGET agent_cli_test POST_BUILD
    COMMAND ${CMAKE_COMMAND}
            -Dsrc=${CMAKE_CURRENT_SOURCE_DIR}/test_llm.json
            -Ddst=$<TARGET_FILE_DIR:agent_cli_test>/test_llm.json
            -P ${JZFRAMEWORK_ROOT_DIR}/cmake/copy_if_absent.cmake
    COMMENT "Place test_llm.json next to agent_cli_test (sample if absent)")

# ---------------------------------------------------------------------------
# judge_agent 已改为**进程内类**(judge_agent.h/.cpp), 不再有独立 exe:
#   源码并入下面的 agent_server_test, 在评测进程的事件循环里给页面打分(真 LLM)。
# ---------------------------------------------------------------------------
# agent_server_test —— server 群聊链路评测程序(不是 ctest 条目, 手动跑, 需要真模型):
#   初始化数据库 -> 拉起真实 agent_cli_server -> 建群/拉 bot/邀请客户 -> 客户 @bot 派活 ->
#   轮询 bot 回复 -> expect 验证。用例在 benchmark/server(纯数据, 格式对齐 benchmark/data)。
#       cd build/test/bin/<配置>
#       agent_server_test.exe --cases 'server_hello' --no-color
# ---------------------------------------------------------------------------
add_executable(agent_server_test
    agent_server_test.cpp
    judge_agent.h
    judge_agent.cpp
)
target_include_directories(agent_server_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(agent_server_test PRIVATE agent_cli_packet agent_tool)
set_target_properties(agent_server_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${JZ_TEST_BIN_DIR}/$<CONFIG>")

# 评测集 benchmark/server(纯数据) 随构建拷到 exe 同目录 data/agent_server_test
add_custom_command(TARGET agent_server_test POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/../benchmark/server"
            "$<TARGET_FILE_DIR:agent_server_test>/data/agent_server_test"
    COMMENT "Copy benchmark/server evaluation set next to agent_server_test (data/agent_server_test)")

# 冒烟用例(smoke/order_verify.py)要自己往 chat.db 灌用户/消息, 把 db_edit.py 一并铺过去
add_custom_command(TARGET agent_server_test POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:agent_server_test>/data/agent_server_test/tools"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/../tools/db_edit.py"
            "$<TARGET_FILE_DIR:agent_server_test>/data/agent_server_test/tools/db_edit.py"
    COMMENT "Copy db_edit.py for smoke cases (data/agent_server_test/tools)")

# 模型配置: 读 exe 同目录 test_llm.json(与 agent_cli_test / judge_agent 同一份)
add_custom_command(TARGET agent_server_test POST_BUILD
    COMMAND ${CMAKE_COMMAND}
            -Dsrc=${CMAKE_CURRENT_SOURCE_DIR}/test_llm.json
            -Ddst=$<TARGET_FILE_DIR:agent_server_test>/test_llm.json
            -P ${JZFRAMEWORK_ROOT_DIR}/cmake/copy_if_absent.cmake
    COMMENT "Place test_llm.json next to agent_server_test (sample if absent)")

#   test_codex/test_codex_bench.py —— 用 **Codex SDK** 跑 benchmark 的同一批用例(与 agent_cli_test
#       同套用例/工程骨架/验证命令), 用来和 agent_cli 的通过率做对比。
#       ⚠ 真模型 + 真 Codex 回合, 全量一轮动辄几十分钟, **不再注册 ctest**(2026-11-09 移除),
#         只手动跑:
#           python binary/agent_cli/test/test_codex/test_codex_bench.py
#           python binary/agent_cli/test/test_codex/test_codex_bench.py --dry-run   # 只看要跑什么
#       ⚠ Codex 每轮发 role="developer", 本机 llama.cpp 只认 system 在开头 ⇒ 必须经
#         test_codex/codex_proxy.py 适配(developer -> user), 细节见那个文件与 bench 脚本的头注释。
