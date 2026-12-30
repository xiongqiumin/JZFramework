# JZShell：库接口、agent 调用流程与兼容性基线

> 最后更新：2026-12-26
> 上半部分（1~9 章）：`JZVirtualTerminal` 的底层从「起 `bash -c` 子进程」换成「进程内
> JZShell」，让终端变成**真有状态的 shell**（cwd / export / 变量 / 函数跨命令保留），
> 同时保持 agent 侧「不阻塞、可超时、可取消」的使用体验。只讲接口与流程。
> 下半部分（10~18 章）：`jz_shell` 对 bash 5.2 官方 `tests/` 的实测兼容性基线（数据）。
> 第三部分（19~29 章）：后台任务与进程化的决策记录。
>
> **能力清单以 `binary/agent_cli/tool/JZShell/JZShell.h` 第 27~63 行的注释为准**，
> 那里是跟着实现走的；§2 只是摘要。

---

# 第一部分：接口、流程与取舍

## 1. 分层与职责

```
tool call (terminal_run)
        │
        ▼
JZVirtualTerminal          ← 编排：单前台任务、运行记录、回放给模型；审核接口只转发
        │  exec / cancel
        ▼
JZShell                    ← 语义：解析 / 展开 / 内建 / 函数 / 子 shell / 算术
        │  持有 JZShellPolicy
        │  start + wait
        ▼
JZProcess                  ← 进程：fork/exec、管道、退出码、kill
```

三层的状态归属要说死：

| 状态 | 归属 | 说明 |
|---|---|---|
| cwd | **JZShell** | 唯一真相；终端只镜像一份给展示/审核用 |
| 环境变量、普通变量、函数、位置参数 | **JZShell** | `export`/`local`/函数定义都留在这里 |
| 在途的那一条命令（命令原文、累积输出、回调） | JZVirtualTerminal | **单前台任务**：一次只有一条，所以不需要 run_id / 运行记录（见 §29.6） |
| 白名单、区域、危险参数、安全底线 | **JZShellPolicy**（JZShell 持有） | 2026-11-09 从终端整段搬来；终端的 `checkRead/checkWrite/checkExec/resolvePath` 只剩转发（`shell->policy().xxx`） |

## 2. JZShell 现在的库接口

```cpp
class JZShell : public JZObject
{
public:
    explicit JZShell(JZObject *parent = nullptr);

    // ---- 状态 ----
    bool setCwd(const std::string &dir, std::string *error = nullptr);
    std::string cwd() const;
    void setEnvVar(const std::string &name, const std::string &value);
    void unsetEnvVar(const std::string &name);
    std::string envVar(const std::string &name) const;
    std::map<std::string, std::string> envAll() const;
    void addPathDir(const std::string &dir);          // Windows 上通常加 Git 的 usr/bin

    // ---- 执行 ----
    void setCommandTimeoutMs(int ms);                 // 单条**外部命令**的超时
    Result exec(const std::string &line);             // 同步；阻塞到结束
    bool parseOnly(const std::string &line, std::string *error) const;

    // ---- 取消（新增）----
    void requestCancel();                             // 另一个线程置位 → 外部命令被 kill，exec 返回 130
    bool cancelRequested() const;

    // ---- 审核引擎（2026-11-09 起归本类持有）----
    JZShellPolicy &policy();                          // 白名单/区域/危险参数/安全底线
    const JZShellPolicy &policy() const;

    struct Result
    {
        bool ok;             // exitCode == 0 且没有语法/启动错误
        int exitCode;
        std::string output;  // stdout（2>&1 时含 stderr）
        std::string error;   // 语法/不支持/启动失败
        std::string cwd;     // 执行完的 cwd
    };
};
```

能力边界（会直接影响 agent 的提示词）。**这份清单以 `JZShell.h` 第 27~63 行的注释为准**，
那里是跟着实现走的；本节只是摘要，改实现时记得同步。

支持：

- 词法/展开：引号 `'...'` `"..."` `$'...'`、反引号、`#` 注释、`$VAR` / `${VAR}` /
  `${VAR:-默认}` / `$?` / `$1..$9` / `$#` / `$@`、`~`、通配 `* ? [ ]`、
  `$( )` 命令替换（可嵌套）、`$(( ))` 算术、`(( ))` 算术命令（返回 status）。
- 控制流：管道 `|`（每段都可为复合命令）、`&& || !`、`;` 串联、
  `if/elif/else/fi`、`for ... in`、`for ((;;))`、`while`、`until`、`select`、
  `case ... in 模式) ;; esac`（支持 `|` 与通配）、子 shell `( )`、分组 `{ }`。
- 重定向：`> >> < 2> 2>> 2>&1 &> <<heredoc <<- <<<here-string`，
  既可挂简单命令也可挂复合命令（`{ ...; } > f` / `fi 2>&1` / `done >> log`）。
- 函数：`f() { }` 与 `function f { }`、`$1..$#`、`local`/`typeset`、`return`、`trap ... DEBUG`。
- 索引数组：`a=(1 2 3)`、`${a[i]}`、`${a[@]}`、`${a[*]}`、`${#a[@]}`、`${a[@]:1:2}`、
  `a+=(4)`、`"${a[@]}"` 逐元素、`local/declare -a`（与 bash 实测一致）。
- `[[ ]]`：字符串/数值比较、`==` 通配、`&& || !`、`-n/-z/-f/-d/-e`。
- 内建：`cd pwd export unset echo printf exit true false test [ : local return set shopt
  read source . eval exec alias unalias declare typeset readonly shift pushd popd dirs
  history hash umask wait jobs times ulimit disown kill type which command trap`；
  另有 `source`/`.`、`exec`、`readonly`、`trap(DEBUG)`、`command(-v/-V)`。
- 执行 `#!` 脚本文件（用本解释器跑，不交回系统 bash）。
- `cmd &` 后台：语义按 bash（立即返回、父 shell 不等、不受 timeout 约束、不打印 job 号），
  输出方向由命令自己的重定向决定。实现见第三部分 §21。

不支持（明确报错，或按"未实现"处理）：

- 进程替换 `<( )` `>( )`；关联数组 `declare -A`；作业控制（`fg`/`bg`/Ctrl-Z）。
- `getopts`（空实现，直接返回 1）；`set -x` 的 trace 输出（开关能置位，但不打印 `+ cmd`）。
- 数组边角：`${!a[@]}`（下标列表）、负下标 `${a[-1]}`、`unset 'a[i]'`、动态下标 `a[$i]`、
  `mapfile`/`readarray`。
- 参数展开的全局替换 `${var//pat/rep}`（单次 `${var/pat/rep}` 与 `${v#p}`/`${v%%p}` 都支持）；
  `declare -f` 打印函数定义、`FUNCNAME` 数组的取值也不完整。

> 2026-12-26 修订：本节原来写"不支持反引号 / heredoc / `case` / `[[ ]]` / 数组 / `&` 后台"，
> 那是早期实现的状态，**六项后来都已实现**（见上面"支持"清单与第三部分 §21）。
> 判断某个语法到底支不支持，看 `JZShell.h` 的注释最准。

## 3. 关键决策：exec 的同步/异步怎么摆

JZShell 的控制流是**同步**的（`a && b` 必须等 a 的退出码）。真正的"内部异步"要把解释器
改写成状态机或协程，成本远大于收益。所以异步性只放在**最外面那一层等待**上，三种摆法：

| 方案 | run() 是否阻塞 | 状态跨命令 | 改动量 | 风险 |
|---|---|---|---|---|
| **A. 调用线程里同步跑 exec** | 阻塞 | ✅ | 最小 | 命令跑多久就占住 agent 线程多久（长构建会卡住整个 loop） |
| **B. exec 放到专用工作线程**（推荐） | 不阻塞 | ✅ | 小 | 需要一次回调转发；JZShell 必须只被这个线程使用 |
| C. 仍起子进程，解释器换 `jz_shell.exe -c` | 不阻塞 | ❌ | 最小 | 回到"每条命令一个新 shell"，等于没换成真 shell |

**推荐 B**，它正好对应「JZShell 内部保持同步写法，只有等 JZProcess 的那一段被挪到别的线程」：

- JZShell 的代码完全不用改（`runExternal` 里仍是 `waitForFinished`）；
- 阻塞发生在工作线程，主线程（agent loop / server）照常跑；
- 单前台任务由终端保证：同一时刻只有一个工作线程在跑 exec，天然串行，
  `cd`/`export` 的顺序也就确定了。

## 4. agent 调用流程（按 B 展开）

```
JZTerminalRunTool::execute(params)
 │
 ├─ 1. 取参数：command / timeout_ms / background
 │      background=true → 直接拒绝（没有后台任务，也就没有 & 脱离）
 │
 ├─ 2. m_term->run(command, timeoutMs, cb)
 │      │
 │      ├─ 2.1 单前台任务闸门
 │      │      m_task 非空 → 立刻返回错误，附带"正在跑的那条命令原文"
 │      │      （不排队：排队会让模型以为已经在跑，而 cwd 还停在上一条中途）
 │      │
 │      ├─ 2.2 审核（策略层，不执行；引擎是 JZShellPolicy）
 │      │      JZShellParser::parse(command) 出结构
 │      │      → 每段首 token 过白名单 / 目录区域
 │      │      → 危险参数（rm -rf /、dd of=/dev/…）
 │      │      → 重定向目标过写权限
 │      │      → 安全底线（关机/格式化/删工作区外文件）
 │      │      base 一律取 m_shell->cwd()（不再是终端自己猜的目录）
 │      │
 │      ├─ 2.3 m_shell->setCommandTimeoutMs(timeoutMs)
 │      │      前台硬上限 15 分钟（<=0 或超限都归到 15 分钟）
 │      │
 │      ├─ 2.4 建一份在途 RunTask（命令 + 累积输出 + 回调），投递到工作线程：
 │      │      worker->post([=]{ r = m_shell->exec(command); })
 │      │      ⚠ 只有这一个线程碰 m_shell，串行是天然的
 │      │
 │      └─ 2.5 立刻返回 JZResult<void>（成功 = 已开始；没有 run_id）
 │
 ├─ 3. 工作线程跑完 → 回主线程收尾
 │      ├─ m_cwd = m_shell->cwd()            ← 状态从 JZShell 镜像回来
 │      ├─ 把累积输出交给 RunTask
 │      └─ cb(ok, output, error)             ← 工具层在这里 finish(params)
 │
 └─ 4. 回包 = 命令原始输出 + 失败原因一行（不加 [cwd] 之类噪音）
```

失败路径要分清三种，别混成一句"命令失败"：

| 情况 | 谁给的 | 模型看到 |
|---|---|---|
| 审核拒绝 | 2.2 | `命令被拒绝: <program> (<原因>)`，不会执行 |
| 上一条还在跑 | 2.1 | `这个终端同时只能跑一条命令: <原文> 还在跑` |
| 语法/不支持 | JZShell::Result.error | 原始报错（如"不支持 heredoc"）并入输出，`[退出码 2]`，**不算工具失败**（对齐 Codex） |
| 命令自己非 0 | exitCode | 输出 + 中性 `[退出码 N]`，**不算工具失败**（如 `grep -c` 无匹配退出 1） |
| 超时/取消 | 2.3 / requestCancel | `[错误] 命令超时, 已被强制终止` / `[错误] 命令已被取消`，工具失败 |

## 5. 状态同步规则

改造后有四份"看起来像状态"的东西，必须定死谁跟谁：

1. **JZShell::m_cwd / m_env 是唯一真相**。
2. 终端 `m_cwd` 只在两个时机写：`exec` 收尾时从 `m_shell->cwd()` 拉一次；
   `changeDir()` 时反向推给 `m_shell->setCwd()`。
3. 终端 `m_env` 同理：`setEnv/unsetEnv` 直接转给 `m_shell`，终端不再自己存一份。
4. 审核用的 base 每次从 `m_shell->cwd()` 现取，避免"审核在一个目录、执行在另一个目录"。

> ⚠ 不要在执行线程里回写 policy 的基准目录：`JZShell::exec()` 曾在那里调
> `policy().setBaseCwd(m_cwd)`，而主线程同时在用 `policy().checkExec/resolvePath` 读，
> 结果 `std::string` 数据竞争把 Debug 堆踩坏（实测随机点崩）。基准一律由**调用方显式传
> `base`**（终端就是这么做的）。

## 6. 改造波及到的几处（已完成，留作记录）

| 位置 | 原来 | 现在 |
|---|---|---|
| `JZVirtualTerminal::startRun` | 拒绝单独的 `cd`（"每条命令都是新 shell"） | **允许并保留**，这正是真 shell 的意义 |
| 同上 | 拒绝单独的 `export`/`unset` | 允许 |
| `JZAgentCli::buildSystemPrompt` | "每条命令都是一个新 shell；cd/export 不跨命令保留" | "终端有状态：`cd`/`export` 会保留到下一条命令" |
| 同上 | 告诉模型"是 bash 所以 `[[ ]]`/数组能用" | **整段删掉** —— 提示词里不再解释"内建解释器支持哪些语法"，这类常识交给工具描述与报错反馈 |
| `runBackground` | 起进程、不设超时 | 明确报错：没有后台任务 |
| `cancel` | kill 进程 | `m_shell->requestCancel()`（跨线程生效） |
| `kill` 工具 | 按 `m_ownPids` 判归属 | JZShell 要暴露外部命令的 pid 才能判，否则只能拒绝 |

## 7. 接口清单

**已落地**：`requestCancel()` / `cancelRequested()`（跨线程取消）、
`policy()`（审核引擎归 JZShell 持有，见 §29）、终端内建 `m_shell` + 工作线程跑 `exec`。

**建议补（未做）**：

```cpp
// 展开后、执行前的审核钩子（审核下沉到真正的 argv，比文本级准）
using Verifier = std::function<bool(const std::string &program,
                                    const std::vector<std::string> &argv,
                                    std::string &why)>;
void setVerifier(Verifier v);

// 外部命令的 pid（kill 归属判定 + 展示）
int lastExternalPid() const;
```

## 8. 分期落地

| 期 | 内容 | 状态 |
|---|---|---|
| P1 | 终端内建 `m_shell`；`run()` 在工作线程跑 `exec`；删掉"新 shell"相关拒绝 | ✅ |
| P2 | 收尾走 `finishRun`；失败分级对齐 | ✅（run 记录/增量日志后来在 §29.6 删掉了） |
| P3 | 提示词与工具描述改写（有状态 + POSIX 子集） | ✅ |
| P4 | JZShell `setVerifier`，审核下沉到 argv；暴露 pid | 未做 |
| P4a | 引擎整段搬到 `JZShellPolicy`（`JZShell` 持有），终端的 `check*` 只转发 | ✅ 2026-11-09 |
| P4b | `JZShell::runSimple` 执行前调 `policy()`（展开后的 argv），终端不再自己审 | 未做 |

## 9. 已知取舍（写下来，免得以后争论）

- **没有并发**：一个终端一条前台命令。要并发就多开终端（`JZTerminalRegistry` 本来就是多终端）。
- **没有 PTY**：`vim`/`top`/`python -i` 仍然做不了，这是解释器路线的固有代价。
- **只是 bash 方言的子集**：`[[ ]]`/数组/heredoc/`case` 都已实现（见 §2），但进程替换、
  关联数组、作业控制、`getopts` 等仍然没有；模型提示词里不逐一解释，靠报错反馈。
- **超时的粒度变了**：以前是"整条命令一个定时器"，现在是"每条外部命令一个超时"，
  `for i in …; do sleep 1; done` 这种可能整体跑很久但每条都很快 —— 需要在终端层再兜一层
  总时长（工作线程里轮询 `m_shell->cancelRequested()`）。

---

# 第二部分：兼容性基线（bash 5.2 `tests/`）

> 被测对象：`build/test/bin/Debug/jz_shell.exe`（`JZShell/JZShellMain.cpp` 的演示程序）
> 参照对象：Git for Windows 自带的 `bash`（`/usr/bin/bash`）
> 宿主：Windows + Git Bash（MSYS2），无 WSL

## 10. 现状

| 被测 shell | 用例数 | PASS | FAIL | HANG |
|---|---|---|---|---|
| `/usr/bin/bash`（参照基线） | 85 | **53** | 18 | 14 |
| `jz_shell` | 85 | **13** | 69 | 3 |

- `jz_shell` 的 13 个 PASS：`run-dbg-support2` `run-dynvar` `run-extglob2` `run-extglob3`
  `run-ifs` `run-input-test` `run-invert` `run-lastpipe` `run-nquote1` `run-parser`
  `run-strip` `run-tilde` `run-tilde2`。
- **`run-ifs` 是 jz 过了而 bash 没过**（bash 那边 HANG）—— 目前唯一一处 jz 优于基线的用例。
- bash 自己也有 18 FAIL / 14 HANG，绝大多数是 **MSYS2 平台差异**（路径翻译、缺 `rsh`、
  job control / 信号 / 进程替换、交互式 `read`），不是 bash 的 bug。所以这套用例在本机的
  上限约 53/85，**不是 85**。

bash PASS 而 jz FAIL 的 41 个（按缺的语义归类见 §14）：
`run-alias` `run-appendop` `run-arith` `run-arith-for` `run-array2` `run-attr` `run-braces`
`run-case` `run-casemod` `run-complete` `run-comsub` `run-comsub-eof` `run-comsub-posix`
`run-cprint` `run-dbg-support` `run-dirstack` `run-exportfunc` `run-func` `run-getopts`
`run-herestr` `run-histexpand` `run-history` `run-iquote` `run-mapfile` `run-nameref`
`run-nquote` `run-nquote2` `run-nquote3` `run-nquote5` `run-posixexp2` `run-posixpat`
`run-posixpipe` `run-precedence` `run-printf` `run-quote` `run-quotearray` `run-rhs-exp`
`run-set-e` `run-set-x` `run-trap` `run-type`

**演进过程**（保留作记录）：首轮 0 PASS，80/84 个用例在解析阶段就返回"不支持"；
补了 `$( )`/函数/脚本执行/`!` 取反后拿到第 1 个 PASS（`run-invert`），解析失败降到 10/84；
再补 `[[ ]]`/`case`/数组/heredoc/`&` 后台等之后涨到现在的 13。
**"跑不起来"已经解决，"跑得对不对"是当前的主要矛盾。**

### 10.1 为什么 PASS 数天然很低

bash 的 `tests/run-*` 判定方式是**整份输出逐字节比对**：

```sh
${THIS_SH} ./invert.tests > ${BASH_TSTOUT} 2>&1
diff ${BASH_TSTOUT} invert.right    # 返回 0 才算过
```

所以"通过率"的单位是**文件**，不是命令。`invert.tests` 只有 10 行输出，但它覆盖了
`!` 前缀 ×（简单命令 / 子 shell / 管道）的 10 种组合；`arith.tests` 有 263 行，
`quote.tests` 有 182 行 —— 只要有一处语义不同，整个文件记 FAIL。

而且这些是 bash 团队的**回归测试**，不是入门示例：它们假设 shell 已经完整实现了多行引号、
`$'...'`、反引号、`case`、数组、`set -e` 等一整套语义。所以不存在"简单的 hello world 用例"
—— 最"简单"的 `run-invert` 也要求 `!` + 子 shell + 管道 + 重定向全部正确。

判断进展时，除了 PASS 数，还要看**解析阶段失败的用例数**和 **diff 行数**。

## 11. 用例集合

来源：bash 5.2 官方源码包的 `tests/`（`mirrors.aliyun.com/gnu/bash/bash-5.2.tar.gz`；
savannah 走代理连不上）。`tests/` 下有 **85** 个 `run-*` 驱动脚本（其中 84 个形如
`${THIS_SH} ./xxx.tests` + `diff`，另有 `run-all`/`run-minimal` 这类自成一体的脚本），每个形如：

```sh
${THIS_SH} ./arith.tests > ${BASH_TSTOUT} 2>&1
diff ${BASH_TSTOUT} arith.right && rm -f ${BASH_TSTOUT}
```

即：用 `$THIS_SH` 跑 `<name>.tests`，再与 `<name>.right` 逐字节 diff。`$THIS_SH` 换成谁，
被测的就是谁。

### 11.1 两个必须补的前置条件

1. **测试助手 `recho` / `zecho` / `printenv`**
   官方由 `make` + gcc 从 `support/*.c` 编译，本机没有 gcc。
   处理：写独立 C（不 include bash 的 `config.h`），用 CMake + VS2022 `cl` 编成 exe 放到 `tests/`。
   关键点：三个程序都必须 `_setmode(_fileno(stdout), _O_BINARY)`，否则 MSYS2 下输出 CRLF，diff 全错。
   （只补这三个助手，bash 的通过数从 46 → 50。）

2. **`tests/bash`**
   `run-set-x` 的 shebang 是 `#!../bash`（in-tree 构建产物）。没有它就直接 `No such file or directory`。
   处理：用系统 bash 顶替，或把 shebang 改成绝对路径。

### 11.2 jz_shell 的调用约定差异

bash 测试套件用**位置参数**调用被测 shell（`$THIS_SH ./xxx.tests`），`jz_shell` 也认这个形式
（`--script <文件>` 与 `-c "..."` 是给它单独用的）。所以 `$THIS_SH` 直接指可执行文件即可，
不需要包装脚本 —— `run-*` driver 是被 shell 直接执行的、`*.tests` 是被 `$THIS_SH` 执行的，
两者都不经过 `looksLikeShellScript()` 的 shebang 判定。

> 唯一的例外：`jz_shell` 的 `--script` **不转发位置参数**，所以拿 `--script` 跑 driver 时
> `$1` 之类会丢。用位置参数形式（`jz_shell ./run-xxx`）就没这个问题。

## 12. 阻塞点分布与补齐过程

### 12.1 首轮：jz_shell 的首个阻塞点

对每个用例采集 `jz_shell` 自己输出的 `[error]` 行（同一用例可能有多条）：

| 数量 | 报错 | 对应能力 |
|---|---|---|
| 33 | `不支持命令替换 `$( )`` | 命令替换 |
| 18 | `语法错误: 多余的 `(``  | 函数定义 `name() { ... }` |
| 11 | `CreateProcess 失败（错误码 193）` | 无法执行 shell 脚本（无 shebang 处理） |
| 6 | `语法错误: 多余的 `)`` | 同上，函数体/子 shell 收尾 |
| 3 | `不支持子 shell `( )`` | 子 shell |
| 2 | `重定向 `>` 后面缺少目标文件` | 紧跟变量的 `>$var` 形式 |
| 2 | `不支持后台运行 `&`` | 后台任务 |
| 2 | `for 后面需要变量名` | 算术 `for ((i=0;i<n;i++))` |
| 1 | `语法错误: 这里需要 `then`, 实际是 `(`` | `if` 里带子 shell/函数 |
| 1 | `不支持 heredoc(`<<`)` | here-document |

另外有 4 个用例（`run-nquote2`、`run-nquote3`、`run-nquote4`、`run-strip`）没有 `[error]` 行，
是纯输出差异——其中一部分来自 `jz_shell` 输出 CRLF（它用 C 文本模式 `printf`），
这部分是**测量工具的问题，不是 shell 语义问题**，把 stdout 改成二进制模式即可消掉。

按解锁用例数排的优先级：

1. `$( )` 命令替换 —— 33 个用例直接卡在这里 —— **已完成**
2. 函数定义 `f() { ... }` —— 24 个用例（18 + 6）—— **已完成**
3. 能执行 shell 脚本（shebang / `.sh`）—— 11 个用例 —— **已完成**
4. 子 shell `( )`、后台 `&`、算术 `for`、heredoc —— 零星

### 12.2 第二轮补齐的能力

| 能力 | 实现要点 |
|---|---|
| `$( )` 命令替换 | 词法阶段按括号配对整体收进词；展开阶段用 `captureCommand()` 真跑一遍，只取 stdout，并回滚 cwd/env/退出码 = 子 shell 语义；内层再解析（支持嵌套） |
| `$(( ))` 算术 | 递归下降求值器：`** * / % + - << >> < <= > >= == != & ^ \| && \|\| ! ~ ?:`、括号、变量（未定义为 0）、十进制/十六进制 |
| 函数定义/调用 | 新增 AST 节点 `Function`；`f() { ... }`、`f ()\n{ ... }`、`f() ( ... )` 三种写法；调用时绑定 `$1..$9`/`$#`/`$@`，结束后还原 |
| `local` / `return` | `local` 记录旧值到保存栈，函数返回时逐个还原；`return` 设置返回标志与退出码 |
| 子 shell `( ... )` | 新增 AST 节点 `Subshell`；执行前后保存/恢复 cwd、env、位置参数 |
| `!` 前缀取反 | `parsePipeline` 先吃掉 `!`（可叠加），`Node::negate` 在 `runNode` 收尾时把 status 取反；作用对象是整条管道 → **拿下第一个 PASS（`run-invert`）** |
| 执行脚本文件 | 目标文件以 `#!` 开头且不含 `\0` 时，用本解释器跑（剥掉 shebang 行），位置参数按 argv 注入，状态隔离。**不再报 CreateProcess 193** |
| 输出可比对 | `jz_shell -q` 关闭 `$ cmd` / `[exit N]` 横幅；stdout/stderr 设 `_O_BINARY`，不再有 `\r` |

对应源码：`binary/agent_tool/JZShell/JZShell.cpp`、`JZShell.h`、`JZShellMain.cpp`。

## 13. 最接近通过的用例

早期按 diff 行数排过一遍，结论是：`run-invert` 之后**没有"再补一处就过"的用例**了，
最近的几个（`run-posix2` / `run-dynvar` / `run-dbg-support2`）各需要 2~3 个子系统。
后来 `run-dynvar` 与 `run-dbg-support2` 都过了（§10），剩下的差距都是"一簇语义"级别的。

## 14. 现在还剩什么

按语义归类（右列是受影响用例的例子）：

| 缺失 | 影响的用例举例 |
|---|---|
| printf 的格式符覆盖不全 | `run-printf` |
| 引号边角（`$'...'` 的多行/转义组合、`iquote`） | `run-nquote` `run-nquote2` `run-nquote3` `run-nquote5` `run-iquote` `run-quote` |
| `set -e` / `set -x` / `set -o` 的完整语义 | `run-set-e` `run-set-x` `run-shopt` |
| 算术的优先级细节与 `+=` | `run-arith` `run-arith-for` `run-precedence` `run-appendop` `run-rhs-exp` |
| `case` 的 fallthrough / 复合模式 | `run-case` `run-casemod` `run-posixpat` |
| 命令替换的边角（EOF、posix 模式） | `run-comsub` `run-comsub-eof` `run-comsub-posix` |
| 数组的边角（`${!a[@]}`、负下标、nameref、assoc） | `run-array2` `run-nameref` `run-attr` `run-braces` |
| `alias` / `type` / `command` 的报错文案与行为 | `run-alias` `run-type` `run-cprint` |
| 历史与展开（`history`、`histexpand`、`exportfunc`） | `run-history` `run-histexpand` `run-exportfunc` `run-dirstack` |
| `trap` / `getopts` / `mapfile` / here-string | `run-trap` `run-getopts` `run-mapfile` `run-herestr` |

结论：**接下来不该继续"铺功能"，而应该挑用例逐个攻** —— 挑一个目标用例，把它需要的语义
一次做齐，再按用例簇推进；否则一直停在"跑得动但都不对"的状态。

## 15. 逐例明细

完整 85 例的当前结果在 `build/bench/results/align-align.tsv`（`build/` 被 gitignore）。
早期（jz_shell 未补任何能力时）的逐例表曾放在这里，用来定位阻塞点，结论已进 §12.1。


## 16. 复现

```sh
# 0) 准备（一次性）
#    - bash 5.2 源码解压到 build/bench/bash-5.2
#    - tests/ 下放 recho.exe / zecho.exe / printenv.exe（CMake + VS2022 编译）
#    - tests/bash -> 系统 bash

# 1) 全量对齐：bash 与 jz_shell 各跑一遍 85 个用例
cd build/bench
CAP=20 sh align-bash-vs-jzshell.sh align      # 产物 results/align-<label>.{tsv,log}

# 2) 单个用例（手工看输出）
cd bash-5.2/tests
export TMPDIR=/tmp PATH=.:$PATH
THIS_SH=/usr/bin/bash BASH_TSTOUT=/tmp/bt.out timeout 20 ./run-arith
diff /tmp/bt.out arith.right
```

判定：**driver 的退出码** —— `diff` 相同则 `rm` 掉输出文件、脚本退出码 0 = PASS；
`timeout` 命中 124 记 HANG；其余记 FAIL。
（⚠ 不要拿 `${BASH_TSTOUT}` 文件在不在当判据，PASS 时它已被 driver 自己 `rm` 掉了。）

## 17. 已知测量误差

- **CRLF**：`jz_shell` 用文本模式输出，`\r` 会让每一行都 diff 失败。这会**低估**通过数。
- **MSYS2 能力缺失**：涉及 job control、信号、进程替换、交互 `read` 的用例在宿主上会 HANG，
  对两边一视同仁，但对 bash 来说这些本来应该是 PASS。
- 用例依赖的 `recho`/`zecho`/`printenv` 是自建替身，行为对齐原 C 实现，但未做逐字节回归。

## 18. 下一步

已完成：stdout 二进制模式（`-q` + `_O_BINARY`）、`$( )` / 函数 / 脚本执行、
以及"改为按用例推进"（`run-invert` 是第一个 PASS，之后又拿下 12 个）。

**接下来**：从 §10 那 41 个"bash 过而 jz 不过"里挑一个语义最集中的用例簇做齐
（例如 `run-printf` 只差 printf 的格式符覆盖、`run-quote`/`run-nquote*` 只差引号边角），
每轮结束重跑全量对齐，看 PASS 数有没有涨（当前 jz=13，基线 bash=53）。

> 测量提醒：`PASS` 是"整份输出逐字节相同"，补一半语义仍然是 FAIL。
> 判断是否有进展，除了 PASS 数，还要看 **`解析失败` 的用例数**。

---

# 第三部分：后台任务与进程化决策（2026-11-11）

## 19. 结论

**保留「进程内库调用 + 后台用线程」的现状，暂不把 JZShell 拆成独立 exe 走 IPC。**

| 事项 | 结论 |
|---|---|
| JZShell 与 agent 的关系 | 继续同进程（lib 调用），不做 `--serve` 进程化 |
| `cmd &` 的后台执行 | 外部命令 → 分离进程；函数/复合命令/管道/脚本 → **线程**（模拟 fork） |
| 审核策略归属 | 路径判定只用终端的 `m_config`（静态 `checkReadIn/checkWriteIn`）；程序审调 shell 里的 policy（见 §29）|
| 为什么线程可接受 | CLI 与 code_agent 都是常驻进程，线程生命周期跟随进程；不需要跨进程同步 |
| 什么情况下才回头做 IPC | 需要「shell 崩溃不拖垮 agent」或「agent 重启后会话仍在」时（见 §27） |

## 20. 背景：本来要解决什么

`cmd &` 之前是"当分隔符、同步执行"，等于没有后台。补上之后有两种实现路线：

- **路线 A（进程化）**：JZShell 编译成独立 exe，`JZVirtualTerminal` 通过 `JZLocalSocket` 通信；
- **路线 B（当前采用）**：仍然库调用；后台任务按"能否直接 exec"分档，实在不能的用线程。

## 21. 现在的实现：后台任务分两档

| 写法 | 走哪条 | 有无线程 | pid |
|---|---|---|---|
| `./server &`、`python app.py &`（纯外部命令）| `JZProcess::start()` + `detach()` | 无 | 真实 pid |
| `f1 &`（函数）、`{ ...; } &`（复合命令）、`a \| b &`、`./x.sh &`（脚本文件）| 复制一份 `JZShell` 状态 + `JZTaskThread` | 1 个 | 慢路径没有 pid |

要点：

- 输出的去向**由命令自己的重定向决定**：`cmd > log 2>&1 &` 写文件（边跑边写），没重定向就丢弃
  （父 shell 已回包，那一路没有接收者）；
- `nosuchcmd &` 与 bash 一致：**父 shell** 打 `command not found`，退出码仍是 0（不触发 `set -e`）；
- 慢路径跑完把**没被重定向掉**的 stderr 打到进程 stderr（bash 的后台 stderr 也是终端）。

## 22. 为什么后台不用"新拉一个 shell"

bash 的标准做法是 `fork()`：子进程是**内存镜像副本**，函数表、变量、别名、cwd、选项全在。
如果改成 `jz_shell -c "<原文>"`，等于 `fork+exec` 的语义：

| 状态 | fork（bash 标准） | 新 shell 进程 |
|---|---|---|
| 函数 `f1` | ✅ | ❌ 找不到（除非 `export -f`）|
| 未 export 的变量 `x=1; echo $x &` | ✅ 打印 1 | ❌ 空 |
| 别名 / `set -e` / `shopt` | ✅ | ❌ 丢 |
| cwd | ✅ | ⚠️ 要靠 `--cwd` 传 |

`f1 &` 这种用例，函数体本身就是要执行的东西，新 shell 里根本不存在。Windows 没有 fork，
`RtlCloneUserProcess` 是未文档化 API 不能上生产，所以**线程 + 状态副本**是"内存镜像复制"
的等价替代（Git Bash 走的是 Cygwin 在用户态复制地址空间的 fork 模拟，代价是几十 MB 级拷贝）。

## 23. 为什么暂不进程化（四个硬问题 + 一个前置风险）

接口面其实很小——`JZVirtualTerminal.cpp` 对 `m_shellImpl` 只有 12 处调用，执行的唯一入口是
`sh->exec(cmd)`。真正的成本在这四点：

**P1（硬约束）`policy()` 不能跟着 shell 走。** `JZVirtualTerminal::checkRead/checkWrite`
是给 `JZCodeTools` 的文件工具用的（判断路径能不能读写），它不经过 shell。policy 搬进 exe，
文件工具就失去审核能力。→ **2026-11-11 已拆开：路径判定只用 config（静态函数），程序审仍调 shell，见 §29。**

**P2（安全）`cwd` 不同步会让路径审核错位。** 现在 `checkExec(head, argv, base)` 的 base 来自
终端自己的 `m_cwd`；进程化后 `cd` 发生在 shell 进程里，agent 用旧 cwd 判定 → 可能放行本该
拒绝的 `rm x`。

**P3 输出要改成流式。** 现在 `exec()` 一次性回包，而"超时被杀前保留已输出内容"依赖同一个
对象里的缓冲；进程化后必须有 `{id,stream,data}` 流式回传，否则长命令在超时前什么都拿不到。

**P4 exe 缺失 = 终端全废。** 现在 lib 永远不会缺；改成 exe 后打包遗漏/杀软拦截/路径不对，
`terminal_run` 直接不可用，需要明确的降级策略。

**前置风险：`JZLocalSocket` 还没测过。** 它 Windows 上走 `AF_UNIX`（Win10 1803+）或回退
`127.0.0.1`，嵌入式还会退化成"进程内全局变量"，且没有粘包/断线/大消息的测试。

## 24. 为什么线程方案在常驻进程里是合适的

- `jz_shell`（CLI）和 `code_agent` 都是**常驻进程**，后台线程的生命周期跟着进程走，
  不需要"跨进程存活"这种语义；
- 线程方案让 `f1 &`、`{ ...; } &`、`a | b &` 全部可用，代价只有一条：
  **进程退出时线程可能还在跑**（见 §25 的 `finish()`）；
- 线程里跑外部命令必须用 `JZTaskThread`（`JZProcess` 建定时器时会校验当前线程是
  `JZApplication` 登记的 `JZThread`，裸 `std::thread` 直接 assert 崩溃）。

## 25. 已落实的实现要点

| 位置 | 做法 |
|---|---|
| `JZProcess` | 每路 IO 一个 `ChannelTarget`（`Pipe/File/Handle/Null/Forward`），后设覆盖先设；`setStandardXxxFile(path, Truncate\|Append)` / `...Handle(intptr_t)`（借用，不关）/ `...Null()` |
| `JZProcess::start()` | 尊重上述设置：设了文件/句柄/NUL 的那一路不建管道；**同名文件复用同一句柄**（否则 2>&1 两路各自从 0 写互相覆盖）|
| `JZProcess::detach()` | 纯应用层放手：`killTimer` + 摘掉作业的 `KILL_ON_JOB_CLOSE` + 关句柄；有托管管道时 `canDetach()` 为 false |
| 句柄继承 | `STARTUPINFOEX + PROC_THREAD_ATTRIBUTE_HANDLE_LIST`，只继承三个目标句柄（否则宿主的管道写端被继承，退出时等不到 EOF）|
| `JZShell::spawnBackground` | 快路径 `start()+detach()`；慢路径 `forkForBackground()` + `JZTaskThread` |
| `JZShellMain` | `finish(rc)`：还有后台任务在跑就 `fflush` 后 `_exit(rc)`（`~JZApplication` 断言线程表为空，不能正常析构）|
| `exec` 内建 | 执行完置 `m_exiting/m_exitCode`（bash 的 exec 是替换进程，后面的语句不再执行）|

## 26. 已知限制（写下来，免得以后争论）

- **`wait` 是空操作**：`f1 &; wait; echo $?` 拿不到函数返回值（bash 是 5，我们是 0）。
- **慢路径的后台任务不跨进程**：agent 退出即消失；模型侧也无法停它（`terminal_cancel` 工具已删，
  中断链路的 `cancel()` 到不了慢路径副本 —— 它的 `m_cancelRequested` 是独立的）；
  它内部起的外部命令仍挂在带 `KILL_ON_JOB_CLOSE` 的作业上。
- **脚本文件后台目前也走慢路径**（`./x.sh &` 应该是一个子进程，语义上更接近 bash，待优化）。
- **`_exit` 绕过静态析构**：有后台任务在跑时进程直接退出，不做全局清理。
- **函数后台的半成品语义**：`$!` 没有值、不能 kill —— 这也是"必要时可以砍掉 `f1 &`"的依据。

## 27. 如果将来要进程化：路线

前置：先补 `test_localsocket`，至少覆盖 echo 往返、4MB 单条消息（粘包）、客户端断开、
服务端被杀、两客户端并发、Windows 强制走 `127.0.0.1` 回退。

```
阶段 0  test_localsocket（6 条）                       ← 没有它，后面都是空中楼阁
阶段 1  抽 IJZShellBackend（exec/cancel/配置下发）
        InProcBackend 包住现有 JZShell → 52 个用例仍须 12 PASS（零回归保险）
阶段 2  OutProcBackend：LocalSocket + 流式输出 + cwd 回传
        同一批用例逐条对比输出（不只看 PASS/FAIL）
阶段 3  删 InProcBackend，JZShell 从 agent_tool 移出，编译成独立 exe 并纳入发布包
```

进程化时必须先回答：

1. **policy 放哪**：A 只留 agent（能力等于现在，P2 的洞补不上）；B 两份 + 配置下发（正确但复杂）。
2. **一终端一进程，还是一进程多会话**：前者最简单（`cwd/env` 天然隔离），后者要 `session_id` 路由。

建议：把"审核下沉到执行层"当成**独立事项**，不要和进程化捆在一起——两个变量同时动，
出问题无法定位。

## 28. 回归基线（2026-12-26 实测）

| 项 | 结果 | 说明 |
|---|---|---|
| bash-5.2 全量矩阵（85 个 `run-*`） | **bash PASS=53 / HANG=14 / FAIL=18**<br>**jz PASS=13 / HANG=3 / FAIL=69** | `results/align-align.tsv`；跑法见 §16 |
| `test_terminal_tools` | ALL PASS | |
| `test_sharedmem` | ALL PASS | 含跨进程 attach |

bash 的 18 FAIL / 14 HANG 基本都是 MSYS2 平台差异（见 §10），所以**这套用例在本机的上限
约 53/85**，不是 85。jz 与基线的差距集中在 41 个用例上，明细见 §14。

> 跑法（**不要把 `jzsh` 包装脚本加回来**：多一层 bash 会改变环境，`run-parser`/`run-lastpipe`
> 会因此对不上期望）：`$THIS_SH` 直接指可执行文件。

## 29. 审核分层：一份 config + 一份 policy（2026-11-11）

### 29.1 问题

同一个 `JZShellPolicy` 之前被两件不相关的事共用：

| 谁在问 | 问的是什么 | 走哪条路 |
|---|---|---|
| `JZCodeTools` 的文件工具 | 这个**路径**能不能读/写（目录边界、读写区域）| 不经过 shell |
| 终端跑命令前 | 这个**程序/参数**能不能执行（白名单、危险参数、安全底线）| 经过 shell |

前者只需要**配置**（zone / permissions），跟程序表、可信程序、危险参数毫无关系；
后者才需要完整的 policy 引擎。

### 29.2 现在的形态

```
JZVirtualTerminal
 ├─ m_config        ← JZVirtualTerminalConfig（只做路径判定，见 checkReadIn/checkWriteIn）
 └─ m_shellImpl     ← JZShell，唯一一份 JZShellPolicy，只给"执行前审"用
```

- **不放 policy 对象**：`JZVirtualTerminal` 只留 `m_config`；
- 文件工具/路径判定走静态函数（不需要程序表）：

  ```cpp
  JZShellPolicy::checkReadIn(m_config, path);
  JZShellPolicy::checkWriteIn(m_config, path);
  ```

- **程序/参数审核直接调 shell**：`policy()` 返回 `m_shellImpl->policy()`
  （`checkExec` / `checkCriticalFloor` / `resolvePath` 都走它）；
- `setTerminalConfig()` 同时做两件事：`m_config = config` + `policy().setConfig(config)`。

### 29.3 验证

| 项 | 结果 |
|---|---|
| `test_code_tools`（文件工具 + 审核）| ALL PASS (fail=0) |
| `test_terminal_tools` | ALL PASS (fail=0)（已按"单前台、无 run_id"重写）|
| 行为变化 | 无（入口审核仍在 `JZVirtualTerminal::run`，判定逻辑同一份）|

### 29.4 还没做的

`JZShell` 里那份 policy 目前**只有配置、没有调用点**（`m_policy` 仅出现于
`setBaseCwd`）。等"审核下沉"（展开 argv 之后再审，覆盖 `$CMD` / alias / `rm *` /
`eval` / `source` / `$( )`）落地时，调用点加在 `runSimple` 展开之后、`runExternal`
之前——那时它才真正开始工作。

### 29.5 顺带删掉的终端接口（同日）

终端不再有"外部 shell"这一层（命令由内建 `JZShell` 直接解释），也不再自持程序表：

| 删掉 | 替代 |
|---|---|
| `setShellProgram()` / `shellProgram()` | 无；固定内建解释器。`terminal.shellProgram` 只给 verify 脚本选解释器 |
| `setTrustedPrograms()` / `trustedPrograms()` | `JZVirtualTerminalConfig::programPaths` |
| `addProgram()` / `availablePrograms()` | 同上：`JZShellPolicy::setConfig()` 按 `programPaths` 补白名单 |

`ack.shell` 与启动日志里的 shell 字段固定上报 `jz_shell(内建)`。

### 29.6 删掉运行记录 / run_id / terminal_query（2026-11-11）

终端本来就是**单前台任务**（一次只有一条命令），"运行记录 + run_id + 增量查询"这套是为
早先的并发模型建的，此后一直空转。现在整条链路删掉：

| 删掉 | 现在 |
|---|---|
| `terminal_query` 工具（本地 / MCP / remote_ssh 的 `action=query`）| 没有。要看日志就让命令自己重定向(`> log 2>&1 &`)再 `cat`/`read_file` |
| `JZVirtualTerminal::run()` 返回的 run_id | 返回 `JZResult<void>`（成功 = 已开始）|
| `runSnapshot` / `runIds` / `advanceRunReadPos` / `activeRunId` / `RunRecord` / `RunRecordInfo` | 全删；只留一份在途 `RunTask`（命令 + 累积输出 + 回调）|
| `terminal_cancel` 的 `run_id` 参数 | 无参：停的就是当前那一条（该工具本身已于 2026-12-09 删除，见 29.7）|
| `RunTask` 按 runId 查找 | 单任务，直接取"唯一那条" |
| `NodePack_termQuery` | 协议包保留但节点只回一条"不再保留运行记录"，避免旧 cli 等 10s 超时 |

上下文阀（32KB 只回末尾）的提示行也改了：不再指路 `terminal_query`，改成
"自己 `| tail -50` 或重定向到文件再 read_file"（终端不再替你留全量日志）。

`test_terminal_tools` 同步重写（原来一半用例在测 query/run_id）：现在覆盖
前台回包、错误分支、`&` 后台、单前台互斥、中断(`pool.cancelAll`)、上下文阀 —— **ALL PASS**。

### 29.7 删掉 `terminal_cancel` 工具（2026-12-09）

`terminal_run` 是同步语义（`run()` 只回 `JZResult<void>`，结果在回调里），而 agent 一轮的
`tool_calls` 是**同一时刻全部发出**、要等这批全返回才进下一轮 —— 模型没有"命令还在跑时再发一条
调用"的时机；同批塞 cancel 只会误停同批的兄弟。所以这个工具没有调用场景。

停命令的能力保留在中断链路：`JZAgent::llmEnd()` 遍历 `m_pendingTools` 调 `tool->cancel()`
→ `JZTerminalRunTool::cancel()` → `JZTerminalPool::cancelAll()`（用户打断 / 单轮超时 / LLM 出错）。

连带修正：`terminal_cancel` 的描述曾让模型对 `cmd &` 的后台进程用 `kill <pid>`，但
`JZShellPolicy::dangerousArgReason()` 与 `JZShell` 的 `kill` 内建对带 pid 的用法一律拒绝
（终端拿不到 pid 归属）⇒ 两条路互相指。现在两处文案都改为"用 `timeout_ms` 限时 / 在命令里自带超时"。
