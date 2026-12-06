# Tile War 操作说明

## 启动

Tile War 现在是独立 exe，启动后窗口最大化：

```bash
test_game_war.exe
```

自动验证：

```bash
test_game_war.exe --auto
test_game_war.exe --auto --shot out.png
test_game_war.exe --map maps/blue_only.json
test_game_war.exe --test
```

`--auto` 会开启托管，双方都由 AI 控制。

`--test` 跑寻路用例：`base_all_grass.json` 只给 20×12 全草地和玩家数；用例引用它，叠加 `block` 禁格并在自己的 `units` 里定义单位（含城堡），按 `check.mover` 的整数 id 指名单位驱动 `WarScene::moveTo`。用例列表在 `check/cases.jsonl`，每行 `{"name": "straight", "file": "maps/straight.json"}`，`file` 是相对 `check/` 的路径。构建时整棵 `war/check/` 拷到 exe 同级的 `check/`；运行时清单固定读 `<exe>/check/cases.jsonl`，用例文件按 `file` 拼到 `<exe>/check/` 下。`--test --case 'straight,pass_*'` 按列表里的 `name` 用逗号分隔通配符（`* ?`，区分大小写）过滤，不匹配的用例文件根本不打开。同一个 mover 可以有多条 check，按各自的 `fromStep/maxSteps` 观察不同阶段。筛选在进入场景、创建地图时就完成；每帧在逻辑推进前只按 `step` 下发用例命令，正常 `updateUnits` 照常驱兵，**所有逻辑推进完之后再做 check 判定**。检查结束打印 PASS/FAIL 后切到下一张用例图，全部跑完打印汇总并调用 `jzApp->quit()` 直接退出程序。数据构建时拷到 exe 同级的 `check_maps/`，实现见 `check/`。

**命令与断言分开**：移动目标写在 `units[].command.goal`，`command.step` 指定第几步下发（0 = 出生即执行）；`check` 里也显式写 `goal` 作为断言目标，不从命令推导。`check` 是数组，可以放多个目标；地图只加载一次，所有命令按各自 `step` 在同一个循环里下发并一起推进。`check.fromStep` 是起始帧号，之前不做判定；`maxSteps` 默认 3600 步，从 `fromStep` 算起，超时即失败。同一 mover 不能出现在多个目标里。`check.expect` 三种判定：

- `arrive`（默认）：等 `moveTo` 走停后再判断是否落在 `goal` 上（`straight.json`）。
- `pass`：经过 `check.pass` 里任一格就算通过，不要求停下；没写 `pass` 时用 `goal` 当路过点（`pass_through.json`）。
- `stuck`：预期走不到目标。
- `dead`：预期单位死亡，不需要写 `goal`（`unit_death.json`）。
- `alive`：到期时目标仍在且未死亡即通过，不需要写 `goal`（`chase_kill.json` 里的蓝骑）。

不传 `--map` 时使用随机地图；传 `--map <json>` 时读取固定地图。固定地图 JSON 格式参考 `maps/blue_only.json`：

```json
{
  "name": "blue only",
  "players": 1,
  "size": { "cols": 24, "rows": 16 },
  "seed": 7,
  "blocked": [[8, 6], [8, 7]],
  "road": [[3, 12], [4, 12]],
  "mines": [[10, 8], [13, 8]],
  "units": [
    { "id": 1, "team": "blue", "kind": "Castle", "at": [1.5, 13.5] },
    {
      "id": 2, "team": "blue", "kind": "Knight", "at": [4.5, 11.5],
      "command": { "type": "move", "goal": [9.5, 11.5] }
    }
  ]
}
```

- `players` 是玩家数量（1 或 2），player i 对应 team i（0=blue, 1=red）。每个 player 一棵战略树，金币与招募都归 player。
- `ai` 可选布尔数组，按 player 指定是否由 AI 控制；不写时沿用默认（蓝方玩家、红方 AI）。`chase_kill.json` 用 `"ai": [false, false]` 让红蓝都是玩家。
- `fog` 可选布尔值控制迷雾，`fogVision` 控制己方单位/城堡视野半径（默认 6 格）。迷雾只影响显示与玩家点击：未探索格在世界和小地图上盖黑，点击移动/攻击/采集无效；己方单位走过就永久打开，不再重新关闭，寻路和 AI 仍按真实地图工作。
- `units[].id` 是非负整数，直接作为运行时单位 id；`m_nextId` 从地图里最大 id + 1 开始，招募/临时单位不会撞号。`check.mover` 也用这个整数 id。
- 战斗按 HoMM3 口径：单体 `hp/attack/defense/damage_min/damage_max/growth` 来自 H3 原表（`units.csv` 的 `h3` 列 -> `h3_creatures.csv`）；攻击差 `k=A-D`，`k>=0` 时系数 `min(3,1+0.05k)`，`k<0` 时 `max(0.3,1-0.025(-k))`；每击伤害 = 栈数量 × 单体伤害骰 × Buff × 攻防系数，超载部分折算死亡数，右下角小方格显示数量。
- 星级保留显示但不参与数值；游戏时间 1 天 10 秒、7 天一周（70 秒）、4 周一月（280 秒）。城堡和矿按**游戏日**结算金币（城堡 4/天，每座矿 2.5/天）；城堡每周按 `growth` 累加一次产量库存，没用完会累计。点击己方城堡显示出兵界面，点击一次只出一周产量，有钱但库存不足也不能出。
- 城堡有兵种建筑：默认只解锁 Sword/Archer（1/2 级兵），其它兵种要先造对应建筑才能出兵；逻辑见 `WarCastleRules::buildUnitBuilding()` / `WarScene::buildUnitBuilding()`，暂不接建造 UI。
- HUD 已拆到 `war/ui/` 下的 JWidget 子控件（`WarStatusHud/WarRecruitHud/WarMinimapHud/WarOverlayHud`），鼠标事件转发回 WarScene。
- 英雄：`kind: "Hero"`、`hero: <heroes.csv id>`，无 HP、不能攻击；四维为魔力/知识/攻击/防御，攻击术/防御术/箭术按半径光环作用附近友军。每队最多 4 个英雄，每个 Ctrl 编组最多 8 个单位且最多 1 个英雄。英雄受击时平分给附近友军，没有友军则死亡。
- 士气/幸运在 `units.csv` 的 `morale/luck` 列（-3..3）：幸运正负直接给 0.5x/1.5x 伤害；高士气命中后立即清攻击冷却，低士气攻击时有概率短暂无法行动。攻击冷却已有（`WarUnit::atkCd`）。
- 城堡也是 `units` 里的一项，`kind: "Castle"`，只有一个 `at`；占地由城堡自身 footprint（2×2）决定。没有红方城堡时 HUD 显示 `RED none`。
- 坐标单位是格，可带小数；内部世界坐标 = 格坐标 × 64。
- `commands` 与 `units` 并列：`units` 只负责初始化（id/team/kind/at），命令全部写在顶层 `commands`，每条用 `unit` 指执行者 id、`step` 指定第几步下发；`attack_unit/follow` 的 `target` 也是单位 id。
- `units[].command` / `units[].commands` 仍可写（普通固定图的简写），check 用例统一用顶层 `commands`。
- `command.type` 支持：
  - `guard` / `hold`
  - `move` / `attack_move`：需要 `goal`
  - `patrol`：至少需要两个 `points`
  - `attack_unit` / `follow`：需要 `target`，填目标单位的 `id`
  - `gather`：需要 `mine` 下标
  - `attack_castle`：可选 `castle` 下标，默认红方城堡

## 胜利目标

通过 `victory` 配置：

```json
"victory": {
  "type": "survive_time",
  "team": "blue",
  "seconds": 60
}
```

支持四种目标：

| `type` | 附加字段 | 含义 |
|---|---|---|
| `destroy_building` | `castle` | 摧毁指定城堡；不填则选敌方城堡 |
| `eliminate_all` | 无 | 消灭所有敌方单位 |
| `reach_point` | `goal`, `radius` | 任一胜利方单位进入目标点半径；单位是格 |
| `survive_time` | `seconds` | 坚持到指定秒数 |

- `team` 是胜利方，省略时单阵营地图自动使用该阵营，双阵营默认蓝方。
- 随机地图保持默认规则：摧毁敌方城堡获胜。
- 固定地图省略 `victory` 时：
  - 有敌方城堡 → 摧毁敌方城堡；
  - 只有敌方单位 → 消灭所有敌人；
  - 单阵营地图 → 坚持 60 秒。
- 单阵营地图不能设置 `eliminate_all`，配置会直接报错。

`maps/blue_only.json` 使用 `survive_time` 示例。

## 胜负目标

蓝方对抗红方 AI：

- 随机地图双方各有一座城堡；固定地图可只配置蓝方城堡；
- 地图上有金矿，单位站在矿相邻格即可占领，占领后持续产出金币；
- 用金币招募部队，摧毁敌方城堡获胜；
- 城堡会自动产生基础金币，占领矿会增加收入。

## 鼠标操作

### 左键：只负责选择

- 左键点己方单位：选中该单位。
- 左键拖动：框选范围内所有己方单位。
- `Shift + 左键`：把单位加入/移出当前选择。
- 双击己方单位：选中更大范围内的同兵种单位。
- 左键点空地：取消当前选择，不下令。
- 左键点界面按钮：执行对应界面操作，如招募、托管开关、小地图跳转。

选中单位会有粒子反馈和黄色选中圈；HUD 顶部会显示选中数量或主单位详情。

### 右键：给目标

选中单位后：

| 右键目标 | 行为 |
|---|---|
| 可走空地 | 移动，移动过程中不会攻击 |
| 不可走地形 | 自动吸附到最近可站世界坐标后移动 |
| 敌方单位 | 攻击指定目标 |
| 己方单位 | 跟随该单位 |
| 金矿 | 采集/占矿 |
| 敌方城堡 | A 过去；途中照常攻击附近敌人，到城堡后攻击城堡 |
| 小地图 | 选中单位后右键对应位置，直接移动过去 |

右键会取消上一条命令的残留目标，再下发新命令，但保留当前选择；点击处会出现灰色反馈粒子。

### `A + 左键`：攻击移动

命令键是左键修饰键，按住的同时点击目标：

- `A + 左键` 地面：攻击移动，沿路遇敌自动攻击，没有敌人则继续走到点击的世界坐标。
- `A + 左键` 敌人：强制攻击该目标。
- `M + 左键` 地面：普通移动。
- `P + 左键` 地面：在单位当前位置与目标点之间往返巡逻。
- 按住 `A/M/P` 时左键点小地图：按对应命令作用到小地图世界点。
- 点地命令（`A/M/P + 左键地面`、`H/G`）执行后取消选择；右键下令保留选择。
- `A + 左键` 点到敌人是目标命令，不取消选择。

不需要先按键再进入“待输入命令”模式；`H/G` 仍然按下即生效。

## 键盘操作

### 招募

招募顺序与 `assets/data/units.csv` 一致（花费取 H3 原表，见下）：

| 按键 | 兵种 |
|---|---|
| `Z` | Sword / 剑士 |
| `X` | Archer / 弓手 |
| `C` | Knight / 骑士 |
| `V` | Mage / 法师 |
| `B` | Priest / 僧侣 |

也可以点底部招募栏。`1-9` 已用于编组，不再用于招募。

兵种表分成两半：

- `assets/data/units.csv`（入库）只放项目自己的配置：
  `kind` / `name` / `icon` / `h3`（对应 H3 生物名）/ `def`（素材导出用）/ `range` / `morale` / `luck` / `weapon` / `gem` / `attack_type` / `skills`。
  `range` 按两个单位碰撞圆边缘判定，中心距判定为 `range + 双方 hitRadius`。
- `assets/data/h3_creatures.csv`（**不入库**，`tools/export_assets.py` 从 H3 的
  `H3bitmap.lod/CRTRAITS.TXT` 导出）提供 `hp` / 攻 / 防 / 伤害 / `speed` / `cost` / `growth`。
  `units.csv` 的 `h3` 列按名字去它里面查，名字对不上启动直接报错。

骑士当前射程为 `64`，按双方碰撞圆边缘计算；默认 `hitRadius = 12` 时中心距可达 `88`。

### 编组

| 按键 | 行为 |
|---|---|
| `Ctrl + 1..9` | 把当前选择分配到对应组 |
| `Ctrl + Shift + 1..9` | 把当前选择追加到对应组 |
| `1..9` | 选择对应组 |
| 快速双击同一个数字键 | 镜头定位到该组中心 |

### 命令快捷键

主要推荐使用鼠标操作；以下命令快捷键仍可用：

| 按键 | 命令 |
|---|---|
| `M` | 移动：之后左键点地面 |
| `A` | 攻击移动：之后左键点地面或敌人 |
| `P` | 按住 `P + 左键` 目标点，单位在出发位置与目标点之间往返 |
| `G` | 待机：攻击附近敌人，目标跑出守卫范围后返回原地 |
| `H` | 原地不动：不移动，只攻击射程内敌人 |

### 其他

| 按键 | 行为 |
|---|---|
| `R` | 重开随机地图 |
| `T` | 切换托管；开启后蓝方交给 AI，用户键鼠下令会自动关闭托管 |
| 方向键 / `W` / `S` | 移动镜头 |
| 鼠标移到地图边缘 | 自动滚动镜头，光标形状随边缘方向变化；底部招募栏和右上角小地图附近不会触发 |

`A/D` 已让给命令快捷键使用，不再用于镜头平移。

## 命令执行架构

- `WarUnitAi::attach()`：电脑方决策树，只负责下发 order。
- `WarUnitAi::attachOrders()`：每个单位一棵命令执行树，负责按 order 选择目标/路径并调用场景结算接口。
- `WarScene::updateUnits()`：推进两棵树，不再做命令层 if/else；移动、攻击、动画、死亡清理仍在场景结算。
- `war_unit_types.*`：兵种/队伍/指令类型与属性查询。
- `war_unit.*` / `war_unit_behavior.*`：单位实体与纯行为逻辑。
- `war_castle.*`：城堡状态、数值规则、出生/靠近/碰撞几何与城堡渲染。
- `JZSprite` 子精灵：z 只排同父子项；父子树整体按父 z 参与层排序，父先画、子后画，子可设置 `stackBehindParent` 画在父后。质量条与星级是 `WarUnit` 的子精灵。
- `war_skills.*`：CSV 数据加载与引用校验；没有内置默认数据，缺表/缺列/非法值均为配置错误。

## 命令语义

| 命令 | 语义 |
|---|---|
| `Move` | 只走到目标，不攻击 |
| `AttackMove` | 沿途攻击附近敌人，没敌人继续原路径 |
| `AttackUnit` | 追击指定敌人直到目标失效，随后回守卫点 |
| `Patrol` | 在出发点与目标点之间往返；途中遇敌攻击，没敌人继续巡逻 |
| `Guard` | 待机；攻击附近敌人，超出守卫范围后回原位 |
| `Hold` | 原地不动；只攻击射程内敌人，不追击 |
| `Follow` | 跟随友方目标，目标移动后重新寻路 |
| `Gather` | 走到矿相邻格并占领 |
| `AttackCastle` | 旧编号保留兼容，不再下发；城堡目标使用 `AttackMove` |

## HUD

顶部显示：

- 双方金币与单位数；
- 当前战略决策名；
- 选中单位数量或主单位详情；
- 当前命令、巡逻点进度、星级与经验。

底部显示：

- 招募按钮与快捷键；
- 托管开关；
- 小地图；
- 当前操作提示。

## RL 模式

启动参数：

```bash
test_game_war.exe --war-env <port>
```

当前协议版本为 `9`。策略动作通过 `round_policy` 的 `actions` 数组下发。

命令分两类：

- 城堡级动作：`recruit`
- 单位级动作：`move` / `attack_move` / `attack_unit` / `follow` / `gather` / `patrol` / `hold` / `guard` / `attack_castle`

所有单位级动作必须显式指定执行单位：

```json
{"type": "attack_move", "unit": 7, "cell": [10, 8]}
```

批量下达：

```json
{"type": "move", "units": [3, 7, 12], "cell": [10, 8]}
```

字段约定：

| `type` | 必填字段 | 说明 |
|---|---|---|
| `recruit` | `kind` | 城堡招募，城堡级动作 |
| `move` | `unit` 或 `units`、`cell` | 普通移动 |
| `attack_move` | `unit` 或 `units`、`cell` | 攻击移动 |
| `attack_unit` | `unit` 或 `units`、`target` | 攻击指定敌方单位 |
| `follow` | `unit` 或 `units`、`target` | 跟随指定友方单位 |
| `gather` | `unit` 或 `units`、`cell` | 采集指定矿 |
| `patrol` | `unit` 或 `units`、`points` | 沿巡逻点循环 |
| `hold` | `unit` 或 `units` | 原地不动 |
| `guard` | `unit` 或 `units` | 待机 |
| `attack_castle` | `unit` 或 `units`、`castle` | 兼容旧动作名，实际下发 AttackMove 到城堡格 |

已删除 `select` / `select_none`。RL 不再依赖 GUI 当前选择，`M/A/H/P` 这些命令也不会作用于“当前选择”；每个命令必须通过 `unit` 或 `units` 指定目标单位。状态里不再返回 `legal.selectable`，但 `units` 数组仍包含全部单位 id 与当前 `order`、`chase_id`、`follow_id`、`gather_mine`、`command_path` 等字段。
