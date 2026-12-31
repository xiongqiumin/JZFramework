# Agent 控制面设计：server → cli → node

> **本文是这套架构唯一的文档**：目标与职责划分、协议、配置 schema、取舍、已知缺口与路线图。
> 部署/排障细节以各程序的 `--init` 生成物和 `--check` 输出为准（它们永远与代码同步），这里只保留设计与现状。
>
> 状态：P0（node `link` + `remote_ssh`；节点清单由 server 下发）、P1（模式互斥）、P2（控制通道）、多队列、任务历史
> 均已实现；**P3（日志回传等）与 node 自述（§6.6）未实现**。大包策略未定，见 §4.4。
>
> 2026-11-25 变更：`selfAgent` / `JZServerAgent` 已移除；server 的唯一内置执行体是 `agents[]` 里的
> `JZInprocCli`（同进程线程，仍走本机 hub），可通过 `agents[].tools` 挂载只读 `server_agents` /
> `server_task_query` 代理工具。standalone cli 不再随 exe 部署网页，唯一网页源迁到
> `binary/agent_cli/server/webui`，构建到 `<exeDir>/server_web`。
>
> 2026-12-04 变更：cli 独立 HTTP 入口已禁用，独立 exe 必须配 `server.host` 走 managed；
> `agent_cli_test.cpp` 仍在进程内显式 `startHttp()` 供 benchmark 观察 SSE。

---

## 1. 目标与硬约束

一句话：**server 是唯一对外入口与管理面，cli 是受 server 调度的执行代理，node 是可选远端执行代理，只以一个 `remote_ssh` 工具出现在模型面前。**

六条硬约束（来自需求，实现时不得偏离）：

| # | 约束 | 含义 |
| --- | --- | --- |
| 1 | cli 只走 managed | 独立 HTTP 入口已删除，必须配 `server.host` 连 server |
| 2 | 任务只从控制面来 | cli 不对外开 HTTP，任务经 hub 下发；进程内提交用 `submitTaskForHost` |
| 3 | server↔cli 走 **JZNetClient** | 用框架现成的 `JZNetClient`/`JZNetServer` + 自定义包，不自造协议 |
| 4 | node **预配置、不动态** | 启动时按配置连好；运行期不增删节点；cli 侧暴露为**单个工具**（remote_ssh 语义） |
| 5 | **执行面默认本地** | cli 不挂 node 时自己执行（`terminal_*` + 文件工具），node 是可选旁路 |
| 6 | **node 有两种模式，但角色固定** | `mcp`（起 `JZMcpServer`，行为同现状）/ `link`（起 `JZNetServer`，**不起 MCP**）；两种模式 node 都是 **server**，cli 永远是 **client** |

### 1.1 node 是可选层

**主形态（默认）**：`server → cli ×N`，每台 cli 在**自己那台机器**上本地执行。
分布式执行由"多台 cli"实现，不需要 node。

**保留 node 的理由**：现实里存在"**目标机器不能访问网络 / 装不了 cli**"的场景
（产线设备、只读工控机、客户机器只允许放一个薄代理）。node 在这些位置是唯一可行的执行出口。

判断什么时候该用 node（不是"要不要"，是"哪里用"）：

| 判据 | 装 cli 就够 | 该用 node |
| --- | --- | --- |
| 目标机器能否跑本框架 exe | 能 | 不能（无运行时/系统版本不匹配/不允许装） |
| 目标机器能否访问外网 | 能（要连 LLM 端点） | **不能**（LLM 端点不可达，只能做执行） |
| 是否允许在目标机器上放"决策程序" | 允许 | 只允许放一个薄执行代理 |
| 隔离要求 | 进程隔离够 | 需要独立机器/独立账号做边界 |
| 机器数量 | 几台到几十台 | 大量只读/只执行节点，统一由一个 cli 驱动 |

**结论**：node 是 **optional**，但**保留实现与发布**。文档、配置、默认拓扑不能把它当必经层；
"控制面"（server↔cli）与"执行面"（本地 / node）**彼此正交**——managed 与 standalone 都可能本地执行，也都可能挂 node。

⚠ 一个必须提前说清的边界：**node 不需要外网**（它不连 LLM），但需要**被 cli 连上**（两种模式都是 server 角色，
要入站可达）。若目标机器连入站也不通（只有出站权限），得改用反连（`connect:"dial"`）——见 §6.1.3。

### 1.2 验证面：统一在 cli 跑

`runVerifyAsync` 用 `JZProcess` 在 **cli 本机** 起进程，`cwd = m_config.rootDir`。

**不引入 `verify_host`。** 验证跑在哪台机器，取决于验证代码怎么写：
读 cli 本地文件/本机进程的，本来就该在 cli；要看远端状态的，让验证命令自己够过去
（`curl` 打 node 上的服务、共享盘、调 node 暴露的接口）。

必须认下的两个后果：

| 场景 | 后果 |
| --- | --- |
| `verify_cmd` 读的是 **node 本地路径** | ❌ 永远失败（`No such file`）→ 模型一直改、一直撞，白烧轮次 |
| cli 本机恰好有**同名旧文件** | ⚠ **假通过**（比假失败危险得多）：任务没做成却判 `success`，直接污染通过率 |

⇒ 写验证命令的硬要求：**验证读的那份东西，必须是本次任务真的产出的那份**。
路径要能唯一定位到产物；跨机时用网络接口，或用带 `taskId`/随机串的唯一名，
别让它能撞上本机旧文件。机器可执行的约束尚未做，见 §13。

### 1.3 明确不做

- ⛔ 不做运行期动态加/删 node（不搞"注册中心发现节点"）；
- ⛔ 不做 server 侧的 agent 自动扩缩容 / 任务队列持久化（只做"在线就派、离线就拒"）；
- ⛔ 不在 node 上发明第二套协议（node 是执行面，不是控制面参与者）；
- ⛔ 不在 cli 里加"多轮调度"（跑几轮/何时停归提交方，是既有约定）；
- ⛔ cli 不承担端口暴露/打洞（那属于网络层：WireGuard / Tailscale / `ssh -L` / 独立 frpc 进程）；
- ⛔ 不做 `verify_host`（理由见 §1.2）。

---

## 2. 三个平面

| 平面 | 协议 | 承载 | 谁发起 |
| --- | --- | --- | --- |
| **控制面** | JZNet（TCP + 握手 token + ChaCha20） | 注册 / 心跳 / 任务下发 / 取消 / 事件回传 | **cli → server（出站，穿透 NAT）** |
| **任务面** | 同上（packet）或 cli 本地 HTTP（仅 standalone） | 提交一次任务、拿一次回包 | 提交方 / server |
| **执行面（本地，默认）** | 进程内 `JZVirtualTerminal` + 文件工具 | `terminal_*` / `read_file`… | cli 自己 |
| **执行面（远端，可选）** | **JZNet（`NodePack_exec`）**：node `link` 模式起 `JZNetServer`，cli 用 `JZNetClient` 连 | `remote_ssh` 一条命令 | **cli → node** |

关键点：**控制面由 cli 主动连 server，执行面也由 cli 主动连 node** —— 整条链路上 cli 是唯一的 client，
server 与 node 都是 server 角色。这样内网机器不需要 frp、不需要端口映射，两端也不必知道 cli 的地址。

---

## 3. 两种运行模式

```
(A) standalone
   提交方/浏览器 ──HTTP──► cli :8080 ──► JZAgent ──► 本地工具 / remote_ssh(node)

(B) managed
   server :8088（管理台/API，默认 HTTPS 单向；鉴权待接入 token）
        ▲  JZNetClient 出站连接（token）
        │
      cli（无 HTTP）──► JZAgent ──► 本地工具 / remote_ssh(node)
```

### 3.1 模式判定

配置驱动，**不由命令行开关决定**（与"命令行只有 `-c/--init/--check/-h`"的既有约定一致）：

```
server.host 非空  → managed
server.host 为空  → standalone
```

### 3.2 启动分支（`binary/agent_cli/main.cpp`）

```cpp
JZAgentCli cli;
if (!cli.init(config, err)) return 1;

// 远端节点不在启动时建：连上 server 后由 nodeConfig 包下发（定义真源在 server），
// 见 JZAgentCli::applyNodeConfig；清单为空 ⇒ 工具表里没有 remote_ssh。

if (config.managed())
    cli.startServerLink();   // JZNetClient 连 server；不建 JZHttpServer
else
    cli.startHttp();         // POST /task + 网页控制台
return app.exec();
```

### 3.3 互斥规则表

| 能力 | standalone | managed |
| --- | --- | --- |
| `JZHttpServer`（`/task` `/info` `/events` `/reset` `/terminal*`） | 起 | **不起** |
| 网页控制台 `http/` 静态资源 | 起 | **不起** |
| `JZNetClient`（连 server） | 不连 | 必连 |
| 任务来源 | 外部 `POST /task` | server 的 `taskSubmit` |
| 取消/重置 | `POST /reset` | `taskCancel` / `reset` 包 |
| 诊断 | 网页 + curl | **只能靠 server 侧视图**（见 §13） |

⚠ 这条最容易漏：`POST /reset` 是长程装置/评测脚本杀任务的正规手段（`agent_cli.py` 超时就靠它）。
managed 模式下必须有等价的 `taskCancel` 包，否则任务没法中断。

---

## 4. 控制通道协议

### 4.1 传输

复用 `JZNetClient` / `JZNetServer`（`JZNet/JZNetClient.h`、`JZNet/JZNetServer.h`）：

- 客户端：`setToken()` → `connectToHost(ip, port)` → `sigConnected` → `sendPacket()` / `sigPacketReceive`；
- 服务端：`setToken()` → `listen(port)` → `sigAccept` + `nextPendingConnection()` → `sigPacketReceive(connId, pack)` / `sendPacket(connId, pack)`；
- 握手由框架内部完成：`JZNetPackHand(nonce)` → `JZNetPackHandRes`，双方用 `"JZ" + nonce + token` 派生
  ChaCha20 密钥，**之后的包都是加密的**（见 `JZNet/JZNetClient.cpp` 的 hand 分支）。

**分层：传输层只有一份口令，身份与凭据在应用层 hello**

- 传输口令 = server 的 `hub.token` / cli 的 `server.hubToken`，**所有 cli 共用一份**。它只负责加密，
  `JZNet` 不比对内容、不认身份；两端不一致（或只有一边配了）就是"TCP 连上、包解不开、永远不上线"。
  两边都为空 = 明文传输。
- 接入凭据 = 每台 cli 自己的 token（管理台「CLI」页注册/重置给的那一份），**随 `hello` 上报**，
  server 按 `hello.agentId` 查注册表核对；不通过就回 `helloAck(ok=false, error=原因)` 并断开。
  这把"谁能上线"收在业务层，传输层保持单一，不掺 per-client 逻辑。
- 注册表是 server 的 `data/agents.json`（每台一条：token/enabled/nodes/展示信息），token 必须**可逆**存
  （明文 + 600），管理台注册/重置那一次回明文，列表只回 `enabled`（在表里 = 已注册）。
- node 的 `link` token 是另一套"进程级一份"（`JZNetServer::setToken`）：node 是执行面，不走 cli 注册表。

### 4.2 包类型

集中在一个头文件（仿 `JZFrpPacket.h` + `JZFrpPacketInit()`）。两套包号不冲突：

- node 执行面 `NodePack_*`：`NetPack_user + 1` 起（1000…）；
- server↔cli 控制面 `HubPack_*`：`NetPack_user + 101` 起（1101…）。

```cpp
enum {
    HubPack_hello = NetPack_user + 101,  // cli -> server
    HubPack_helloAck,                    // server -> cli
    HubPack_heartbeat,                   // cli -> server
    HubPack_taskSubmit,                  // server -> cli
    HubPack_taskCancel,                  // server -> cli
    HubPack_reset,                       // server -> cli
    HubPack_taskEvent,                   // cli -> server
    HubPack_taskEnd,                     // cli -> server
    HubPack_fsReq,                       // server -> cli: 文件操作(列/读/建/改名/删)
    HubPack_fsRes,                       // cli -> server
};
void JZAgentHubPacketInit();   // 两边启动时各调一次（在 JZNetPackInit 之后）
```

> `logAppend`（日志回传）属于 P3，**包与实现都还没有**，见 §13。

⚠ 注册时机：必须在 `JZNetPackInit()`（`JZApplication` 构造时已调用）**之后**
`JZNetPackManager::instance()->registPack<T>(type)`，否则收到的是 "unknown packet"。

### 4.3 消息表

| 方向 | 包 | 字段 | 说明 |
| --- | --- | --- | --- |
| cli→server | `hello` | `agentId, name, version, rootDir, modelName, nodes`（JSON 数组字符串） | 上线自报 + 节点清单 |
| server→cli | `helloAck` | `ok, error, acceptTasks, serverTimeMs` | `ok=false` 断开重连；`acceptTasks=false` 时只上报不接任务（维护模式） |
| cli→server | `heartbeat` | `busy, round, taskId, nodes` | 5s 一次；**节点上下线/忙闲靠它刷新**，不额外发包 |
| server→cli | `nodeConfig` | `nodes[]`（name/host/port/token） | 这台 cli 该连哪些 link node。**定义真源在 server**（管理台「CLI」页，落 `data/agents.json`）；`helloAck` 之后立刻发一次，后台改动再推一次，语义是"以这份为准"（一致的连接复用，变了/没了的断开，新的建连） |
| server→cli | `llmConfig` | `models[]`（name/url/token/contextWindow/thinking/vision）+ `selected / netTimeoutMs / thinking / body` | **模型清单的唯一真源在 server**（`server.json` 的 `llm` 段；配了 `pool` 时由号池的模型声明生成）；`helloAck` 之后立刻发一次（否则 cli 一个模型都没有）。cli 收下后整体替换模型候选，配置文件里不再有 `llm` 段（独立运行/测试仍可写，会被下发值覆盖） |
| server→cli | `taskSubmit` | `taskId` + `/task` 的全部字段（JSON 字符串），含 `llm`（本次任务的模型端点） | 语义与 `POST /task` **完全一致**，cli 直接复用 `submitTask()` |
| server→cli | `taskCancel` | `taskId` | 只取消**指定**任务（排队或在跑）；取消全部用 `reset{scope:"task"}` |
| server→cli | `reset` | `scope`（`task` / `history`） | `task` = 取消全部任务；`history` = 只清对话历史 |
| cli→server | `taskEvent` | `taskId, type, data` | **`type` 直接复用现有 SSE 的取值**：`thinking/reply/tool_call/tool_result/verify/error/context_compress/context_history/task_start/task_end` |
| cli→server | `taskEnd` | `taskId, result`（JSON） | 一次任务一次，务必送达（见 §5.3） |

**不做第二套事件语义**：模型在干什么（think / tool_call / verify）这套词已经在 SSE 里定死了，
packet 里换名字只会让两套 UI 对不上。

**号池（`server.json` 的 `pool` 段，可选）**：配了 `pool.accounts[]` 就启用，否则走上面的
`llm` 清单（兼容旧配置 / 测试）。启用后：

- 一个"号" = 端点 + token + 额度（日/月，单位元）+ 支持的模型清单；每个模型声明
  `name / contextWindow / thinking / vision`。**bot 与 cli 都只写模型名**，其余全部在这里；
- server 在 `taskSubmit` 前按模型名借号，把 `llm` 塞进任务（`LlmModel`：name/url/token/
  contextWindow/thinking/vision）。cli 收到就用，同名条目替换（`find()` 取首个匹配）；
- **会话粘性**：键 = `contextId`。同一会话多轮优先同一个号（prompt cache、行为一致）；
  号冷却/超额/被删/在途超上限才换，并重写归属；并发溢出只影响当次选择，不改归属；
- **结算**：任务终态后用记录的 `state`/`billing.cost` 回填：成功累计用量，超额转
  `exhausted`（跨天/跨月自动复活）；401/403 转 `disabled`；429/其它失败按
  `retryAfter`/30s 冷却；**取消/被拒/结果未知只退租，不算号的错**；
- 池是**纯内存**的：重启后用量与粘性清零（丢粘性只多一次 cache miss）。账号 `id` 是进程内
  自增，外部要持久化请存 `name`。

### 4.4 大小与截断

- 单包上限默认 **10MB**（`JZNetPackManager::s_maxPackSize`，可用 `setMaxPackSize()` 调整）；连接级收/发缓冲默认
  `-1`（不限制，`JZNET_MAX_RECV/JZNET_MAX_SEND`），超限保护由单包上限和真正的发送/接收逻辑负责；
- **不做分片**：重组要状态机 + 超时，而收益只覆盖"想一次看几 MB 日志"这种 UI 和模型都不需要的场景。
  要全文就先 `tail`/重定向到文件再分段读（模型侧做法）。
- **控制面 JSON 载荷压缩**：agent_cli/server 同版本发布，都带 zlib 解压。`taskSubmit.body`、
  `taskEvent.data`、`taskEnd.result`、`fsRes.body` 末尾带一个 `encoding` 字节
  （0=原始，1=zlib），压缩后更大就保持原样。
- **终态只走 `taskEnd` 包**：cli 的 `task_end` 只发本地 SSE，不再作为 `taskEvent`
  上报；server 收到 `taskEnd` 后补一条尾巴 `task_end` 事件并广播，避免完整结果发两份。
- 上行（cli→server，`JZHubLink` 里的 `capPayload`）：
  - 先尝试 zlib；压不下来且 `taskEvent.data` 超 **96KB**、`taskEnd.result` 超 **160KB**
    ⇒ 换成 `{truncated:true, bytes, preview:"<头 4KB>"}`；
  - **不硬切 JSON**（切坏会让 server 解析失败）；
  - 余量是给包头与键名留的，数值远低于 10MB 的包上限。
- 下行（server→cli）`taskSubmit` 由 `hubPackSendable()` 预检；续聊 ctx 超包预算时，
  server 按完整轮次裁最老 history，必要时再裁大正文/图片参数，并写回 ctx 文件，
  仍装不下返回 413；预检失败的连接按现有网络机制断开，不让 `formatPacket` 记 FATAL。
- **浏览器侧**：普通/异步 JSON 都按 `Accept-Encoding` 做 gzip/deflate；静态资源在构建
  输出目录生成 `.gz` 变体，由 `JZHttpStaticFiles` 命中；SSE slim 帧很小，不额外压缩。

### 4.5 心跳、重连、离线

| 参数 | 值 | 说明 |
| --- | --- | --- |
| 心跳间隔 | 5s | cli 主动发 `heartbeat`；忙闲变化时立刻多发一次 |
| 判离线 | 20s | server 每 5s 扫描，超过 4 个周期没收到即置 `offline`，管理台灰色 |
| 重连退避 | 1/2/4/8/…/30s 封顶 | cli 侧 `sigDisconnected` 后按序重试，成功后清零 |
| 重连补发 | `hello` + 最新状态快照（`busy/round/taskId/nodes`） | 让 server 重建视图 |

⚠ 判定必须靠心跳而不是 TCP 断开：拔网线/休眠时 socket 仍"通"，断开信号等不到。

---

## 5. 任务生命周期

### 5.1 正常路径

```
提交方 ──POST /api/tasks{agentId, ...}──► server
                                          │ 选 agentId（离线 → 404；忙闲交给 cli 队列）
                                          ▼
                                    taskSubmit ──► cli
                                                   │ submitTask()（队列调度）
                                                   │ ├─ taskEvent(thinking/reply/tool_call/tool_result/verify)…
                                                   ▼
                                              taskEnd ──► server（归档）
                                                             │
提交方 ◄────────────── 200（同步等待式）／或先返 202 + 轮询任务记录 ───────────────┘
```

- **任务在 cli 里跑**：LLM 调用、验证循环、重试预算、长期记忆全不动；server 只做转发与聚合。
- server 的 `/api/tasks` 两种回包方式：`wait:true`（默认，等 `taskEnd` 回 200），
  `wait:false` 先回 `202 {taskId}` 再轮询任务记录。两种方式都登记同一个超时与取消生命周期；网页使用后者。
- server 侧超时 `task_timeout_ms`（默认 900000 ms）：先发 `taskCancel`，同步提交方收 `504`，异步只落历史。

`taskSubmit` 就是现有 `POST /task` 的请求体，`taskEnd` 就是它的回包（语义完全一致）：

| 请求字段 | 说明 |
| --- | --- |
| `prompt` | 任务文本（与 `images` 至少一个非空） |
| `images` | dataURL / http 链接数组，或 OpenAI `messages` 里的 `image_url` |
| `verify_script` / `verify_cmd` | 验证脚本文件 / 直接命令（`verify_cmd` 优先） |
| `verify_timeout` / `max_verify_rounds` | 覆盖配置里的 `verify.timeoutMs` / `verify.maxRounds` |
| `max_retries` / `max_fix_retries` / `retry_delay_ms` | 覆盖 `llm.*` 的重试预算 |
| `use_memory` | `false` = 本次不注入长期记忆 |
| `wait` | 仅 server：`false` 立刻回 202 |

| 回包字段 | 说明 |
| --- | --- |
| `status` | `success` / `failed` / `cancelled` |
| `verify_rounds` / `retries`（`retries_transient` / `retries_fix`） | 轮次与重试统计 |
| `agent_reply` / `last_verify_output` / `error` | 结论、最后一次验证输出、失败原因 |

### 5.2 取消与重置

| 场景 | 消息 | cli 行为 |
| --- | --- | --- |
| 提交方主动取消 | `taskCancel{taskId}` | 只取消指定任务（排队或在跑，含验证、本地后台命令与对应远端 exec），不影响其他队列；回一次 `taskEnd{status:"cancelled"}` |
| 取消全部 | `reset{scope:"task"}` | 排队任务逐条回 `cancelled`，各队列各自收尾 |
| 清会话（换新任务前） | `reset{scope:"history"}` | 只清对话历史，不动在途任务 |
| server 判定卡死/超时 | `taskCancel` + 记审计 | 同第一行 |

取消收尾期间**禁止重入派发**（否则排队任务会在收尾途中有被派出去）。

### 5.3 断线与崩溃

| 情况 | 处理 |
| --- | --- |
| cli 与 server 断连、任务仍在跑 | 任务继续在 cli 本地跑；记录标 `lost`；同步提交方（还在等）回 502。当前不缓存、不重连补发 `taskEnd` |
| cli 进程被杀 | server 侧该连接断 → 标 offline；在途任务标 `lost`，不重试（重试由提交方决定） |
| server 重启 | cli 按退避重连；server 用 `hello` 重建视图；载入历史时把 `running` 一律改 `lost`，**不恢复**未完成任务（避免重复执行） |
| 任务提交时 agent 忙 | server 不拦截，交给 cli：有空闲队列就执行，全忙按 `task.maxPending` 排队，排满才拒绝 |

铁律：`timeout/lost/cancelled` 等终态一旦形成，迟到的 `taskEnd` 不得覆盖。

### 5.4 子任务（verify / delegate 同构）

一条任务可以**把活交给另一条任务链**去做，结果异步回收。两种子任务走**同一条链路**：

| | 评审子任务（Goal/LLM 验证） | bot 互派（`call_bot`） |
| --- | --- | --- |
| `origin` | `"verify"` | `"chat"` |
| 发起方 | cli 的 `requestVerifyTask()`（`HubPack_verifyTaskReq`） | cli 工具 `call_bot`（`HubPack_botCallReq`） |
| 执行体 | cli 进程内的 goal agent（`JZAgentCliTask::m_verifyAgent`） | 目标 bot 那台 cli 上的普通任务 |
| **是否派发** | **不派发**（只给 taskId + 落记录 + 回 ack） | 派发（`taskSubmit`） |
| 独立工作区 | 沿用父任务的 `project` | `bot.dir`（`botWorkspaceOf`） |
| 独立上下文 | `verifyContextId`（同一父任务**跨轮复用**） | 群聊链 `chatContextIdFor` |
| 回收 | 结论经 `evaluate` 回调回喂主 agent；父终态时 `finishVerifyChild` 兜底 | `wakeParentOf` 把回复回喂父 bot（`recordContinue`） |

唯一入口是 **`JZTaskService::submitChild(spec, extraBody, ack, error)`**：
解析目标 cli（`spec.agentId` 空 = 跟父任务，**跨 cli 本来就支持**）→ 组 A2A body →
合并调用方的 `extraBody`（群专属字段 `channelId`/`groupContext`/`bot`/`botConfig`）→
走同一个 `submitTask()`（借号、落记录、下发、事件回流一行不重复）。

⚠ 三条必须知道的：

1. **verify 子任务不派发**。派下去 cli 会把它当普通任务（建任务对象 + `setTaskId`），
   于是 `m_taskId` 变成子任务 id，下一轮 `requestVerifyTask` 就把上一条子任务当父任务传上来
   —— `verifyContextId` 永远复用不上，评审 prompt 越攒越长（2026-12-30 实测过）。
   同理在线表的 `busy/taskId` 也不能改：那台 cli 正在跑的是**主任务**。
2. **verify 的 ctx 跨轮复用**。goal agent 是跨轮保留的（它的历史一轮一轮往上长），
   每轮新建 ctx 就等于把上一轮的评测依据丢掉。首次为空时按 `ctx-<子任务id>` 占位，
   真 id 回填到父任务的 `verifyContextId`，之后每轮显式带它。
3. **回收是任务链路的一部分**，不归群聊：`wakeParentOf` / `retryChildWakes` 在
   `JZTaskService` 里（原先在 `JZChatModule::chatWakeParent`）。群专属的收尾
   （ChatRun / typing / bot 状态广播）照样做，走 `m_srv->chat()`。

---

## 6. node（`mcp` / `link` 两种模式）与 `remote_ssh`

### 6.1 定位

node 是**可选的远端执行代理**（§1.1）：装在目标机器上，不做决策、不连 LLM。
`link` 模式下它只做"执行一条命令 + 权限审核"；`mcp` 模式下它就是现成的被控端 MCP server。
**节点清单的定义真源在 server**（2026-12-11 起）：管理台「CLI」页维护每台 cli 的 `nodes[]`
（落 `data/agents.json`），cli 配置文件里**没有**这一项 —— `helloAck` 之后与后台改动时经
`nodeConfig` 包下发，cli 做差集（一致的连接复用、变了/没了的断开、新的建连）。运行期只允许
"连不上 → 标 offline"，节点的增删改在后台做，不在任务里做。

两条与"必要性"直接相关的规则：

- `nodes[]` 为空 ⇒ 纯本地执行，**工具表里不出现 `remote_ssh`**（不注册空工具、不给模型一个永远报错的入口）；
- 挂了 node 之后，本地工具**照旧存在**——本地与远端是同一个工具的两个目标，不是二选一。
  这也是"本地终端 + ssh"的自然模型，不需要再造概念。

#### 6.1.1 验证在哪跑（统一在 cli）

| 任务执行在 | `verify_cmd` 在哪跑 | 结果 |
| --- | --- | --- |
| local（默认） | cli 本地（`runVerifyAsync`，`cwd=rootDir`） | 正常 |
| node，验证只需本机/网络可达 | cli 本地 | 正常 |
| node，验证要读 node 的**本地路径** | cli 本地 | ❌ 一直 `No such file` |

- ✅ 成立：验证检查本机东西，或经网络访问远端（HTTP / DB / 共享盘）；
- ❌ 不成立：验证直接读 node 上的本地路径；
- ⚠ 更危险：cli 上有陈旧同名文件 → **假通过**（§1.2）。

同理，`verify_script` 一直是"cli 工作区里选一个脚本"，跨机时它同样只在 cli 侧有意义。

#### 6.1.2 node 的两种模式

**角色是固定的：node 永远是 server，cli 永远是 client。**

| 模式 | 起什么（server 角色） | 谁连它（client 角色） | 用途 |
| --- | --- | --- | --- |
| **`mcp`（默认，单独用）** | `JZMcpServer::listenHttp` ⇒ `/mcp`，工具面**与现状一致**（`terminal_*` + 文件工具） | `code_agent` / 任意 MCP 客户端 | 独立被控端，不改现有用法 |
| **`link`（配合 cli）** | **不起 MCP**；起 `JZNetServer` + token，只处理 exec 包 | cli 的 `JZNetClient` | `remote_ssh` 的执行后端 |

配置 `mode: "mcp" | "link"`，默认 `mcp`（现有部署升级后行为不变）。两种模式**只有一个在跑**，不会同时监听两个端口。

整条链路上只有 cli 是 client，另两端都是 server，这是刻意的对称：

```
   server（JZNetServer）  ◄── JZNetClient ── cli ── JZNetClient ──►  node（JZNetServer）
                     控制面                             执行面
   node（JZMcpServer）    ◄── MCP client ── code_agent / 第三方       ← mcp 模式时才存在
```

- 好处一：cli 只需要"会连"，两端都不需要知道对方的地址（server 不用配 cli 的 IP，node 也不用配 cli 的 IP）；
- 好处二：`link` 与 `mcp` 对 node 而言只是"换一个 server 实现"，审核/执行那套代码完全共用。

两条硬规则：

- `link` 模式**没有 tools/list、没有 MCP 断连语义**，只有一个隐含的 `exec`；
- **"多节点"这件事只在 cli 侧存在**：cli 连多少个 node 由 `nodes[]` 决定，node 自己不知道有兄弟节点。
  这正是放弃"每个 node 一个 MCP server"的原因 —— 多台 MCP server 在模型侧会变成
  `node1__run` / `node2__run` 一堆名字，还得让模型自己挑；收到一个 `remote_ssh(host=...)` 后
  路由完全在 cli 内部完成，模型只看见一台"虚拟的 ssh"。

#### 6.1.3 连通性（node 能不能放在无网机器上）

| 要求 | mcp 模式 | link 模式 |
| --- | --- | --- |
| **入站可达** | 必须（cli/客户端 `POST /mcp`） | **必须**（cli 连 node 的 `JZNetServer`） |
| 出站外网 | 不需要 | 不需要 |
| 出站内网 | 不需要 | 不需要 |

**node 全程不需要外网**（不连 LLM、不下载），这正是它能放在无网设备上的理由；它只需要被 cli 连上。

⚠ 边界情况：目标机器连**入站**都封了（只允许出站）⇒ 两种模式都不成立。此时要加 `connect: "dial"`：
node 用 `JZNetClient` 主动连 cli（或 server）的 `JZNetServer`，cli 把这条连接同样包成 `remote_ssh`。
**第一版不做**，只在配置里预留字段名。

### 6.2 cli 侧只暴露一个工具

模型侧只看到一个工具（多节点靠 `host` 参数路由）：

```
remote_ssh(host, command, timeout_ms?)   // 2026-12-11 起没有 action/session/cwd 参数

> ⚠ 2026-11-11：`action=query/cancel`、`background`、`run_id`、`tail/grep/incremental` 均已删除。
> 现在只有"跑一条命令、同步回输出"；后台写 `&` + 重定向，之后 `cat` 日志。
> 本节其余内容是当时的协议设计记录（`NodePack_termQuery` 包还留着，节点只回一句"不再保留运行记录"）。
```

| 参数 | 说明 |
| --- | --- |
| `action` | `run`（默认）/ `query` / `cancel`；同一个工具按动作分发 |
| `host` | `nodes[]` 里的 `name`；空 = 唯一/默认节点 |
| `command` | **整条交给 shell**（`\|`、`>`、`&&`、通配符、`$VAR` 都生效）；`action=run` 必填 |
| `cwd` | 工作目录（相对路径按该 node 的会话目录解析）；节点侧走 `changeDir` 换目录，**不再拼进命令串**（拼串会把 `$()`/反引号带进 shell，绕过审核）。注意会话 cwd 是持久的 |
| `timeout_ms` | 前台超时，默认 120s，上限 15min（与本地 terminal 前台一致）；后台不设 |
| `background` | `run`：`true` = 节点**立刻回 `started`**（不等命令结束），之后用 `query` 取状态/日志。命令仍占着节点那唯一的前台终端 |
| `run_id` | 由执行结果给出，**带节点前缀**（`line1:r3`），据此路由回节点；`cancel` 必填，`query` **可省略 = 该节点最近一次运行**（与本地 `terminal_query` 同口径） |
| `tail` / `grep` / `incremental` | `query` 的过滤：最近 N 行 / 子串（不区分大小写）/ 只取上次之后新增 |

返回是**一段文本**（不是 JSON），模型直接读：

```
[node line1] run_id=line1:r1 exit=0 320ms  cwd=c:/a/b/c/line1
<stdout/stderr 合流输出>

[node line1] 已启动 run_id=line1:r2 (后台运行, 不设超时); 用 action=query 查日志/状态, action=cancel 停掉

[node line1] line1:r2 运行中 [后台]  累计 3 行
...
```

前台失败时首行变成 `失败(...)` 或 `超时`，并附 `error` 原因。
**退出码非 0 不算失败**（2026-12-30 起与本地 `terminal_run` 对齐）：首行仍 `exit=0`，
后面附一行中性的 `[退出码 N]`（`grep` 0 匹配退出 1 就是典型，不该被读成"工具调用失败"）。
为此 `JZVirtualTerminal::RunCallback` 多带一个 `exitCode` 参数，`JZAgentNode` 也把它填进
`JZNodePackExecResult::exitCode`（以前一直是 -1，cli 只能打印笼统的"失败"）。
`query` 的游标推进在 node 侧
（`advanceRunReadPos`），所以 `incremental=true` 轮询不会把同一段日志反复灌进上下文。
**没有常驻 shell**，`cd`/`export` 不跨命令（与 node 现有语义一致，见 `JZAgentNode::buildInstructions`）。

### 6.3 为什么在 cli 侧收成一个工具

| 做法 | 模型看到 | 问题 |
| --- | --- | --- |
| 每个 node 一个 MCP server，工具直接挂进 agent | `node1__terminal_run`、`node2__terminal_open`… | 工具表爆炸；模型要自己挑节点；`terminal_open` 这类会话管理会被误用 |
| **cli 注册一个 `remote_ssh`，内部按 host 路由** | 1 个工具 | 节点对模型不可见，挑选由人（配置的 default）或 `host` 参数决定 |

`link` 模式下 node 只实现 `exec`，所以工具语义天然对齐；`mcp` 模式的工具面**保持不变**（给别的 MCP 客户端用）。

> 2026-12-08：曾加过**第二个**工具 `node_file`（本机 ⇄ 节点传文件，按 `host` 路由），方法集与 `file_sync`
> 一致，见 §6.7。2026-12-29 已移除该工具入口（保留底层 `JZNetFileTrans` mesh 通道），文件传输工具只留
> `file_sync` / `bot_file`。

**代价（要认）**：`background` / `query` / `cancel` 已经有（走同一个工具的 `action`），但**没有流式**：
`terminal_run` 的 `stream=true` 靠 MCP 的逐块通知，JZNet 侧没接 `onChunk`，所以长命令只能
"后台起 + `action=query` 轮询"。另外前台单次回包的 output 仍按 120KB 头尾裁剪（全文在节点运行记录里，
用 `query` 取）。

### 6.4 cli→node 传输：JZNet（`NodePack_*`）

与 server↔cli 同一套框架（`JZNetClient`/`JZNetServer` + token 握手加密），只是包类型与端口不同：

| 方向 | 包 | 字段 |
| --- | --- | --- |
| cli→node | `NodePack_hello` | `clientId, cliVersion`（node 侧做日志/审计；不做路由） |
| cli→node | `NodePack_exec` | `runId, command, cwd, timeoutMs, background, session`（`session` 指定落到哪台终端，空 = 默认终端；追加字段，老版本读成空串，等价于全用默认终端） |
| node→cli | `NodePack_execResult` | `runId, ok, exitCode, timedOut, durationMs, cwd, output, error, started`（`output` 为 stdout/stderr 合流；`started=true` 表示后台已启动、不是最终结果） |
| cli→node | `NodePack_execCancel` | `runId, session`（任务取消、reset、超时、或 `action=cancel`；只停"该会话当前那条 runId"） |
| cli→node | `NodePack_termQuery` | `runId, tail, grep, incremental`（等价 `terminal_query`；过滤在节点侧做） |
| node→cli | `NodePack_termQueryResult` | `runId, found, running, ok, background, timedOut, exitCode, durationMs, totalLines, firstLine, readPos, text, error` |
| node→cli | `NodePack_helloAck` | `ok, error, nodeName, version, rootDir, shell`（完整自述设计见 §6.6，未实现） |
| cli→node | `NodePack_ping` | `clientId`（保活，5s 一次，握手成功后立刻发第一发） |
| node→cli | `NodePack_pong` | `atMs`（ping 的回应；cli 目前不据此判定） |

实现要点：

- **模型侧的会话**：`remote_ssh` 只有 `host/command/timeout_ms`，**没有 `action` / `session` / `cwd`**；
  每次调用由 cli 从空闲终端里轮转分配一台（`q0..q7`），跑完归还。`open`/`close`/`list`
  与 `NodePack_sess` 协议包已在 2026-12-11 **全部删除**（终端由 cli 分配，模型无从管理也不需要）；
- **多终端 / 并发**：一台 node 上按「连接 + session」持有多台终端（`map<conn, map<session, terminal>>`），
  每条终端同一时刻只跑 1 条命令，**同 session 再发就直接回「忙」，不排队**；
  `maxSessions` = 每条连接最多几台终端，`maxConcurrent` = 每条连接最多几条命令同时跑（部署时为 8）；
  cli 侧 `m_pending` 按 runId 存多条在飞命令，与节点上限一起放开后最多 8 条并发；
- **终端生命周期 = 连接生命周期**：连接断（或被保活判死）就把这条连接名下所有终端销毁
  （析构会 kill 在跑的命令），不做空闲回收 —— 与 shell 的语义一致（终端没了，前台任务跟着死）；
- **超时双保险**：cli 侧 timer 到点发 `execCancel` 并本地收口；node 侧也用 `timeoutMs` 兜底杀进程树；
- **保活**：`NodePack_ping` 每 5s 一次，node 侧 5s 扫一次、**20s 没收到就按掉线处理** ——
  停掉该连接在跑的命令 + 关连接（对面走退避重连）。这是"按 shell 的语义"：终端没了，前台任务跟着死，
  不做断线续跑/补发。socket 半开（拔网线/断电/休眠）只有靠它才发现，TCP 自己不会报断开。
  ⚠ 只对**发过 ping 的连接**做判定，老版本 cli 不会因为不发 ping 被误杀；
- **任务取消**：`endLoop()` 按发起队列的 owner 取消对应 `remote_ssh`，不误停其他队列共享连接上的命令；
  node 侧只停 `activeRunId` 与 runId 映射一致的那条（旧 runId 一律忽略），避免误杀后来者；
- **多 cli**：`(连接, runId)` 才是节点的映射键 —— cli 的 runId 是它自己按"节点别名+序号"生成的，
  两台 cli 会重名（都是 `line1:r1`）。连接断开时清掉该连接的全部映射并停掉它在跑的命令；
- **会话状态**：link 模式也是**无状态执行**（`JZVirtualTerminal` 每条命令 `resetState`）——
  `cd` / `export` 只对这一条生效；起点固定是节点工作区根，工具面不再有 `cwd` 参数；
- **大输出**：`execResult.output` 超过 **120KB** 时按"头 60KB + 显式提示 + 尾 60KB"裁剪（按 UTF-8 边界），
  确需全文就先 `tail`/重定向到文件再分段读，不在协议层做分片；
- **token**：node 的 `JZNetServer::setToken` 与 cli 的 `JZNetClient::setToken` 一致；token 错的表现是
  "包解不开/断连"，所以 cli 侧要把 `hello/helloAck` 3s 超时报成"token 或端口不对"；
- **重连**：`sigDisconnected` → 1/2/4/…/30s 退避重连；`nodes[]` 里标 offline，`remote_ssh` 调用直接报
  "节点 line1 离线"，**不要**悄悄改走本地（会让模型以为命令生效了）。

### 6.5 node 侧配置与权限

```json
{
  "nodeName": "line1", "mode": "link",
  "host": "0.0.0.0", "port": 7500, "token": "t-line1", "maxConcurrent": 1,
  "rootDir": "c:/a/b/c/line1", "trustedDirs": [],
  "allowTerminal": true, "allowFileTools": true,
  "allowPackageManager": false, "allowNetwork": false, "unrestricted": false,
  "shellProgram": "", "maxSessions": 8, "recycleSec": 900, "logFile": ""
}
```

| 字段 | 说明 |
| --- | --- |
| `mode` | `mcp`（默认，单独当 MCP server）/ `link`（**不起 MCP**，只起 `JZNetServer`） |
| `token` | 仅 `link`：握手口令，**必填**（空 = 拒绝启动） |
| `maxConcurrent` | 仅 `link`：这条连接同时能跑几条命令（按 session/终端计，默认 1）。CLI 侧按 `q0..q<N-1>` 轮转分配终端，节点侧按此上限拒绝超出的命令；要并行须同时调大它和 `maxSessions` |

其余字段（区域、命令策略、shell、会话回收、日志）两种模式完全一致。设计上的两条约束：

- `allowTerminal/allowFileTools` 在 `link` 模式下不再影响"工具面"（没有 MCP 工具），但**仍作为执行策略**保留：
  `allowTerminal=false` 时 exec 一律拒绝；
- `rootDir/trustedDirs/unrestricted` 等区域与命令策略**完全复用** `JZVirtualTerminalConfig`，link 与 mcp
  两条路共用一套审核代码（`JZAgentNodeHost::refresh` 已经是这个结构，不需要为 link 写第二套）。

### 6.6 node 自述：`helloAck` 该带什么（设计，未实现）

**只回 `nodeName/version/rootDir/shell` 不够。** cli 和模型要回答三类问题，缺任何一类都会导致"明明连上了却一直撞墙"：

| 问题 | 缺了会怎样 |
| --- | --- |
| 连到的是**哪台**（身份） | 重装/改名/端口填错时 `nodeName` 可能相同，告警指错机器 |
| 这台**能干什么**（能力） | 禁网/禁装包的节点上模型反复试 `curl`/`pip`，每撞一次烧一轮 |
| 现在**什么状态**（运行态） | 刚重启（说明上次崩了）、盘快满、已在跑一条，全都看不见 |

#### 6.6.1 字段表

`NodePack_helloAck`（node→cli）。**不做兼容分支**：结构直接改，老 node 连新 cli 时靠 `protoVersion` 不匹配**明确拒绝上线**，
而不是让它落到"包解不开"这种最难查的表现上。

| 字段 | 类型 | 来源 | 给谁 | 为什么需要 |
| --- | --- | --- | --- | --- |
| `ok` / `error` | bool / string | 执行终端是否建好 | 人 | 上线成败与原因（"连不上"是最没用的报错） |
| `protoVersion` | int | 常量 | 人 | 不匹配 ⇒ 直接拒绝并报"cli/node 版本不一致，请同步升级" |
| `nodeName` | string | 配置 `nodeName` | 人 / 模型 | 路由仍按**配置里的 name**，不用自述名 |
| `version` | string | **构建时注入**（`JZ_BUILD_VERSION` 或 commit） | 人 | ⚠ 不再读配置 `version`：手写的 `1.0.0` 判断不出程序新旧 |
| `platform` | string | 编译期 `win-x64` / `linux-x64` / `linux-arm64` / `darwin-arm64` | 人 / 模型 | 决定命令写法（`bash` vs `powershell`）、路径分隔符 |
| `hostName` | string | `gethostname()` | 人 | 两台机器都叫 `line1` 时靠它区分；**只用于展示，不做路由** |
| `rootDir` | string | 规范化后的工作区 | 人 / 模型 | `cwd` 语义；等于 `execResult.cwd` 的根 |
| `shell` | string | 固定 `jz_shell` | 人 | 终端用**内建解释器**，不再探测外部 shell；命令写法按 POSIX sh 子集 |
| `trustedDirs` | int | `trustedDirs.size()` | 人 / 模型(数量) | 只给**数量**不给路径：不泄露客户目录结构，但模型知道还有别的可写区 |
| `allowTerminal` | bool | 配置 | 人 / 模型 | `false` ⇒ 这台什么都跑不了 |
| `allowPackageManager` | bool | 配置 | 模型 | 禁 ⇒ 别试 `pip`/`npm`/`apt` |
| `allowNetwork` | bool | 配置 | 模型 | 禁 ⇒ 别试 `curl`/`wget`/`git clone` |
| `unrestricted` | bool | 配置 | 人 | 高危：等于交出 shell，管理台必须标红 |
| `maxConcurrent` | int | 配置 | 模型 | 会不会直接回"正忙" |
| `running` | int | 运行态 | 人 / 模型 | 当前在跑几条 |
| `startTimeMs` | int64 | 进程启动时刻 | 人 | 刚重启 = 上次可能崩了（比 uptime 直观） |
| `diskFreeMB` | int64 | `rootDir` 所在盘，取不到填 `-1` | 人 / 模型 | 设备型节点最常见的失败原因 |

**刻意不传**：

- ❌ `token`、配置全文、环境变量、`trustedDirs` 的完整路径 —— 纯泄露面，对决策没帮助；
- ❌ 已装软件 / 包管理器探测清单 —— 慢且不可靠，要看就让模型自己跑一条 `which python`；
- ❌ 会话/终端列表 —— `link` 模式只有一台终端，没有"列表"这回事；
- ❌ `allowFileTools` —— 只有 `mcp` 模式有文件工具，`link` 模式下它不影响任何行为，不进自述。

#### 6.6.2 自述怎么进到模型眼里

`helloAck` 到了 cli 之后，**必须重设 `remote_ssh` 的工具描述**，否则这些字段只有人能看到。
框架这边是支持的：`JZAgent::buildTools()` 每次请求都重新调 `tool->toolDefine().toJson()`
（`JZAgent/JZAgent.cpp:628-634`），所以 `JZRemoteSshTool` 在 `helloAck` 后调一次 `setToolDefine()`，**下一轮 LLM 请求就生效**，
不需要重启、不需要重建 agent。

描述格式（每个节点一行，只写**限制**，全开时省略，避免描述变长）：

```
可用节点:
  - line1 (10.0.0.7:7500)  linux-x64 bash c:/a/b/c/line1 并发1 禁装包/禁联网
  - line2 (10.0.0.8:7500)  win-x64  pwsh c:/a/b/c/line2   并发1
  - line3 (10.0.0.9:7500)  [离线]
```

三条硬规则：

1. **离线节点也要列**，标 `[离线]` —— 模型要能回答"为什么不能用 line3"；离线时**不填能力位**（不能猜）；
2. **能力位只写限制**（禁装包 / 禁联网 / 受限 / 并发N），全开就留空，否则描述被噪声淹没；
3. 描述是**短清单**，完整自述留在 `GET /info` 的 `nodes[]` —— 一条信息只有一个出口，
   `execResult` 里**不**重复带 node 摘要。

#### 6.6.3 `/info` 的 `nodes[]`（人看的那份）

在现有 `{name, target, online, busy, default, nodeName, rootDir, shell, error}` 基础上补齐上面全部字段，
并增加 `protoVersion`、`platform`、`hostName`、`version`（构建号）、三个能力位、`unrestricted`、
`maxConcurrent`、`running`、`startTimeMs`、`diskFreeMB`。

管理台按 `online + running + lastError + unrestricted` 排序：**需要人看的三类**（离线 / 有 error / `unrestricted=true`）永远排前面。

#### 6.6.4 落地位置

| 改动 | 文件 |
| --- | --- |
| `helloAck` 字段扩到上表 | `binary/agent_cli/JZAgentNodePacket.{h,cpp}` |
| 填字段（构建号、平台、主机名、盘空间、运行态） | `binary/agent_cli/node/JZAgentNode.cpp`（`onLinkPacket` 的 hello 分支） |
| 存字段 + 暴露 getter | `binary/agent_cli/JZNodeLink.{h,cpp}` |
| `helloAck` 后刷新工具描述 | `JZAgentCli::startNodes` 的回调里调 `JZRemoteSshTool::refreshNodeList()` |
| 扩充 `/info` | `JZAgentCli::makeInfo` |
| 单测 | 扩 `test/test_remote_ssh_nodes.py`：断言 `/info` 里有 `platform`、`running=0`、`diskFreeMB>0`，且工具描述里出现"禁装包/禁联网" |

### 6.7 cli ⇄ node 文件传输通道（2026-12-08 建，`node_file` 工具 2026-12-29 移除）

**不是新协议**：直接复用 `JZNetFileTrans`（全局 endpoint id + `srcId/dstId` 路由头 + hello 路由学习，见 §6.6 mesh 化），
与执行面共用 cli↔node 那条 TCP，收包时按 `JZNetFileTrans::isFilePack()` 先行分流。

| 侧 | 接线 |
| --- | --- |
| cli | `JZNodeLink` 持有 `JZNetFileTrans`：`connectToNode` 里 `setId(id, m_client)`、`onPacket` 里 `recvPack(0, pack)`、`onDisconnected` 里 `closeConn(0)`（在途任务判失败） |
| node | `JZAgentNode` 持有 `JZNetFileTrans`：`startLinkServer` 里 `setId(0, m_linkServer)` + `setRootDir(m_config.rootDir)` + `setPathPolicy(...)`（注入节点自己的 zone 权限，与 `remote_ssh` 共用 `m_host.toolTerminalConfig()`）、`onLinkPacket` 里 `recvPack(conn, pack)`（net_id = 连接）、`dropLinkClient` 里 `closeConn(conn)` |

工具面：曾提供 `node_file(host, method, local?, remote?)`，**2026-12-29 删除该入口**，并把能力并入
`file_sync`：模型侧文件传输工具只保留 `file_sync`（普通任务）与 `bot_file`（bot 任务，`JZFileSyncTool`
的 `groupOnly` 形态，只作用于当前群空间）。`file_sync` 加可选 `host`：留空 = server 公共空间，
`host`=节点名 = 本机 ⇄ 该节点（走 `JZNetFileTrans` mesh 按 `dstId` 路由，借该 `nodeLink` 的通道，
remote 原样透传由节点按自己的区域权限审）；server 面只保留公共空间（不再有 `space=group`）。

两端各按自己的策略（口径与 `remote_ssh` 一致）：服务端角色的路径策略必须显式配置，没配就拒绝
（客户端只解析自己的本地路径）。

---

## 7. 配置（schema）

> 实际生效的字段以实现为准（`--check` 打印的就是它）：server 侧是 `http.*` + `hub.bind/port/token`，
> cli 侧是 `server.host/port/token/agentId`（**没有** `server.enabled`，`host` 非空即连控制面）。默认配置文件：server 为 `server.json`，cli 为 `cli.json`（都可 `-c` 覆盖）。

### 7.1 server `server.json`

```json
{
  "http": {
    "bind": "0.0.0.0", "port": 8088,
    "token": "<应用层口令>",
    "trustProxy": false,
    "ssl": {
      "enabled": true,
      "certFile": "certs/server.crt", "keyFile": "certs/server.key"
    }
  },
  "hub":       { "bind": "0.0.0.0", "port": 8090, "token": "<控制通道口令>" },
  "agents":    [ { "name": "local1", "enabled": true, "args": ["-c", "a1.json"], "dir": "",
                    "tools": ["server_agents", "server_task_query"] } ]
}
```

| 字段 | 说明 |
| --- | --- |
| `http.ssl.enabled` | **默认 true**：管理台/API 走 HTTPS（`JZHttpServer::setSslConfig`，单向 TLS，只加密不认证客户端）。置 false 才退回明文 HTTP，启动时打警告 |
| `http.ssl.certFile` / `keyFile` | PEM 路径，相对路径按**配置文件所在目录**解析（默认 `certs/`）。缺文件 ⇒ `init()` 直接失败，**不会**静默降级成明文 |
| `http.trustProxy` | **默认 false**：客户端 IP 取 TCP 对端，`X-Forwarded-For` 一概不信。只有确实挡在 nginx 之类后面、且 `http.bind` 只对反代可达（通常 `127.0.0.1`）时才置 true —— 否则客户端自带一个 `X-Forwarded-For` 就能伪装来源，`http.auth.*` 的失败封禁（按 IP 计数）直接失效。开启后首段还要通过 IP 形态校验，不然退回对端地址。<br>⚠ 这是**应用层策略**：框架的 `JZHttpRequest::remoteAddr()` 恒为 TCP 对端，读 `X-Forwarded-For` 由本进程（`clientIpOf()`）自己决定 |
| ~~`http.ssl.requireClientCert` / `caFile`~~ | **已于 2026-11-14 移除**（mTLS 客户端证书）。老配置里留着不报错，只是不再生效；应用层 token 鉴权待接入，在那之前管理台只应绑 `127.0.0.1` |
| `hub.bind` / `hub.port` | `JZNetServer` 监听（默认 8090），控制面专用，不能与 `http.port` 相同 |
| `hub.token` | 控制面的**单一**传输口令（所有 cli 的 `server.hubToken` 与它一致）：只派生 ChaCha20 密钥，不认身份；空 = 明文传输（启动时打一行提示）。接入凭据是每台 cli 自己的 token，在 `hello` 里按 `data/agents.json` 核对 |
| `agents[]` | server **本机**托管的 cli 实例：源码引用跑在 server 进程线程里（`JZInprocCli`），通过本机 hub 上线；字段 `name/enabled/args/dir/tools`。**不是** CLI 注册表（但 server 会给它们自动补注册，因为这是 admin 在配置里声明的本机 cli） |

> server 进程**不再内嵌 frps**（2026-11-10 移除）；内网穿透需要时单独部署
> `jzfrps` / `jzfrpc`，与本架构的控制面互不依赖。旧配置文件里残留的 `frp` 段会被忽略。

证书自备（只需要服务器证书；客户端证书那一套随 mTLS 一起移除了）。自签 CA 免得被公用 CA 拒：

```bash
mkdir -p certs
# 1) CA
openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
  -keyout certs/ca.key -out certs/ca.crt -subj "/CN=agent-cli-ca"
# 2) 服务器证书(SAN 填实际访问的域名/IP; 否则浏览器按 IP 访问会报名字不符)
openssl req -newkey rsa:2048 -nodes -keyout certs/server.key -out certs/server.csr -subj "/CN=agent-cli-server"
openssl x509 -req -in certs/server.csr -CA certs/ca.crt -CAkey certs/ca.key -CAcreateserial \
  -days 3650 -out certs/server.crt -extfile <(printf "subjectAltName=DNS:localhost,IP:127.0.0.1")
# 3) 客户端证书: 已不需要(2026-11-14 移除 mTLS)。保留仅为历史参考:
# openssl req -newkey rsa:2048 -nodes -keyout certs/client.key -out certs/client.csr -subj "/CN=agent-cli-admin"
# openssl x509 -req -in certs/client.csr -CA certs/ca.crt -CAkey certs/ca.key -CAcreateserial \
#   -days 3650 -out certs/client.crt
```

### 7.2 cli `cli.json`

```json
{
  "server": {
    "host": "10.0.0.5", "port": 8090,
    "hubToken": "与 server 的 hub.token 一致（只加密通道）",
    "token": "t-a1（管理台注册这台 cli 时发的，hello 里核对）",
    "agentId": "a1"
  },
  "llm": { "...": "不变" },
  "terminal": { "...": "不变（本地工作区/权限）" }
}
```

`server.host` 非空即连控制面：**忽略** `http.*`（不对外开 HTTP）。

`nodes[]` **不在 cli 配置里**（2026-12-11 起）：远端节点的定义真源是 server —— 管理台
**「CLI」页**（`GET/POST /api/admin/clis`，落 `data/agents.json`，列表只回 `enabled`、token 从不回明文），
cli 连上控制面后经 `nodeConfig` 包收下。每项对应一个 `link` 模式的 node（node 侧 `mode:"link"`、
`host/port/token` 与本处一致）；连接方式是 `host:port` + JZNet，不是 `/mcp`。

### 7.3 cli `cli.json`

独立 HTTP 入口已删除，这里只列仍生效的分组；`http.*` 不再使用。远端节点（本地执行 + 远端
执行并存）由 server 下发，任务经 `server.*` 控制面进来。

cli 配置分组（`http.*` 忽略）：

| 分组 | 关键项 |
| --- | --- |
| `llm` | `url / name / token / netTimeoutMs / maxRounds / maxToken / maxTokens / maxRetries / maxFixRetries / retryDelayMs / body` |
| `terminal` | `rootDir / trustedDirs / shellProgram(仅 verify 脚本选解释器; 终端命令走内建 JZShell) / programs / recycleSec / allowTerminal / allowFileTools / allowPackageManager / allowNetwork / unrestricted` |
| `verify` | `maxRounds / timeoutMs` |
| `memory` | `enabled / file / maxBytes`：`file` 只取末段文件名 = **全局**记忆（落在 `<rootDir>/.jzagent/memory/`，空 = `.agent_memory.md`）；**每日**记忆固定 `<rootDir>/.jzagent/memory/daily/YYYY-MM-DD.md`。`bots[].memory`（布尔，缺省 = 关，**不继承** `memory.enabled`）：关掉后既不注入 `<memory>` 也不注册 `memory` 工具 |
| `system` | `extra / extraFile`（拼进 system prompt 一次） |
| `network` | `enabled / searchUrl / proxyUrl`（完整代理 URL：`http[s]://` / `socks5://` / `socks5h://[user:pass@]host:port`） |
| `mcp` | `enabled / servers[]`（仅第三方 MCP server，不用于 node） |
| `nodes` | **已移出 cli 配置**：定义真源在 server（管理台「CLI」页 / `data/agents.json`），经 `nodeConfig` 下发 |
| `extraTools` | 按运行时注册表挂载的额外工具名（如 `server_agents` / `server_task_query`）；不存在的名字跳过 |
| `task` | `queues / maxPending`（见 §9） |
| `http` | `bind / port / token / dir` |

| 顶层 | `agentName / version / logFile`（`logFile` 非空才有 `Agent.log`） |

### 7.4 兼容

- 旧 `mcp.servers[]` **保留可读**，但**只服务于第三方 MCP server**（不再是 node 的连接方式）。
  ⚠ 不做"旧 `http://node:7500/mcp` 自动转 `nodes[]`"：传输已经从 MCP 换成 JZNet，自动转会把 node 打成
  连不上的 `mcp` 模式——宁可启动时打一条 warning 说"node 请改用 `nodes[]` + node 侧 `mode:"link"`"，也不要静默错配。
- 旧 `agents[]{cmd,args,dir}`（server 本机托管）**保留**为一个独立模式 `type:"local"`，
  避免现有部署一升级就全废；但它与本文的 managed 是两套，文档里分开写。

---

## 8. 安全

| 面 | 机制 | 备注 |
| --- | --- | --- |
| 管理台 / API | **暂无鉴权**（客户端证书 mTLS 已于 2026-11-14 移除，应用层 token 待接入） | `http.ssl.*` 只剩加密（单向 TLS）；谁的能连上端口谁就能管理，因此默认只绑 `127.0.0.1`，对外开放必须靠网络隔离 |
| 控制通道 | 传输层单一 `hub.token`（两端一致才加密）+ 应用层 hello 报每台 cli 自己的 token（管理台注册）按 `agentId` 核对 | 未注册/停用/token 不对 → `helloAck` 失败并断开（server 日志记 id+原因） |
| node（`link`） | `token`（JZNet 握手）+ 默认只绑内网 | 无 token 时**拒绝启动**；`mcp` 模式仍是"无鉴权"，必须靠网络隔离 |
| 模型侧 | node 的区域/白名单/危险命令策略照旧 | `unrestricted=true` 等于交出 shell，文档必须显著标注 |

**node 侧的三层防线**（与 `mcp`/`link` 无关，两条路共用）：

1. **区域**：`rootDir`（读写执行）+ 系统临时目录（读写）+ `trustedDirs`（默认只读），别处一律只读；
2. **命令策略**：程序白名单、`allowPackageManager`、`allowNetwork`；危险命令（dd/sudo/shutdown…）
   **无开关**，一律拒绝；
3. **网络隔离**：`mcp` 模式无内建鉴权，只能靠"绑 `127.0.0.1` / 内网 + 隧道"；`link` 模式有 token，
   但仍建议只绑内网。

⚠ 区域约束是**命令级**的（重定向目标写不了区外），程序自己做什么管不到（`rm -rf ~/x` 拦不住）。
真正的边界只能是沙箱。

**审计口径**：server 按任务记录 `{agentId, taskId, prompt, status, verify_rounds, 起止时间, 错误}`，落 `data/tasks.db`（SQLite）。
⚠ 目前**没有"发起人"**：管理台暂未鉴权（token 待接入），也不记录请求方，所以"谁交的"只能靠外部日志。

---

## 9. 任务队列（`task.queues`）

### 9.1 配置与语义（任务池：按需创建 + 空闲回收）

```json
"task": { "queues": 2, "maxPending": 32, "keepAlive": 1, "idleRecycleSec": 60 }
```

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `task.queues` | `1` | **同时活动的任务上限**，不是启动时预建的队列数 |
| `task.maxPending` | `32` | 全忙时最多排多少条；`<=0` = 不排队（忙就拒） |
| `task.keepAlive` | `1` | 空闲任务对象保留几个不回收 |
| `task.idleRecycleSec` | `60` | 超出 `keepAlive` 的空闲对象，空闲超过这个秒数就回收；`0` = 立即可回收 |

- **启动时一个任务对象都不建**；HTTP `POST /task` / hub `taskSubmit` 时才 `acquireTask()`：
  先复用空闲对象，没有且活动数 < `queues` 才 `new JZAgentCliTask`（自带一个 `JZAgent` + 工具/终端 + 一份状态）。
- **对象内串行**：一条会话同一时刻只跑一个任务；对象之间并发。
- **全忙**：进宿主 FIFO；任务 `endLoop()` 收尾后经 `onTaskFinished()` 触发 `pumpQueue()`，FIFO 不插队。
- **回收**：`onTaskFinished()` 记空闲起点，5s 周期定时器扫 `recycleIdleTasks()`，超出 `keepAlive`
  且空闲超过 `idleRecycleSec` 的对象 `deleteLater()` —— 之后没有新任务来也能收掉。
- **排满**：`maxPending` 到顶直接拒绝（`queue_full`，HTTP 侧回 429），不让队列变成任务黑洞。

### 9.2 分层（网络归宿主，引擎归任务对象）

| 层 | 文件 | 职责 |
| --- | --- | --- |
| `JZAgentCli`（宿主） | `JZAgentCli.h/.cpp` | HTTP server、控制面 `JZHubLink`、node 连接、MCP 连接、SSE 广播、`/info`、任务池调度与回收 |
| `JZAgentCliTask`（任务对象） | `JZAgentCliTask.h/.cpp` | 一个 `JZAgent` + 一套工具/终端 + 全部本轮状态；提交→验证→重试→收尾；**不持有任何网络对象** |

任务对象与宿主通过 `m_cli` 回调/信号出口通信（为将来单独线程留接口）：事件统一走
`JZAgentCliTask::pushEvent`，同时推本地 SSE 与 `sendTaskEvent(taskId, ...)`；结果由 `dispatchTo`
的回调回 HTTP/hub；`m_cli->onTaskFinished()` 通知空闲并触发下一轮派发与回收。

| 每个任务对象独占 | 说明 |
| --- | --- |
| `JZAgent`（会话/上下文/工具表） | 工具对象把 `sigResult` 连到自己的 agent，**不能共用** |
| 一整套工具对象 + `JZVirtualTerminal` | 终端本来就按会话隔离；收尾只清自己启动的后台命令 |
| 验证状态（`m_verifyProc/m_verifyCb/m_verifyGen/m_verifyOut`） | 两个任务同时验证会互相覆盖，必须每个对象一份 |
| 重试/累积/日志/回包状态 | 同上；`Agent.log` 的 input/tool/reply 都由任务对象写 |

### 9.3 与其它模块的衔接

| 面 | 多队列下的行为 |
| --- | --- |
| 事件 | 任务对象 `pushEvent` 同时推 SSE 与 `sendTaskEvent(taskId, ...)`；宿主 `onTaskXxx` 槽只做转发 |
| `/info` | `queues: [{queue, busy, taskId, idleMs}]` 与 `pendingTasks`；hub 的 `busy` 按所有对象聚合 |
| `/reset`（scope=task） | 排队任务逐条回一次 `cancelled`，再让每个任务对象各自收尾；取消期间禁止重入派发 |
| `taskCancel(taskId)` | 先查排队（命中就摘掉并回一次 `cancelled`），再按 `taskId` 只取消对应对象 |
| node（`remote_ssh`） | 任务对象**不自己连** node（借用宿主 `nodeLink()`）；收尾只取消该对象发起的远端 exec |
| MCP（`mcp.servers[]`） | 连上的 client 由宿主保存，任务对象创建时挂进它的 `JZAgent`（此时 agent 为 Inactive） |
| 记忆 | 全局 + 每日两份纯文本：全局各任务写同一个文件，每日按天各写各的（追加语义，交错但不丢内容） |

### 9.4 代价与风险（要认）

1. **并发写同一工作区**：`queues>1` 时两个任务可能同时改同一批文件，模型互相踩且不会报错 —— 应配独立工作区/子目录，或只让一个任务写本地；
2. **资源**：每个活动任务一套 agent + 工具 + 终端；空闲回收就是为了不常驻 N 倍内存与 N 条 LLM 连接；
3. **会话不跨任务**：task 被回收后新建的对象是干净会话（长期记忆靠 `memory` 文件延续）；
4. **历史列表**：每个对象记自己的执行历史，宿主在 `/info.recent` 聚合。

---

## 10. 数据归属：server 存任务历史，cli 存执行状态

**server 是「任务历史」的主人，cli 是「任务执行」的主人。** 所以 server 必须落盘，cli 不需要（也不该）存历史。

| 数据 | 谁是权威 | 生命周期 | 放在哪 |
| --- | --- | --- | --- |
| 任务历史（谁在什么时候交了什么、结果如何） | **server** | 跨 cli 重启、跨 cli 更换、跨 server 重启都要在 | `<exeDir>/data/tasks.db` |
| 任务执行（当前这一条的上下文/队列/验证进程） | **cli** | 任务结束即弃；进程重启即丢 | cli 内存 |
| agent 在线状态、节点、最近事件 | **cli 上报，server 缓存** | 心跳刷新，掉线即失效 | server 内存（`m_onlineByConn`） |

为什么不让 cli 存历史：

1. **cli 会重启**：升级、崩溃、客户手动重启都会丢；
2. **cli 可能被替换**：同一 agentId 换机器上线，历史应该延续；
3. **多队列 + 多 cli**：历史分散在 N 个进程里，前端要合并、要处理时钟差异；
4. **验收/审计在提交方一侧**：谁有资格看历史，和"谁执行"是两件事 —— server 天然是收口点。

反过来，**cli 也不该存全量历史**：它没有持久化层，硬加一个只会和 server 的记录打架。

### 10.1 不一致怎么处理

| 场景 | 现象 | 规则 |
| --- | --- | --- |
| **cli 重启** | 它不认识之前的任务；正在跑的丢了 | server 记录照旧；非终态 Task 在心跳/下线对不上时标 `TASK_STATE_UNSPECIFIED` |
| **server 重启** | 内存里的在跑任务全丢 | 载入 `tasks.db` 时把非终态一律改 `CANCELED`；对用户不暴露服务端重启原因，`TaskStatus.message` 留空或只给通用“任务未完成” |
| **cli 掉线 / hello 断开** | 不可能再收到 `taskEnd` | 该 agent 名下非终态 Task 标 `UNSPECIFIED`；提交方（如果在等）回 502 + Task |
| **卡死/超时** | cli 侧 terminal 前台 15min 硬上限 / LLM `netTimeout` / hub 回包超时；server 不另设无事件看门狗 | 各层自行收尾；cli 僵死/掉线由 20s 心跳 `reapDeadConnections` 标 `UNSPECIFIED` + 回 502 |

**判定口径**：Task 处于 `SUBMITTED/WORKING/INPUT_REQUIRED/AUTH_REQUIRED` 时以 server 收到的 `taskEnd` 为准；
`COMPLETED/FAILED/CANCELED/REJECTED/UNSPECIFIED` 一旦形成，迟到的 `taskEnd` 不得覆盖。
没配 `verifyCmd` 时 cli 会把 agent 报错也判成 success（映射成 `COMPLETED`），此时 `TaskStatus.message` 仍带错误文本。

### 10.2 存储形态

- **JSONL 追加**：每行就是一个完整的 A2A `Task`（`id/contextId/status/artifacts/history/metadata`）；载入时按 `id` 后写覆盖先写。**旧格式行直接跳过**，不做兼容解析。
- 内存里保留最近 **500** 条（超出按插入顺序淘汰），启动时全量载入。
- 过程事件放 `metadata.events`（有界 200 条），每 20 条 + 终态各落盘一次。
- ⚠ 文件本身**不轮转**（见 §13）。

### 10.3 接口（只有 A2A 一套）

| 路径 | 作用 |
| --- | --- |
| `POST /api/tasks` | `SendMessage`：`{agentId, message:{role,parts}, contextId?, verifyCmd?, returnImmediately?, ...}`。默认阻塞到终态；`returnImmediately:true` 立即回 `202` + 一个 A2A `Task`。cli 的 `/task` 载荷只在 server 边界转换一次 |
| `GET /api/tasks` | `ListTasks`：`agentId` / `state` / `contextId` / `limit` → `{tasks[], nextPageToken, pageSize, totalSize}` |
| `GET /api/tasks/detail?id=` | `GetTask`：一个 A2A `Task`；管理信息在 `metadata` |
| `GET /api/tasks/subscribe?id=` | `SubscribeToTask`（SSE）：首帧当前 Task，随后 `status_update`/`artifact_update`，终态补完整 Task 后关流，15s 保活 |
| `GET /api/agent/card?id=` | `AgentCard` |
| `POST /api/tasks/cancel?id=` | `CancelTask`：幂等、不保证成功，返回更新后的 Task（状态不立即改） |

> 网页一律 `returnImmediately:true`；Task 详情只走 SSE，断线由 `EventSource` 自动重连、首帧补当前状态，不再维护轮询兜底。
> 多轮追问按 §3.4.3 的「同 `contextId` 新建 Task」实现，不改 hub 协议；结果放 `Artifact`，`Message` 只进 `history`。

---

## 11. 管理台与 server 内置 agent

### 11.1 页面结构：连接列表 → 详情

管理台按 **A2A v1.0「点名一台 agent 下发指令 → 跟踪一个 Task」** 组织（2026-11-10 改造）：
参照系是 agent 平台/协议（A2A 的 `SendMessage` / `Task` / `AgentCard`），不是 CI runner。

| 路径 | 页面 | 内容 |
| --- | --- | --- |
| `/` | `index.html` | **Agent 台账**（AgentCard 视图：名称/版本/模型/工作区/能力/忙闲）+「进行中 Task」区（可直达详情、可取消）。卡片上直接「下发指令」 |
| `/new` | `new.html` | `SendMessage` 表单：点名 agent + 指令 + 可选验证命令 + 可选 `contextId`；提交后跳 `tasks?id=` |
| `/tasks` | `tasks.html` | **Task 中心**（流程终点）：`ListTasks` 列表 + `GetTask`/`SubscribeToTask` 详情 = 状态头、事件时间线、Artifacts 产物区、History、取消、同 `contextId` 追问 |
| `/agent?id=` | `agent.html` | 某台 agent 的台账：指令流 / Task 列表 / AgentCard（skills、capabilities、节点），输入框带 `contextId` 延续 |

一个 Task 一个稳定 URL（`tasks?id=`）；派活只有一份 `sendMessage()` 实现。会话按 `contextId`
分组，追问按规范 3.4.3 生成同上下文的新 Task，而不是往运行中的 Task 里塞消息（不用改 hub 协议）。

> 页面交互细节（筛选 / 列表 / 详情 / SSE 跟随 / 有界展示 / 已知问题与改进清单）单独见
> `docs/agent-server-ui-design.md`；本节只保留架构与协议口径，避免双写。

`GET /api/agent?id=` → `{ kind, info, tasks[] }`，`kind ∈ {hub, inproc, offline}`。

### 11.2 内部 worker：agents[] 的 JZInprocCli

server 不再有 `JZServerAgent` / `selfAgent`。本机执行体只有一种：`agents[]` 里的 `JZInprocCli` ——
完整 `agent_cli` 跑在 server 进程的独立线程里，不另开进程，但仍通过 `127.0.0.1` hub 上线，与远端 cli 走同一套
`hello` / `taskSubmit` / `taskEvent` / `taskEnd` / `fsReq` 链路。因此 API、任务记录、上下文、文件树对本地和远端一致。

### 11.3 server 工具（按配置挂载）

管理动作（看集群、查记录）只有 server 知道，作为**额外工具**挂给内部 worker；`agents[].tools` 决定挂载哪些：

| 工具 | 作用 | 状态 |
| --- | --- | --- |
| `server_agents` | 集群视图：在线 cli（忙闲/节点/工作区）+ 任务计数 | 已实现（async 代理） |
| `server_task_query` | 查任务记录（列表/单条，可按 agent/status 过滤） | 已实现（async 代理） |
| `server_status` | **进程运维视图**：uptime、http/hub 监听、inproc/在线/档案 agent 数、任务总数与非终态数（按 state/agent 分布）、号池（在途/额度/冷却/失败数，**不输出 token**）、网页常连数、同步等待方数、配置要点 | 已实现（async 代理） |
| `server_running_tasks` | **当前在跑哪些任务**（非终态）：taskId/agentId/state/轮次/`elapsedMs`（已跑多久）/`idleMs`（距上次活动多久，大 = 可能卡住）/`lastEventType`/prompt 摘要；按 `elapsedMs` 倒序 | 已实现（async 代理） |
| `server_task_stats` | **任务耗时**：窗口（`window_hours`，按开始时间）内已终态任务的 count/failed/avg/max/p50/p90/token/cost，按 state、agent、origin 分组 + 最慢 `top_n` 条 | 已实现（async 代理） |
| `server_api_stats` | 各 `/api/*` 耗时（count/avg/max/last + 分步），`details=true` 附最近请求明细 | 已实现（async 代理） |
| `server_task_submit` | 派任务给其他 agentId | 未迁移（唯一 worker 场景容易派给自己） |
| `server_agent_control` | 启停/重启本机 agent | 未迁移（self-target 有 self-join 风险） |

工具在 cli 线程 `call()` 只投递请求；server 线程执行 snapshot 并回投结果，避免跨线程直接读 server 状态。
四个运维视图工具都是**只读快照**，并声明 `isPollTool()=true`（同参数反复查是正常运维用法，不该被循环检测当原地打转）。

服务端实现：`JZAgentHttpServer::snapshotStatus / snapshotRunningTasks / snapshotTaskStats / snapshotApiStats`
（数据来自 `m_sctx` 各模块的公开入口：cliLink 在线表与任务记录、`JZAccountPool`、`JZAgentModule`、
`JZStreamModule`、`m_apiTiming`；号池在途数经 `JZAccountPool::inflightSnapshot()`）。

### 11.4 边界

- 内部 worker 与远端 cli 共用 CLI 任务链：verify 门控、多队列、memory、MCP 都由 cli 配置决定；
- `server_*` 工具只在 internal worker 上，不通过 hub 下发给远端 cli；
- 网页由 server 提供（`server_web/`），standalone cli 不再部署网页。

### 11.5 列表 = 「曾经连过的全部」（含离线）

| 项 | 规则 |
| --- | --- |
| 档案 | `data/agents.json`（整文件重写）：`agentId/name/version/rootDir/modelName/firstSeen/lastSeen/connects` |
| 接口 | `GET /api/status` 的 `known[]`：**在线优先**，其次按 `lastSeen` 倒序；`online` 由 `m_connByAgent` 现算 |
| 离线详情 | `GET /api/agent?id=` 依次查 在线 → 档案（`kind=offline`）→ 本机子进程；离线时详情页**禁用派活表单** |
| 删除 | `POST /api/agent/forget?agentId=`：在线 409、内置 agent 400；默认只删档案，`withTasks=1` 连 `tasks.db` 里的任务记录一起删 |
| 心跳回收 | hub 每 5s 扫一次，`now - lastSeen > 20s` 判离线 |

**刷新口径按"数据还会不会变"分**：会变的（单个进行中 Task）只走 `GET /api/tasks/subscribe?id=` 的 SSE：
首帧补当前快照，事件逐帧推，终态自动关流；断线由 `EventSource` 自动重连并补首帧，**不再维护第二套轮询**。
不会变的（Agent 台账、历史列表）只「手动刷新 + 改筛选拉一次」。首页「进行中」是聚合视图、没有对应 SSE 端点，
用 1.5s 条件跟随且只重绘该区块。页面隐藏时暂停跟随，不整页重绘（否则正在读的详情会被刷掉，表现为一直闪）。

### 11.6 静态资源的缓存策略

`JZHttpStaticFiles` 默认 `max-age=3600`，改完页面而浏览器还跑着缓存里的旧 `app.js`，
表现就是"HTML 是新的、脚本是旧的" → 会话区一直停在「加载中…」，从界面上完全看不出原因。现在：

- 管理台对静态文件设 `setCacheMaxAge(0)`（`max-age=0` + ETag/Last-Modified，没变就 304）；
- 页面里引用资源带版本号 `/app.css?v=7`、`/app.js?v=7` —— **改前端资源时要顺手 +1**；
- `app.js` 里加了 4s 兜底提示：仍停在「加载中」就直说"可能是缓存，Ctrl+F5"。

### 11.7 前端只有一份：server 与 agent_cli 共用

`binary/agent_cli/webui/` 是**唯一**前端源（`index.html` / `agent.html` / `tasks.html` / `app.js` / `app.css`）：
server 构建时拷进 `<exeDir>/server_web/`，agent_cli 构建时拷进 `<exeDir>/webui/`。两边不再各维护一套页面。

后端也只暴露一种形状：**A2A `/api/*`**。

| 路由 | 说明 |
| --- | --- |
| `GET/POST /api/tasks` | ListTasks / SendMessage（`returnImmediately` 立即回 202 + Task） |
| `GET /api/tasks/detail?id=` | GetTask |
| `GET /api/tasks/subscribe?id=` | SSE：`task` / `status_update` / `artifact_update` |
| `POST /api/tasks/cancel?id=` | CancelTask（202 = 已请求，终态走 SSE） |
| `GET /api/agent` | 信息 + AgentCard（cli 不传 id = 自己） |
| `GET /api/status` | 列表页用；cli 只报自己一台 |
| `GET /api/terminal`、`POST /api/terminal/cancel` | 只有 cli 有；server 返回 404 时页面自动隐藏该块 |

页面分工：`/` = Agent 列表（server 内置 agent 固定第一行）；`/agent?id=` = **左栏任务队列**
+ 右栏对话 / 任务日志 / AgentCard（两端同款）；`/tasks` = 任务记录（带「含 agent 内部任务」开关）。
cli 的 `/` 直接把 `agent.html` 当首页（`JZAgentCli::onDashboard`），旧的 `new.html` / `/new` 已删除；
cli 页隐藏「返回列表 / 全部任务」。

⚠ **一条任务 = 一个任务队列（一次提交）**，不是一轮对话：
- 左栏按「今天 / 昨天 / 一周内 / 更早」分组（组内按**最后一次活动时间**倒序，在跑的自然在最上），
  列出这个 agent 的队列；点一条右栏**切成那个队列自己的对话**（不是在同一条时间线里滚过去）；
  地址栏同步 `&task=<id>`，可深链/刷新回到同一条。
- 一条队列内部会有很多轮：`thinking`（思考，折叠）→ `tool_call`/`tool_result`（工具卡片，结果按
  调用配对）→ `reply`（流式增量拼成一个气泡）→ `verify`（第 N 轮通过/未通过）→ `retry`/`error`。
  事件里没有逐轮记录的历史任务（cli 的 `recent`）退化成"指令 + 最终回复 + 验证输出"。
- 事件环只留最近 200 条，长任务早期过程会被截掉（`task_end` 与最终 artifacts 仍在）。
- ⚠ `thinking` / `reply` 是**流式增量**（一个分片一条事件）：前端拼接时不能 trim / 截断任何一条，
  否则分片末尾的空格与换行会被吃掉（曾经表现为 "4个 node"、"| 文件位置" 这种粘连）。

cli 侧不是另写一套执行逻辑：`JZAgentCli::onApi*` 只把「当前任务（带本次运行的事件）+ 最近历史」
翻译成 A2A Task，内部仍然走原来的 `submitTask` 队列/验证循环。历史任务没有逐轮事件（cli 不存），
详情里只有结论与验证输出；正在跑的那条有完整事件，经 `emitLocalEvent` 顺手推给 A2A 订阅者。

**任务来源**：`Task.metadata.origin` = `user`（人通过 HTTP/管理台下发）或 `agent`（内置 agent 用
`server_task_submit` 派出去的活，另带 `parentTaskId` 指向发起它的那条任务）。`GET /api/tasks`
支持 `?origin=user|agent`，**默认不过滤**（脚本/调试的既有行为不变），管理台一律显式传 `origin=user`
—— 所以「任务日志」里不会出现 agent 之间的内部调用；内部任务只作为父任务执行过程里的一次
`server_task_submit` 工具调用出现。`server_task_query` 走的是不过滤的 `snapshotTasks`，仍能查到自己派出去的任务。

---

## 11A. 群聊（chat.db）：账号、消息与对话面

> 2026-12-07 加入。群聊是登录后主页（`/`），是普通用户唯一入口；管理员另有 `/agent` 控制台、
> `/manage` 管理后台、`/tasks` 任务记录。本文记录群聊的消息/派活/上下文/失败处理的**设计现状与未决项**。

### 11A.1 账号与会话

- **chat.db**：`users`（用户名 + PBKDF2-HMAC-SHA256 密码哈希）、`sessions`（随机会话 token，**不设过期**）、
  `spaces` / `channels` / `messages` / `space_members`。初始化脚本 `server/tools/init_db.py`（`--data <exeDir>/data`）。
- **登录/注册**：账号密码是唯一凭据；登录成功后随机 token 写 `jz_user` cookie（Strict/HttpOnly）。
- **单会话**：同一账号只保留一条有效会话 —— 新登录先清掉该用户的其它会话，旧设备/浏览器上的 token
  立即失效（下一次请求 401 且响应体带 `reason:"revoked"`；已建立的长连由服务端推 `session_revoked`
  后关流，登录成功处立即复核一次 + 15s 心跳兜底）。
- **被顶号的提示（不静默踢）**：`common.js` 的 `JZ.sessionKicked()` 弹一层遮罩
  「账号已在别处登录 / 当前设备已退出登录」+「重新登录」按钮，点了才去 `/login?next=<当前页>`
  （登录后回跳）。`JZ.api()` 遇 401 读响应体：`reason:"revoked"`（带着失效 token）才弹遮罩，
  `"none"`（根本没登录过）直接去登录页；长连 `session_revoked` 帧走同一遮罩，同页只弹一次。
  **但整页启动时（`spa.js` 探 `/api/auth/me`）不弹遮罩**：那次之后 render() 必然落到登录页，
  遮罩会盖住表单、点「重新登录」只是重载 `/login` 再拿同一个 401 —— 死循环。这种情形改为
  `sessionStorage.jz.kicked` 记一笔，由 `login.js` 在表单上方用警告色说明（`#err.is-note`）。
- **token 不过期**：`sessions.expires_at=0` 表示永久，只有「重新登录（顶号）/ 退出 / 改密 / 删号」才会失效。
  cookie 的 `Max-Age` 是 30 天（`jzAuthCookieDays()`），但 `GET /api/auth/me` 每次成功都重发 cookie
  把有效期重新拉满（滑动续期）：活跃设备永远不需要重新输密码，只有连续闲置 30 天才掉登录。
  被顶号的设备 token 已删，只能重新登录（旧 token 不会因为"点一下"就复活，避免两端互踢）。
- **角色**：`admin`（管理后台 + 控制台 + 群聊管理）/ `member`（普通用户，只可见自己被拉入的群）。
  首页分流：登录后全员落 `/` 群聊；手机 UA 下管理员给 `mobile.html` 控制台壳。

### 11A.2 消息模型与推送

- **群 = 一个隐藏专属空间 + 一个 channel**（一空间一群，不再暴露"空间"概念）。
- 消息：`user` / `bot` 两类，带 `text` / `images`（dataURL ≤8 张/单张 8MB）/ `links`（页面快照，`/site/*` 体验页）。
- 推送：一条常连 `/api/events`（SSE）推 `chat` / `chat_delete` / `chat_system` / `channel`；
  `chat_typing` 服务端仍发，前端已不显示（用户要求去掉"正在输入"）。
- 消息删除：本人或 admin（`/api/messages` DELETE）。

### 11A.3 派活与上下文（群聊 ⇄ 控制台等价）

- **每次 @bot = 一条新任务**（`origin="chat"`），但**复用同一 ctxId** `chat-<channel>-<agent>-<bot>-e<N>`；
  同代内多次 @ 连续会话；管理后台"重置"= 递增新代（旧代 ctx 文件保持原名，可从任务记录回溯）。
- **ctx 文件由 server 维护**：cli 把每条 LLMHistory 以 `context_history` 事件增量上报，server `applyContextMessage`
  追加写回 ctx 文件；server 提交任务时读 ctx 并 `trimHistoryToLastSummary`（摘要在内，前面是被压缩掉的旧消息）。
  **server 不直接改 ctx**（避免与 cli 事件流写同一文件冲突）。
- **派活背景 = 增量补，不拼最近 N 条**：带 @ 之前的历史都在 ctx 链里（含历次压缩摘要），派活时只把
  "**上次 @ 之后**"的群聊消息（`名字: 内容`）拼进提示词随提交带给 cli（cli 自然写进 ctx）。游标
  `billing.lastMsgSeq`（上次已带到的群消息 seq）在任务表里持久化，重启从任务记录恢复。
- **控制台继续说**：`/api/tasks` 带 `taskId` 复用同一条任务（`recordContinue` 追加轮次，同 taskId 天然串行）；
  输入通过 `chatMirrorConsoleTurn` 以 user 消息同步进群，回复由 `chatFinishRun` 回发群聊
  （fallback：无 ChatRun 时从任务记录 `billing.channelId/botKey` 反查回发，reply 取任务的 reply artifact）。
- **身份补充**：群聊 @bot 与控制台继续说都会把"群聊最近对话（带 `名字:` 前缀）+ 说话人身份"拼进提示词
  （`chatDispatchMentions` / `chatContextualPrompt`），bot 视角两边等价；消息在群里的显示（用户消息带名字）也一致。
- **控制台/任务记录可见群聊任务**：`tasksJson` 在 `origin="user"` 视图下同时放行 `origin="chat"`
  （都是"人下发的"），列表不标来源徽标（chat 与 user 一视同仁）。

### 11A.4 计费与配额（跟随任务表）

- **不单独建计费表**：`tasks.db` 任务记录带 `submitter_id` + `billing_json`（channelId/botKey/userText/lastMsgSeq +
  完成时回填 prompt/cached/completion/cost/factor/requests）。
- **配额**：普通用户（member）每天 @bot 次数受 `http.chat.memberDailyQuota`（默认 20，<=0 不限）限制，
  按当天 `origin='chat'` 且 `submitter_id` 的任务数计；管理员不限；bot 离线/提交失败不占额度。
- **统计接口** `/api/admin/billing`：按人聚合（今日/累计派活、requests、token、成本）+ 最近 100 条明细。
- 计费口径与 `.codebuddy/skills/packy-billing/scripts/packy_billing.py` 一致（token 用 task_end usage + 历次
  `context_compress` 事件；成本按 deepseek 计价 × 高峰系数）。

### 11A.5 失败处理（统一"无法服务"状态）

- **触发**：群聊派活的任何任务**终态失败**（`TASK_STATE_FAILED`，判断用任务记录状态而非过程 error，
  避免"中间报错但最终成功"误判）。压缩失败（cli `context_failed` 事件，识别 `m_lastError` 含"历史压缩请求失败"）
  也是失败的一种。
- **行为**：bot 在群里发 `@管理员 内部错误：<原因>，这个 bot 暂时无法服务，请帮我处理`，
  该 (群×bot) 进入"无法服务"状态（`m_chatBotHealth`，内存态）；不落普通回复。
- **失败态下再次 @bot**：不派活，bot 把上一条错误消息再 @管理员 一遍。
- **恢复**：管理员干预、状态清除后才正常派活。⚠ **干预入口未做**（待定），失败态重启即清。

### 11A.6 并发与串行（设计，未决）

- **现状**：每次 @ 新 taskId + 复用 ctxId；cli `task.queues`（默认 4）并发执行。
  **同一 ctxId、不同 taskId 的任务会被并行执行**：各任务基于提交时 ctx 快照各自跑，互相看不到对方新内容，
  连续对话上下文断裂；ctx 文件也会被并发增量穿插写入。
- **候选方案**（用户确认中）：
  - ① **同代共享一个 taskId**：一条群聊链 = 一条任务记录（`recordContinue` 追加），天然串行不并发；
    上下文重置到新代才开新 taskId；
  - ② **维持每次新 taskId + 同链串行**：server 对同一 ctxId 的任务排队，前一个终态后放行下一个；
    不同 ctxId 仍可并发。
- 同一 taskId（"接着说"）在任何方案下都串行（提交时执行中会 409）。

### 11A.7 管理后台

- 左侧栏：用户 / 群聊管理 / Bot / 上下文 / 计费（"协作空间"已并入群聊，不再单列）。
- 群聊管理：跨空间列全部群 + 成员数 + 「进入聊天」(`/chat?channel=`) + 新建群聊；改名/删除无接口未做。
- 上下文面板：每条 (群×bot) 链的 ctxId / 消息数 / 代 + 「压缩」「重置」。

### 11A.8 bot 查看群信息（`group_info`，2026-12-08）

- **为什么走控制面**：群名 / 成员 / 历史消息 / 文件空间都在 server 的 `chat.db`，cli 侧没有——
  所以仿 `fsReq` 加一对包：`HubPack_groupInfoReq`（cli→server，`reqId` + `channelId`）/
  `HubPack_groupInfoAck`（server→cli，`ok` / `error` / `info` 压缩 JSON）。
- **server**：`JZAgentHttpServer::buildGroupInfo()` 组 `{channelId, channelName, members[], messages[](最近 50 条),
  fileSpace{remoteBase}}`；**归属校验** `chatAgentInChannel()`：只允许"本 agent 有 bot 在该群"
  的 cli 查询（hub 口令是全局的，不能靠它隔离客户数据）。
- **cli**：工具 `group_info`（无参数，群由任务的 `channelId` 决定）→ `JZHubLink::requestGroupInfo()` →
  回调里把 JSON 格式化成文本回给模型（逐条消息截 400 字节）。
- **必须恰好回调一次**：正常回包 / 15s 超时 / 连接断开三选一（断线时 hub 清理全部在途等待），
  否则工具不回包 → 整轮静默挂在那一格。
- **派活提示词**：`chatDispatchMentions()` 在 prompt 开头常驻两行——"你所在的群: <群名>（channelId=…）"
  和"群文件空间: bot_file 的 remote 是群空间内相对路径（如 `default/report.html`）; 下载链接 =
  `http://<host>/space/<channelId>/<remote>`"。后者必须常驻：`bot_file` 是纯透传（只回 `已同步: <remote>`，
  不拼 URL），链接得模型自己拼，而"文件放哪 / 链接怎么写"每次交付都用得上。
- **下载链接必须是绝对地址**（2026-12-08）：站内相对路径 `/space/...` 出了浏览器就没法还原成全地址，
  而回复还可能被转发/被别的客户端渲染，所以直接给 `scheme://host/space/...`。`host` 取**本次 @ 请求的
  `Host` 头**（成员用什么域名访问 server，就是那个域名；反代一般保留 Host）。协议按 `http.sslEnabled`
  定，只有 `http.trustProxy=true` 时才采信 `X-Forwarded-Proto`（反代终止 TLS 时本进程看到的是明文）。
  拿不到 Host 才退回站内相对路径。`group_info` 的 `fileSpace` 由 hub 触发、同样拿不到 Host，
  所以只在配了 `http.publicBase` 时给绝对 `url`；并把群空间**已有文件清单**带回来
  （`files[{path,size,mtime,url}]`），把"有哪些产物"当群信息的一部分，而不是让 server 去解析回复正文。

- **群空间物理位置（现状）**：根目录 `<dataDir>/spaces`，在 `JZAgentCliServer::loadTaskStore()` 里 `mkpath`
  后 `setRootDir()` 给 `JZNetFileTrans`；`dataDir` 空 = `<exeDir>/data`（**exe 所在目录，不是进程 cwd**）。
  cli 的 `file_sync` 把 remote 前缀成 `<spaceId>/<remote>`，所以 `default/report.html` 实际落在
  `<dataDir>/spaces/<spaceId>/default/report.html`（`spaceId` = 群任务的 `channelId`，或公共空间的 `public`）。
  每个空间的子目录**不用预建**：接收端落盘前会 `mkpath` 父目录（`JZNetFileTrans` 单文件接收 / `push_dir` 两条路都有）。

---

> 替换 12-07 的 `publish_preview`（单页面固定 `preview.html`、限 `.html/.htm`、登录即看、每次覆盖同一个名字）。
> 改为「发布到空间」模型：**产物先在 bot 本地 workspace 产生，再推送到 server 为每个群划分的空间目录**，
> 空间内可累积任意类型文件，发布后返回下载链接，**仅该群成员/管理员可下载**。

### 11B.1 目标与不做

- **目标**
  1. **发布进"空间"而非固定名字**：每次发布是往空间加一个条目（同名覆盖、异名累积），
     空间按 (channel × bot) 隔离，**目录在 server 侧**（`<dataDir>/spaces/<channelId>/...`）；
  2. **不限后缀**：任意文件（html / pdf / png / zip / json / …），文本用 `content`，已存在的二进制文件用 `file` 引用；
  3. **发布后返回连接**：bot 回复里带完整 URL（工具直接拿到，server 只兜底改写）;
  4. **权限下载**：只有该群成员（`space_members`）或 admin 能下载；未登录 302、无权限 403；
  5. **空间产物大小可配置**：server 配置 `http.chat.spaceMaxFileSize`（默认 8MB，<=0 不限），
     发布包超限直接拒绝（cli 侧也硬编码一个明显小于 hub 单包上限 10MB 的软上限，双保险）。
- **不做（本轮）**：空间文件列表面板/管理接口、DB 登记（`space_items`）、版本历史、
  无 channel 的任务（控制台/脚本）发布、大文件分块上传。

### 11B.2 存储与 URL

- **存储（server 侧）**：`<dataDir>/spaces/<channelId>/<botKey>/<spaceName>/<name>`（`spaceName` 默认 `default`）。
  bot 发布时 cli 把**文件内容**经 hub 推送给 server（新协议包 `HubPack_publish`），server 校验后落盘到该群空间目录；
  **server 不读 agent 目录、不依赖 bot 在线**。
- **URL**：`/space/<channelId>/<botKey>/<spaceName>/<name>`。
- **链接产生（现行实现，12-08）**：没有独立的"发布/分享"工具 —— 产物用 `file_sync`
  （`method=push_file`）推进群空间，链接由模型按提示词给的前缀自己拼。server **不解析、
  不改写**回复正文（原 `normalizeLinks` 与 `linksJson` 快照已删），消息原样落库；
  前端从正文里抽 `/space/*.html` 渲染快照卡片（纯呈现，不改数据）。
- **群信息含文件清单**：`group_info` 的 `fileSpace` 返回
  `files[{path,size,mtime,url}]`（递归扫 `<dataDir>/spaces/<channelId>/`，新→旧，上限 200 条），
  引用已有产物不必翻聊天记录。`url` 只在配了 `http.publicBase` 时是**绝对**地址；
  没配就只有站内相对前缀，由派活提示词给 `http://<本服务域名>` 让模型拼。
- **浏览器侧文件管理（群成员可用）**：`GET /api/space/files?channelId=&dir=` +
  `POST /api/space/files/{upload,mkdir,rename,delete}`。root **由 server 定死**在
  `<dataDir>/spaces/<channelId>`（前端只传相对路径，不能像 `/api/fs*` 那样自选 root，
  所以普通成员也能用而不越权），内部复用 `JZFileOps` —— 与管理台文件树是同一份实现。
  上传走 JSON + base64（没有 multipart 流式），单文件 24MB 上限，更大的产物用 `file_sync`。
  前端：群聊右栏「成员 / 群文件」两个 tab，输入框 📎 上传到当前目录，文件行 hover 出
  改名/删除，点文件直接开 `/space/...` 下载，面包屑可回上级。
- **公共空间（2026-12-08 建，2026-12-29 起 `file_sync` 的 server 面只保留公共空间）**：
  `spaces/public`，**不绑群**，任何登录用户都能读写，用来做文件中转（一边 push、另一边 pull；
  控制台/脚本任务也靠它）。
  - cli：`file_sync` 可传可选 `host` 参数——留空（或 `public`/`server`）= server 公共空间，
    remote 前缀 `public/<remote>`；`host`=节点名 = 本机 ⇄ 该节点（走 mesh 按 `dstId` 路由，
    remote 原样透传由节点按自己的区域权限审）。**server 面不再有 `space=group` 群空间**。
  - bot 任务用 `bot_file`（`JZFileSyncTool` 的 `groupOnly` 形态）：没有 `host` 参数，固定当前群空间；
    非群任务直接报错、不回退 public（bot 的文件面只在群空间）。
  - server：群文件那几个接口的鉴权从 `chatCanSeeChannel` 换成 `chatCanSeeSpace` —— `channelId=public`
    时只要求登录（伪空间，不在 `channels` 表里，没有成员概念），其余照旧按群成员判定。
    下载 `/space/public/<space>/<name>` 同理；未登录仍 302/401。
  - 保留值 `public` 在 cli（`JZAgentCliTask.cpp` 的 `kCliPublicSpace`）与 server
    （`JZAgentHttpServer.cpp/h` 的 `kChatPublicSpaceId`）各写一份，改要一起改。
  - **还没有 UI 入口**：群聊右栏的「群文件」是按 `channelId` 走的，公共空间目前只能
    用 `/api/space/files?channelId=public` 和 `/space/public/...` 直接访问。

### 11B.3 发布协议（hub 新包，JZAgentHubPacket）

- `HubPack_publish`（cli → server，类似 `HubPack_fsReq` 的 reqId 请求-回包模式）：
  - `taskId`（server 从任务记录反查 channelId/botKey，**cli 不必自报位置**）；
  - `space`（空间名，默认 `default`）、`name`（文件名，任意后缀）；
  - `content`（zlib 压缩的原始字节；encoding=1 复用 `hubPackZipEncode`）;
  - `size`（原始字节数，server 按 `spaceMaxFileSize` 预检后再解压）。
- `HubPack_publishAck`（server → cli）：`reqId` + `ok/error` + `url`（`/space/<channelId>/<botKey>/<spaceName>/<name>`）。
- cli 侧 `JZHubLink` 增加 `sendPublish(...)`（含 reqId 关联的异步回包回调）；工具是同步接口，
  发布走"发包 + 等 ack"同步等待（内部有超时兜底，如 10s 未回视为失败，不阻塞事件循环）。

### 11B.4 发布工具（cli 侧，JZCodeTools.cpp）

> **现行实现（12-08）不引入该工具**：`publish_preview` 从未注册成功、已删除；发布就是
> `write_file`（本地产物）+ `file_sync`（推进群空间）。下面是当时设想的 `publish` 包装，暂不做。

- 注册名 `publish`（替换 `publish_preview`；旧名保留为兼容别名，`cli3.json` 的 `bots[].tools` 白名单同步）。
- 参数：
  - `space`（可选，默认 `default`，禁 `../`/绝对/盘符）；
  - `name`（可选，默认 `index.html`，**任意后缀**，禁 `../`/绝对/盘符，允许 space 内子目录）；
  - `content`（可选，文本内容）与 `file`（可选，**本地 workspace 内已存在文件**的相对路径，任意类型；
    `name` 缺省取 file 文件名）**二选一**。
- 行为：**先在本地 workspace 产生**（`content` 直接取参数；`file` 读 `<bot.dir>/<file>` 原始字节）→
  经 hub 推送给 server → 拿到 ack 后回包 `已发布到空间 <spaceName>：<name>，群成员可下载：<url>`。
- 校验：`content`/`file` 至少一个；`file` 路径安全（禁 `../`/绝对/盘符，且必须在 bot 目录内）；
  大小预检（cli 软上限 + server `spaceMaxFileSize`）；无 `channelId` 的任务拒绝。

### 11B.5 server 侧（JZAgentCliServer / JZAgentHttpServer）

- **收发布**（cli 域 `JZAgentCliServer`）：`handlePacket` 分发 `HubPack_publish` → 从任务记录反查
  channelId/botKey → 校验 `spaceMaxFileSize` → 落盘 `<dataDir>/spaces/<channelId>/<botKey>/<spaceName>/<name>`
  （`JZDir::mkpath` + 文件名/路径穿越校验）→ 回 `publishAck`（带 `/space/...` URL）。
- **下载**（http 域 `onSpaceFile`，`/space/<channelId>/<botKey>/<spaceName>/<name>`）：
  1. 未登录 → 302 `/login?next=...`（`redirectToLogin`）；
  2. 登录后 `chatCanSeeChannel(s, channelId, spaceId)`（admin 或 `space_members` 含该用户）→ 否则 403；
  3. 读 `<dataDir>/spaces/<channelId>/<botKey>/<spaceName>/<name>`，路径穿越校验；
  4. 按后缀 Content-Type（扩展表：html/htm/js/css/json/txt/png/jpg/jpeg/svg/gif/webp/pdf/zip/…），
     未知 → `application/octet-stream`；
  5. HTML 保留 CSP sandbox（沿用硬门）；其余 `Content-Disposition: attachment`（下载）；可选 `?dl=1` 强制下载。
- 旧 `/site/` 路由保留（老链接兼容），新发布走 `/space/`。
- **大小配置**：`main.cpp` 读 `http.chat.spaceMaxFileSize`（字节，默认 8MB，<=0 不限），
  放 `JZCliServerHttpConfig`，传 cli 域供发布校验。

### 11B.6 前端与配置迁移

- `chat.js` 的 `snapHtml`/链接渲染对 `/space/` 链接按 `/site/` 同款处理（展示下载卡）；
- `cli3.json` product-design：`tools` 白名单 `publish_preview` → `publish`，description 同步改为"发布到群文件空间"；
- `buildSystemPrompt()` 中 `publish` 工具描述更新。

### 11B.7 未决

- 空间文件列表面板与 DB 登记（本轮不做，后续可加 `space_items` 表）；
- 同名发布 = 覆盖（链接稳定）已定；是否保留历史版本（时间戳条目）待定；
- 无 channel 任务发布已定：不管（工具拒绝）。

---

## 12. 路线图

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| **P3** | `logAppend` 落盘、离线策略、审计补齐 | 断电/重连/离线各场景行为可预期；managed 现场能看日志 |
| **P4**（可选） | node 自述（§6.6）：身份/能力位/运行态 + 刷新 `remote_ssh` 描述 | `/info` 里有 `platform`、`diskFreeMB`；工具描述里出现"禁装包/禁联网" |
| **P5**（群聊） | 失败态管理员干预入口（§11A.5）+ 同链串行/taskId 方案落地（§11A.6） | 干预后可恢复 bot；连续 @ 上下文不断裂 |

依赖关系：P3 与 P4 互不依赖；P5 独立于 P3/P4。

---

## 13. 已知缺口与未决

**功能缺口**

- **没有 `logAppend`**：server 侧看不到 cli 的控制台日志；managed 模式下 cli 也没 HTTP，现场排障只能看 cli 自己落盘的 `Agent.log`。这是 managed 模式最该先补的一项。
- ~~**没有 agent 白名单 / per-agent token**~~（2026-12-12 已补）：每台 cli 一份 token + `enabled` 开关，注册表在
  server 的 `data/agents.json`，管理台 `/manage`→「CLI」页注册/重置/停用/注销；校验在**应用层 hello**
  （`hello.token` 按 `agentId` 核对），传输层只留单一 `hub.token`（§4.1）。
- ~~管理台没有事件流~~（2026-11-10 已补）：server 在 `Task.metadata.events` 保留有界事件序列（上限 200 条，每 20 条 + 终态落盘），并提供 `GET /api/tasks/subscribe?id=` 的 SSE 订阅。**仍未做**的是 cli 控制台日志的 `logAppend`，以及管理台按轮次展示完整工具输出/trace。
- **管理台正文仍按段出现，不是逐字流式**（2026-11-24 盘点，待办）：LLM→cli 已是逐 delta（`sigReply`/`sigThinking`），但 server 的 `appendTaskEvent()` 把 `reply/thinking` 合并进 `openText`，只有累计 ≥8KB、切换事件类型、详情/事件接口请求或收尾时才 `flushOpenSegment()`；页面 SSE 只推 `{taskId,seq,...}` 信号，`seq` 未增长时前端直接忽略，实际靠 5s 轮询/8KB 分片拉取；拉到后 `renderTask()` 又整块重绘 `#thread`。表现是短回复常在 `task_end` 一次性出现，长思考按 8KB 跳。
  建议分两步：① 先试 256–512 字节或按时间 flush，并让 `eventSeq` 随 flush 增长，验证观感；② 真正流式需要 server 推正文增量或 `openText` 快照，前端只追加当前 reply 的 DOM，`task_end` 仍以完整回复为准；不按 token 落 `tasks.db`。
- **MCP 只在队列 0**：`mcp.servers[]` 只挂 q0（每队列一套会让 stdio MCP 被拉起 N 次），q1+ 的模型工具面不齐。
- **审计没有发起人**：管理台暂未鉴权（mTLS 已移除、token 待接入），`tasks.db` 里也没有 requester 字段（§8）。
- ~~**`tasks.jsonl` 不轮转**~~（2026-11-25 已修）：任务历史改为 `tasks.db`，启动只读摘要，详情按任务解析 `payload_json`，内存/库都只保留最近 500 条。

**未决**

- ~~**`hub.token` 为空仍可启动**~~（2026-12-12 随 per-agent token 一起解决）：未注册/停用/凭据不对的 cli
  在 hello 就被拒；`hub.bind=0.0.0.0` 与 `hub.token` 为空只意味着通道明文，不意味着谁都能接上任务。
- **大包策略**：下行 `taskSubmit`（`images` 的 dataURL）与上行大 `taskEnd` 的传输/截断语义目前靠 §4.4 的截断兜住一半，
  下行没兜。要不要限制图片大小、要不要给下行也加裁剪，待单独定。
- **managed 模式是否保留本地诊断端口**（只绑 `127.0.0.1` 的 `/info`、`/events`）？
  完全不起的话，现场排障只能看 server 侧；起了又不满足"不对外起 HTTP"的字面要求（需明确"仅环回不算对外"）。
- **§1.2 的"假通过"要不要机器化治理**：目前只有"写验证命令要小心"的口头约束。
  可选做法：任务级唯一 workdir（`<rootDir>/runs/<taskId>`）后跑验证，或验证前校验产物 mtime/哈希。
- **一个 node 被多台 cli 共享**的行为未定义：node 侧 `maxConcurrent` 是每连接还是全局？多 cli 同时打会串行阻塞，
  审计里也只能靠 `clientId` 区分。
- **群聊失败态干预入口未做**（§11A.5）：`m_chatBotHealth` 是内存态，管理员没有恢复 bot 的界面/接口，重启即清。
- **群聊同链并发未决**（§11A.6）：同 ctxId 不同 taskId 并行会导致上下文断裂，串行方案（同代共享 taskId / 同链排队）待定。
- **群聊侧栏指令显示**：控制台/任务列表里群聊任务的指令带"以下是群聊里最近的对话…"提示词前缀（未单独存原始用户话术），
  列表观感可再优化。
- **群聊 bot 健康状态的持久化**：目前失败态在内存，跨重启丢失；若需要"重启后仍标记失败"，要落任务表或单独状态表。

---

## 14. 实现记录

### 14.1 文件

| 文件 | 作用 |
| --- | --- |
| `binary/agent_cli/JZAgentNodePacket.{h,cpp}` | 执行面协议：`NodePack_hello / helloAck / exec / execResult / execCancel` + `JZAgentNodePacketInit()`（幂等注册，必须在 `JZNetPackInit` 之后） |
| `binary/agent_cli/JZAgentHubPacket.{h,cpp}` | 控制面协议：`HubPack_*` + `JZAgentHubPacketInit()`（包号 `NetPack_user+101…`，与 node 的 `1000…` 不冲突） |
| `binary/agent_cli/node/JZAgentNode.{h,cpp}` | `initLink()`（只建一台终端，**不建 JZMcpServer**）+ `startLinkServer()` + `onLinkPacket()` + `runLinkExec()` + 文件通道（`JZNetFileTrans`，rootDir = 节点工作区） |
| `binary/agent_cli/node/main.cpp` | 按 `config.mode` 分支：`link` → `initLink/startLinkServer`；否则原 MCP 路径 |
| `binary/agent_cli/JZNodeLink.{h,cpp}` | `JZNodeLink`（`JZNetClient` 连接 + 重连 + 单条在飞 + 超时收口 + `JZNetFileTrans` 文件通道）+ `JZRemoteSshTool` |
| `binary/agent_cli/JZHubLink.{h,cpp}` | `JZHubLink`（`JZNetClient` 连接 + hello/心跳 + 重连退避 + 事件/回包上行 + 任务下行回调 + 包大小裁剪） |
| `binary/agent_cli/JZAgentCli.{h,cpp}` | 配置结构 / `managed()` / `applyNodeConfig()`（nodeConfig 下发后建连/断连） / `startServerLink()` / 多队列调度 / `nodesStruct()` / `makeInfo` |
| `binary/agent_cli/main.cpp` | 解析 `server.*`；`--check` 打印运行模式；只走 managed 启动分支（独立 HTTP 已禁用） |
| `binary/agent_cli/server/JZAgentHttpServer.{h,cpp}` | `startHub()`（`JZNetServer`）+ 在线注册表 + 任务记录/store + `/api/*` + 网页 |
| `binary/agent_cli/server/JZInprocCli.{h,cpp}` | 本机 inproc worker：同进程线程跑完整 cli，仍走本机 hub |
| `binary/agent_cli/server/JZServerExtraTools.{h,cpp}` | `server_agents` / `server_task_query` / `server_status` / `server_running_tasks` / `server_task_stats` / `server_api_stats` 的 async 工具代理 |
| `binary/agent_cli/server/main.cpp` | 解析 `http.*` / `hub.*` / `agents[]`（含 `tools`），默认配置模板，`--check` |
| `binary/agent_cli/server/webui/*` | 唯一网页源，构建到 `<exeDir>/server_web`，样式走 `web/ui` 的 jz-ui |
| `binary/agent_cli/test/fake_llm.py` | 固定返回「任务已成功」的假 LLM（OpenAI 兼容 SSE），离线跑全链路用 |
| `binary/agent_cli/test/test_a2a_flow.py` | 手动自检：假 LLM → server → cli(managed) → 网页/API/SSE（`--serve` 可手动开网页）。**不进 ctest**（2026-11-13 移除：断言停在旧 webui 文案/页面） |

### 14.2 行为要点（node / remote_ssh）

- **并发**：每条命令占节点一台终端，CLI 按 `q0..q7` 轮转复用（上限 8，与节点 `maxSessions=8` 对齐）。8 台全占满时 `remote_ssh` 直接回"并发已满"；**不排队**（排队会变成任务黑洞）。后台命令也占一台终端直到节点回结束。
- **runId**：`<节点名>:r<序号>`（如 `line1:r3`），`query`/`cancel` 靠前缀路由回节点；节点侧维护
  协议 runId → 终端 runId 的映射（上限 1024，超了先淘汰已结束的）。
- **后台**：`background=true` 时节点调 `runBackground` 并立刻回 `started`；完成时**不再回包**
  （不挂连接），状态/日志用 `action=query` 取。cli 侧把这些 runId 记进 `m_bgRuns`，`busy()` 计入、
  任务收尾时按 owner 发 `execCancel`。
- **查询**：同一时刻只允许一条查询在飞（10s 超时）。`tail`/`grep`/`incremental` 在节点侧过滤，
  游标 `advanceRunReadPos` 也在节点侧推进，轮询不会重复灌同一段日志。三条与本地一致的硬规则：
  省略 `run_id` = 该节点最近一次运行（回包里补上实际 id）；**带 `grep` 时不推进游标**
  （否则被过滤掉的行下一轮就永远读不到）；回包按 **32KB** 截断并提示"还有 N 行未显示"
  （运行记录窗口本身可到 4000 行 / 512KB，仍按 32KB 查询回包让 UI 可控；不是只为单包上限）。
- **输出裁剪**：`execResult.output` 超 **120KB** 时按"头 60KB + 一行显式提示 + 尾 60KB"裁剪（UTF-8 字符边界），按 UI 可消费量控制，而不是贴着包上限。
- **超时双保险**：cli 侧 timer 到点 → 发 `execCancel` + 本地收口；node 侧 `run(timeoutMs)` 到点杀进程树。上限 15min。
  后台没有执行超时，但"节点确认已启动"有 15s 超时（没确认就是结果未知，不重放）。
- **token 必填**：`link` 模式下 `token` 为空直接拒绝启动（否则等于把 shell 交给任何能连上端口的人）。
- **cwd**：非空时拼成 `cd "<cwd>" && <command>` —— 终端的解析器本来就支持 `cd X && cmd`，并按 X 重新审权限，所以没有为它新开 API；含双引号的 cwd 直接拒绝。
- **`/info`**：`nodes[]` 每项给出 `{name, target, online, busy, default, nodeName, rootDir, shell, error}`，
  控制台日志是缓冲的时候靠它自检（token 错的表现是 `online=false` + error 文案）。
- **重连**：`sigDisconnected` → 1/2/4/…/30s 退避；断线时在飞的 exec 以"结果未知"收口，不重放（远端可能已经执行过）。
- **控制面**：`agentId` 缺省取 `agentName`；同一 `agentId` 重连时旧连接被 `closeClient` 顶掉（管理台不会留两行）。
- **server 侧**：`POST /api/tasks` body 与 `POST /task` 完全一致（`task_timeout_ms` 只给 server 用，不下发）；
  离线 agent 回 404；请求不排队到离线机器。

### 14.3 踩过的坑（以后再加类似功能别再踩）

| 坑 | 现象 / 根因 | 做法 |
| --- | --- | --- |
| mock 模型必须回 SSE | agent_cli 是流式（`setStreamEnabled(true)`），回普通 JSON 会在 `sigReadyRead` 里被当 SSE 消费掉，到 `onLLMRequest` 只剩空 body（报 "json解析错误 ... body=[]"） | mock 回 `data: {...}\n\n` |
| Python mock 的读法 | 请求体带 `Content-Length`、`Connection: close`（不是 chunked） | `http.server` 按 `Content-Length` 读 |
| 静态资源缓存 | 见 §11.6 | `cacheMaxAge(0)` + `?v=N` |
| `JZNetServer` 断开不通知 | `onClientDisconnect` 用 `socket->m_conn` 反查，而 `closeInternal()` 已先把它复位成 `INVALID_NET_HANDLE`，`find(0)` 必然失败 → 早退 → `sigDisconnected` 不发 | 改为按 **socket 指针**反查 `m_clients`（连接数很小，O(n) 足够） |
| `closeClient()` 崩进程 | 找不到连接时先 `JZ_ASSERT`（只记日志、不中断），随后仍执行 `it->second`（`end()`）→ UB | 找不到直接 `return`（**关闭是幂等的**） |

修完之后：杀 cli 后 4s 内列表就变"离线"，且 `closeClient` 可以安全地用于清理死连接。

### 14.4 测试

```powershell
ctest --test-dir build -C Debug -R "agent_cli\.(remote_ssh_nodes|hub_nodes|task_queues|task_cancel)$" --output-on-failure
```

- `agent_cli.remote_ssh_nodes`：起 2 台 link node + 1 个 standalone cli，把 nodeA 的 secret 搬到 nodeB；
  断言两台 node `online=true` → 任务 `success` → nodeB 文件内容与随机 secret **逐字符相等** →
  验证命令只读 nodeB 的文件（cli 本地工作区没有它），所以必须真的经 `remote_ssh` 搬运。
  同一用例还覆盖 `background`/`query`/`cancel`：同步写一行 → 后台上 `sleep 3` 再追写第二行 →
  `query`（应看到"运行中"）→ `cancel`；**等过 3s 再读文件**，第二行不能出现（证明取消真杀了进程）。
  mock 模型会检查每轮"上一条 tool 结果"是否含预期标记，落空即判失败（不依赖被缓冲的节点日志）。
- `agent_cli.hub_nodes`：2 台 link node + 1 个 managed cli + 1 个 server；任务从 server 的 `POST /api/tasks` 提交；
  断言 `online[]` 有该 cli 且两台 node 在线 → `success` → 有 `lastEventType` → cli 的 `http.port` **未被监听**（模式互斥）。
- `agent_cli.task_queues`：mock 每个请求睡 1.5s，`queues=2`；启动不建任务对象，A/B 同时提交 →
  `/info.queues` 两条 busy（活动数不超过上限）；全忙提交 C → `pendingTasks=1` 且最终 success；
  总耗时 3.1s（串行应 4.5s）。
- `agent_cli.task_cancel`：queues=1/2 的"在跑 + 排队"reset 都回 cancelled、两个并发任务的 reply 都到
  master SSE（本地事件统一 `queue=0`）、`/info.recent` 运行期间汇总两条、真实 node 进程取消。

以上全部用内置 mock 模型，不联网，秒级。

⛔ 2026-11-13 起 `agent_cli.a2a_flow` / `agent_cli.server_tasks` **不再注册 ctest**：断言停在旧 webui
文案（"Agent 台账"、已删的 `/new` 页）与旧 server 任务超时模型；脚本保留供手动跑/后续按现状重写。
