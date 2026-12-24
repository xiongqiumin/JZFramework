# agent_cli server 聊天域升级 IM(单聊 / 群聊 / 好友)分析

> 分析对象:`binary/agent_cli/server/JZAgentChatService.cpp`(5126 行)及其落盘层
> `JZAgentChatStore.{h,cpp}`、宿主 `JZAgentHttpServer.{h,cpp}`、前端 `webui/chat.js` +
> `webui/views/chat.frag.html`。结论基于当前代码(commit bf2f6f56),不含未落地的设想。
> 顺序:先回答"这个文件是什么",再给"要变成 IM 必须动哪几处",最后是**动手前必须拍板的决策**。

---

## 0. 结论摘要

1. **现状其实已经是一个"群聊 IM"了,不是"给 bot 发消息的壳"**:账号体系(注册/邀请/角色/设备单会话)、
   空间-群两级结构、消息 seq 增量、未读游标、@提及、人/bot 混排成员、在线态、SSE 全量下行——
   IM 需要的"会话、消息、成员、未读、在线"五件套都在。缺的只有两样:
   **① 会话(conversation)不再是"群"的同义词;② 人与人之间的关系(好友)。**
2. **最大的挡路石是"一个群 = 一个协作空间(space)"这个硬假设**。权限(`isSpaceMember`)与广播
   (`chatBroadcast(spaceId, ...)`)都以 **space** 为键,而消息/未读/上下文都以 **channelId** 为键。
   单聊没有 space,于是这两层必须**下沉到会话维度**,否则单聊要么无权限模型、要么泄密。
3. **有两处默认行为在加单聊后会直接变成安全事故**,必须同时改:
   - `chatBroadcast()` 里 `ps.role == "admin" || "superadmin"` **无条件收所有聊天帧** ⇒ 管理员会收到别人的私聊消息正文;
   - `chatCanSeeChannel()` 里 `s.isAdmin()` 直接 `return true` ⇒ 管理员能读任何会话;`onApiMessageDelete` 管理员可删任何人的消息。
   群聊这是特性(后台管理要看),**私聊必须例外**。
4. **消息存储"一会话一表"(`msg_<channelId>`)对群够用,对 IM 是隐患**:会话数从"几十个群"变成
   "用户数² 量级"。这是本次唯一真正不可逆的存储决策,建议在写代码之前定。
5. 前端 `chat.js`(1605 行)是单视图、以"群"为中心的,IM 化需要**新增会话列表语义(联系人/好友/单聊)**,不是加几个字段。

---

## 1. 这个文件现在是什么

**它不是独立类**,而是 `JZAgentHttpServer` 的**成员实现**(第 2 行注释就说清了原因:这些接口天然要碰
`submitTask` / 在线 agent / 页面常连 SSE,拆出去就得来回转发回调)。所以"改 IM"不会是"改一个文件",
而是改这个文件 + `JZAgentHttpServer.{h,cpp}` + `JZAgentChatStore.{h,cpp}` + `webui/`。

文件内职责分区(按行号):

| 行段 | 内容 |
| --- | --- |
| 1–220 | 头注释(鉴权模型)、JSON 小工具(`jsonQuoteUtf8` / `parseJson`)、**群聊历史格式化** `formatChatHistory` |
| 221–453 | 与主 cpp 各自一份的内部 helper(`respondJson` / `makeSseFrame` / `sseChunk`),`chatCtxParseEpoch`,JSON 投影(`userJson`/`spaceJson`/`channelJson`/`messageJson`) |
| 454–584 | bot 视角(`botWorkspaceOf` / `findBot` / `botPackagesFor` / `allBotsJson`) |
| 585–977 | 登录 / 退出 / me / 改密 / 邀请 / 注册 |
| 978–1112 | 后台:用户 |
| 1113–1293 | 后台:协作空间(建空间自动带一个"总群") |
| 1294–1447 | 后台:bot 定义 CRUD |
| 1448–1796 | 后台:CLI 注册表 / 计费统计 |
| 1797–1944 | 后台:群聊上下文(查看/重置/压缩) |
| **1945–2660** | **群聊核心**:成员缓存、上下文代、可见/可发言判定、广播、`/api/channels` CRUD、`/api/messages` 读写、删消息 |
| **2661–2870** | bot/人的在线态(`chatBotStateOf` / `chatPushUserStates` / `flushUserOfflineStates`) |
| 2871–3210 | 成员快照、健康态恢复、**打断统一入口** `chatInterruptBot`、`chatGroupPreamble` |
| **3234–3470** | **@bot 派活** `chatDispatchMentions`(含插队/接着说/新建三分支) |
| 3471–3746 | 任务事件回流、`chatFinishRun` 落库回帖、控制台接着说镜像 |
| 3747–4290 | bot 互派(sub-agent)、子任务回执唤醒、插队未命中的补偿 |
| 4291–4603 | 体验页 `/site/*`、群文件下载 `/space/*` |
| 4604–5126 | 定时任务(群 × bot)、上下文管理 |

对 IM 而言,**只有 1945–3746 这一段需要结构性改造**;其余是复用或改文案。

---

## 2. 数据模型现状(chat.db)

来自 `JZAgentChatStore.cpp::open()` 的 `kChatDbSchema`(16–140 行):

```
users(id, name UNIQUE, password_salt/hash, role[superadmin|admin|member|bot], status, settings_json)
bots(user_id=users.id PK, agent_id, name, description, dir, model, tools_json, memory_override, enabled, phase)
spaces(id, name, owner_id, created_at)                 ← "协作空间"
space_members(space_id, kind[user|bot], user_id, added_at)   ← 唯一的成员表, 键是 space
channels(id, space_id, name, description, kind[default|topic], created_at)  ← "群"
msg_<channelId>(id, seq UNIQUE, user_kind, user_id, user_name, text, task_id, ctx_id,
                mentions, links, images, created_at, deleted, status)     ← 一会话一表
channel_meta(channel_id, user_id)      ← (频道×bot) 任务链状态: epoch/taskId/ctxId/last_msg_seq
channel_reads(channel_id, user_id)     ← 人的未读游标
channel_epochs(channel_id, user_id, epoch)  ← 历代上下文
schedules(channel_id, user_id=bot, spec_json, next_run_ms, ...)
invites / sessions
```

三个可直接复用的结论:

- **`channel_reads` / `channel_meta` / `channel_epochs` 的键已经是 `(channel_id, user_id)`**——不区分群聊/单聊,
  单聊开箱即用。
- **`channels.kind` 存在但语义空转**(只写过 `"default"` / `"topic"`,读只用于 `channelJson` 透传),
  可以直接征用它做**会话类型** `group` / `dm`,不必加列、不必迁移。
- **store 明说不做列迁移**("老库缺列就删库重建"——`ensureMessageTable` 上方注释、`open()` 的
  `CREATE TABLE IF NOT EXISTS`),所以表结构可以放心改,代价是开发期要重建 chat.db。

---

## 3. 三个挡路的硬假设

### A. 权限是 space 维度,消息是 channel 维度

```cpp
bool chatCanSeeChannel(s, channelId, spaceId) {      // 2152
    spaceId = chatSpaceOfChannel(channelId);         // 2144: channel → space
    if (s.isAdmin()) return true;                    // ← 私聊必须例外
    return m_chat->isSpaceMember(spaceId, s.userId);
}
bool chatCanSpeakChannel(...)                         // 2163: 可见 + 是 space 成员
```

关键词命中数(三文件合计):`spaceId` 126、`chatSpaceOfChannel` 12、`spaceMembers` 10、`isSpaceMember` 5、
`listSpaces` 7、`spacesOfUser` 5、`chatCanSeeChannel` 9。

更麻烦的是**"spaceId 为空 = 会话不存在"成了通用早退条件**,一个单聊会话如果没有 space,下面这些
地方会把它当"群已删除"直接返回: `chatInterruptBot`(3036)、`chatFinishRun`(3553)、
`chatMirrorConsoleTurn`(3681)、`onCliBotCallReq`(3840)、`chatWakeParent`(4105)、
`onSpaceFile`(4445)…共 12 处。

### B. 广播按"空间成员表"过滤,且管理员无条件全收

```cpp
void chatBroadcast(spaceId, event, v) {               // 2173
    auto it = m_spaceUsers.find(spaceId);             // ← 进程内缓存, 按 space 失效
    for (const PageStream &ps : m_pageStreams) {
        if (ps.role == "admin" || ps.role == "superadmin") { write(); continue; }   // ⚠ 全收
        if (在 it->second 里) write();
    }
}
```

`m_pageStreams` 是**所有在线页面的常连**(聊天页 / 控制台 / 手机页共用 `/api/events`),所以
"过滤"这件事只在这一处做。IM 化这里必须变成**按会话的参与者列表**过滤,并且:
- 私聊会话**对 admin 不可见**(否则管理者能读到别人私聊正文);
- 会话参与者从"space 成员"变成"会话成员"。

### C. "一个群 = 一个空间"还是侧栏和文件空间的前提

- `onApiChannels` GET(2212):`spacesOfUser → listChannels(space)` 两层嵌套,**侧栏渲染就是这两层摊平**;
- 群文件根 = `<dataDir>/spaces/<channelId>/`(`chatSpaceRoot` 3638),`/space/<channelId>/...` 下载;
- 定时任务、bot 互派、`group_info` 都以 channelId 为键,内部再 `chatSpaceOfChannel` 取成员。

**单聊没有空间** ⇒ 侧栏模型、文件空间根、成员查询三处都要另给一条路。

---

## 4. 目标模型:把"会话"从"群"里抽出来

建议**不新建平级的第二套结构**,而是让 `channels` 表承担"会话"角色,只补一个类型与一张成员表:

```
channels            → 会话(conversation)。kind: 'group' | 'dm'   ← 征用现有 kind 列
channel_members     → 会话成员(channel_id, user_id, role[owner|member], joined_at, ...)  ← 新增
                      · group: 由 space_members 迁移/同步而来
                      · dm:    固定 2 行(含 bot 用户)
friendships         → 好友关系(user_id, friend_id, status[active|blocked|pending], created_at)
                      (双向两行 or 单行 + canonical pair; 见 §7 决策 D)
```

关键代码层改动:把两个"以 space 为键"的判定换成"以会话为键"的判定,并**保留 space 只做文件/管理域**。

```cpp
// 新增(语义唯一真源, 全部旧调用点收敛到这里)
std::string chatKindOfChannel(channelId);                       // "group" | "dm"
bool chatCanSeeChannel(s, channelId, spaceId);                  // dm: 我是参与者; group: 我是 space 成员(admin 仅 group 可越权)
bool chatCanSpeakChannel(s, channelId, spaceId);                // dm: 我是参与者且会话未被拉黑/屏蔽
void chatBroadcastChannel(channelId, event, v);                 // 按 channel_members 路由; admin 只在 group 会话里放行
std::vector<std::string> chatParticipants(channelId);           // 替代 spaceMembers(spaceId) 的广播/成员快照
```

**单聊会话 id 必须可确定性派生**,否则并发建会话会产生重复:

```
dmId = "dm-" + min(uidA,uidB) + "-" + max(uidA,uidB)  // users.id 只含 [A-Za-z0-9_-] → msgTable 白名单通过
```

`msgTable()`(968)只允许 `[A-Za-z0-9_-]`,当前 id 形如 `ch<ms>-<n>`/`u<ms>-<n>`/`b<ms>-<n>`,这个方案兼容。

---

## 5. 逐处改造清单(按文件/函数,带行号)

### 5.1 `JZAgentChatStore.{h,cpp}`(落盘层)

| 点 | 现状 | 要做的 |
| --- | --- | --- |
| 表结构 `kChatDbSchema`(16–140) | 无会话成员表、无好友表 | 加 `channel_members`、`friendships`(或 `friend_requests`) |
| `channels.kind` | 只写不用 | 语义定为 `group`/`dm`;`createChannel` 增类型参数 |
| `spaceMembers/isSpaceMember`(794–841) | 唯一成员查询 | 新增 `addChannelMember/removeChannelMember/channelMembers/isChannelMember`;`spaceMembers` 保留给文件/管理域 |
| `createChannel`(851) | 无幂等 | 加 `getOrCreateDmChannel(uidA,uidB)`(幂等,可确定性 id) |
| `listChannels(spaceId)`(908) | 只按 space 列 | 加 `listChannelsOfUser(userId)`(DM + 群,一次 SQL 出全会话,供 IM 侧栏) |
| `deleteChannel`(933) | 删 msg 表+游标+状态+schedules | DM 也要能"删会话"(至少清 `channel_reads`);注意别删掉对方的历史 |
| 消息表(1017 `addMessage`) | `MAX(seq)+1` 无事务锁 | 见 §7 决策 A(一表 vs 单表) |
| 容量 | 每表 3 个索引 | 会话数爆炸后 DDL/索引数线性增长 |

### 5.2 `JZAgentChatService.cpp`(业务)

| 函数(行) | 改动 |
| --- | --- |
| `chatSpaceOfChannel`(2144) | 加 `chatKindOfChannel`;并让"spaceId 为空"不再等于"会话不存在" |
| `chatCanSeeChannel` / `chatCanSpeakChannel`(2152/2163) | 按 kind 分派;**admin 越权仅限 group** |
| `chatBroadcast`(2173) | 成员缓存键从 space 换 channel;admin 放行要**带 kind 条件** |
| `chatTyping`(2201) | 同上(typing 现在是 space 维度) |
| `onApiChannels` GET(2212) | 返回 `conversations`(平铺,含 kind、对端信息、未读),兼容保留 `spaces` 一层 |
| `onApiChannels` POST(2262) | 现在**只有 admin 能建群**(`只有管理员能创建新群聊`),而且`建群自动建 space`;IM 里"拉群"应下放开给普通用户 + 再分角色(群主/管理员) |
| `onApiChannelUpdate`(2359) | 现在只 admin 能改;应改成"群主/群管理" |
| `onApiChannelDelete`(2411) | 同上;DM 不能"解散",只能"删会话" |
| `onApiMessages`(2494) | GET 的 `chatCanSeeChannel` 已覆盖;POST 里 `str_trimmed(text).empty()` 只拦空**无长度上限** ⇒ 补单条上限(IM 必须有) |
| `onApiMessageDelete`(2609) | admin 可删任何人消息 → 私聊收紧为本人可删 |
| `chatBotStateOf`(2666) | 内部 `listChannels(spaceId)` 遍历求 "本群失败态" → 单聊场景要按 channel 判 |
| `chatPushBotStates` / `chatPushUserStates`(2745/2798) | 目前按 space 整体推全量;**IM 需要按会话推、或改成增量** |
| `chatPushUserStateToSpaces`(2823) | 用 `spacesOfUser`;改 `listChannelsOfUser` |
| `chatDispatchMentions`(3234) | **群聊的派活是 @ 触发的;单聊要隐式触发**(见 §7 决策 B) |
| `chatFinishRun`(3528) | 回帖落库/广播已按 channel;`chatSpaceOfChannel` 早退要放宽 |
| `chatContextualPrompt`(3702) | 文案与去重标记写死了"在群里 @ 了你" → 单聊要另一套措辞 |
| `chatGroupPreamble`(3208) | 文案全篇"你在群 channelId=… 里干活"/群名群简介 → 单聊要另一版(且这串文本参与**上下文指纹**,改字就会让在聊的会话失配,见 3201 注释) |
| `onCliBotCallReq`(3753)/`chatWakeParent`(4066) | "同群 bot 互派"依赖 space 成员;单聊里应禁,或限定为"会话内 bot" |
| `onSpaceFile`(4445)/`onApiSpaceFiles`(3674)/`/site/*`(4296) | 文件空间根 `<dataDir>/spaces/<channelId>` 天然可复用,**键保持 channelId 即可**(单聊也有自己的产物目录);权限判定换成 `chatCanSeeChannel` |
| bot 互派/定时任务(4604+) | 定时任务(`schedules.channel_id`)对单聊同样合理(比如"每天给我总结"),校验里 `spaceMembers` 的成员检查要改成会话成员 |

### 5.3 `JZAgentHttpServer.{h,cpp}`

| 点 | 改动 |
| --- | --- |
| `isMemberApi(path)`(4945) | 放行的都是群聊接口;新接口(`/api/conversations`、`/api/friends*`)要加进白名单 |
| `buildGroupInfo`(1910) | 输出 `channelName/description/members/messages/fileSpace`;单聊要能把"会话里另一个人"表示成成员,并把 `group_info` 文案里的"群"淡化 |
| SSE `/api/events`(2751 `openPageStream`) | 现在只有一条流推所有(聊天/任务/agent);**IM 需要按会话路由**,且未读/在线/typing 都会变成更高频的下行 |
| `chatAgentInChannel`(1886) | 是按 space 成员找 bot;单聊会话里要能判定 |
| 在线态 `onlineUserIds`(2783) | 是全站集合,没问题;**但推送是 space 切片**,好友在线需要全局一份(建议 `/api/friends` 带 `online`,或推 `friends_state`) |
| 路由表(5207+) | 新增会话/好友/用户搜索接口 |

### 5.4 前端 `webui/`

| 文件 | 改动 |
| --- | --- |
| `chat.js`(1605 行) | `S.spaces → S.channels` 摊平改成**会话列表**(群 + 单聊混排,单聊用头像+名字而不是 `#`);`renderSide`(122)、`selectChannel`(820)、`loadChannels`(870)、`openStream`(1186)全部以"群"为单位;成员面板对单聊无意义;`collectMentions`(976)/`@` 弹窗单聊不需要 |
| `chat.frag.html`(97 行) | 左栏需要"会话 / 联系人(好友)"两个分区或两个 tab |
| `chat.css`(425 行) | 会话项样式要支持"头像 + 对端名 + 最后一条消息摘要 + 未读" |
| `manage.js`(1307 行) | 管理台空间/成员/群设置界面在 IM 下仍然要(但成员管理要落到 channel 级) |
| `spa.js` | 若要独立 `/contacts` 视图,要在路由表加一条 |

---

## 6. 现状里对 IM 特别重要的三点缺口(非"群聊"概念问题)

1. **单会话模型**:`createSession` 里第一句就是 `deleteSessionsOfUser(userId)` —— **同一账号只能有一个有效会话**,
   新登录把旧设备顶下线(还配了 SSE `session_revoked` 踢线逻辑,2812)。IM 场景用户手机+电脑同时在线是刚需,
   这一条要么改多设备会话(加 `device_id`,sessions 不再唯一),要么明确"IM 只支持单端"。
2. **没有用户目录**:普通用户可访问的接口里(`isMemberApi` 白名单)没有任何"查别人"的能力——
   `listUsers` 只在 `/api/admin/users` 且过滤掉 bot。**加好友、搜人、发起单聊都需要一个用户搜索接口**,
   同时要防枚举/限流(现有限流只用在登录失败 `noteLoginFail`)。
3. **消息无幂等**:`chat.js` 发送时带 `clientId: String(Date.now())`(1047),但**服务端完全没用它**。
   弱网重发/IM 的"发送中→已发送"需要服务端按 `clientId` 去重(`msg_<ch>` 加一列 + 唯一索引)。

---

## 7. 动手前必须拍板的决策

| # | 决策 | 选项与影响 |
| --- | --- | --- |
| **A** | **消息存储:一会话一表 vs 单表** | 现在 `msg_<channelId>` 对几十个群很干净;IM 后会话数 ~ `用户数²`。实测方向:`messages(conv_id, seq)` 复合主键 + `(conv_id, seq)` 索引,`PRIMARY KEY(conv_id,seq)`。**这是唯一不可逆的决定**,建议先定。折中:保留一表,但 dm 走单表 `msg_dm`,群仍一表。 |
| **B** | **单聊是"人↔人"还是"人↔bot"** | 群聊派活由 `@bot` 触发;单聊若也要求 @ 才能触发就**不是 IM**。若隐式触发:每句话 = 一次任务 = 一次计费/配额(`chatMemberDailyQuota` 默认 20 次/天),必须配套节流(合并连发、静默窗口、只对人- bot 单聊开启)。**这条决定工作量差 3 倍。** |
| **C** | **单聊是否也能拉 bot 进来** | 现有 bot 是 `users` 一行,天然能当会话成员;但"人-人-bot 三方会话"会让 B 的隐式触发语义更乱。建议:**纯单聊 = 2 人**(人-人 或 人-bot),3 人以上一律转群聊。 |
| **D** | **好友关系的对称性与申请流** | (a) 单向关注型(关注即能私聊,不需同意)——最简单;(b) 双向申请-同意(标准 IM);(c) 无好友也能私聊(靠用户搜索直连)。建议 (b) + "同一 space 内的成员自动互为好友/可直接私聊"的旁挂规则(复用现有多人协作场景)。 |
| **E** | **管理员在私聊里的定位** | 现状 admin 能读所有群、收所有聊天帧。IM 必须**明确写死"管理员不能读私聊"**(或保留但需要审计开关+告知)。安全第一,建议硬禁。 |
| **F** | **多设备 vs 单会话** | 见 §6.1。改多设备会牵动 sessions 表、SSE 踢线、`kickStalePageStreams`、改密踢线范围。 |

---

## 8. 分阶段建议(每阶段可独立验收)

- **P0 抽象下沉(不改 UI,行为等价)**
  加 `chatKindOfChannel` / `chatParticipants`;`chatBroadcast` 与可见性判定改成"按会话"实现,
  space 只作为 group 类型的实现细节;`admin 越权` 加 kind 条件。**做完跑一遍现有群聊全流程 = 回归通过。**
- **P1 好友关系 + 用户搜索**
  `friendships` 表 + `/api/friends`(list/add/accept/remove/block)+ `/api/users/search`(限流/防枚举);
  在线态给好友列表带 `online`。
- **P2 会话模型:单聊**
  `channel_members` + `getOrCreateDmChannel`;`/api/channels` 返回平铺会话(兼容 `spaces` 字段一个版本);
  `onApiMessages` 支持 dm channelId;私聊收紧 admin 权限;消息长度上限 + `clientId` 幂等。
  这一步**单聊只支持人↔人**(不触发任务),风险最小。
- **P3 单聊触发 bot(依赖决策 B)**
  `chatDispatchMentions` 加一条"dm 且对端是 bot ⇒ 隐式派活"的路径 + 配额节流;
  `chatGroupPreamble`/`chatContextualPrompt` 的单聊措辞(⚠ 会改上下文指纹,需配套 epoch 升级策略)。
- **P4 前端 IM 化**
  会话列表(群/单聊混排)、联系人分区、未读聚合、typing、已读回执(现有 `channel_reads` 可直接支撑)。
  可考虑把 chat.js 拆成 `chat-*.js`(现在单文件 1605 行,IM 之后会破 2500 行)。

粗估(不含决策 B 的连带改造):P0 ≈ 1 天,P1 ≈ 1~1.5 天,P2 ≈ 2~3 天,P3 ≈ 2 天,P4 ≈ 3 天。

---

## 9. 风险 / 坑清单

1. **管理员泄私聊**:`chatBroadcast`(2173 无条件推 admin)、`chatCanSeeChannel`(2152 `isAdmin()` 直通)、
   `onApiMessageDelete`(2609)。三处都改之前,**不要上线任何单聊**。
2. **`chatSpaceOfChannel` 为空被当"会话不存在"**:12 处早退,漏改其中一处 = 某条链路对单聊静默失效
   (典型:`chatInterruptBot` 停不了单聊里的 bot;`chatFinishRun` 回帖丢失)。
3. **`m_spaceUsers` 进程内缓存**按 spaceId 失效(`chatInvalidateMembers`);换 channel 键后
   必须在"加/删会话成员"时同步失效,否则新成员收不到消息、被踢的还继续收。
4. **`m_chatRuns` 是按 taskId 的全局表**,`chatBotStateOf` 里 `listChannels(spaceId)` 用来挑"本群那轮"——
   单聊会话不在任何 space 的 channels 里时,"停止执行"会挑错任务。
5. **并发写消息表**:`MAX(seq)+1` 无锁(1017 prompt 前的 SELECT)。现在是单线程事件循环所以安全,
   但要明确"任何写消息的路径都在主线程",否则 seq UNIQUE 冲突会直接丢消息。
6. **上下文指纹**:`chatGroupPreamble` 那串文本进 system prompt,参与 `contextHash`;改文案会让
   在聊会话下一轮判"指纹不一致"而失败(3201 注释已经踩过)。单聊文案要配 epoch 升级。
7. **未读/在线推送放大**:现在"推全量成员表"(`chatPushUserStates` 每次上线/离线推整个 space 的成员表),
   IM 之后一个用户有几百好友、几十会话,这会变成 O(成员数 × 在线数) 的无用下行。
8. **文件空间根 `<dataDir>/spaces/<channelId>`**:键仍是 channelId,但目录名 `spaces` 与"空间"概念
   已经名不副实;别顺手改名(有存量文件 + cli 侧 `file_sync` 的 `kCliPublicSpace` 口径要对齐)。

---

## 10. 需要你确认的三个问题(决定后续所有工作量)

1. **单聊要不要能跟 bot 聊**(决策 B)?如果要,是"每句话都触发"还是"只有显式 /ask 或前缀触发"?
2. **好友/私聊要不要支持多设备**(决策 F)?现在服务端是**单会话**,手机登录会把电脑顶下线。
3. **消息存储**要不要趁这次一并从"一会话一表"改成单表(决策 A)?不改也能做,但会话上万后会明显变慢。
