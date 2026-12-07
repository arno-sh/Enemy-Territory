# ET 客户端预测时序详解

> 基于 Wolfenstein: Enemy Territory GPL 源码整理（id Tech 3 系）。
> 只回答一个问题：**屏幕上"自己"这个角色，从你按键到它出现在画面里，中间到底发生了什么。**
>
> 本文是 [ET玩家数据同步模型.md](ET玩家数据同步模型.md) 的展开：那篇讲"三条通道 + 五类载荷"的全局结构，这篇只把"自己这一路"拆到时序级别。
> 文中所有结论都对应到具体代码行，末尾附面试口语版。

---

## 目录

0. [术语表](#0-术语表)
1. [先把问题钉住：三个"现在"](#1-先把问题钉住三个现在)
2. [客户端一帧的流水线](#2-客户端一帧的流水线)
3. [一次按键的完整时间轴](#3-一次按键的完整时间轴)
4. [起跑线：重放的输入，不是当前的位置](#4-起跑线重放的输入不是当前的位置)
5. [ps.commandTime：状态的时间坐标](#5-pscommandtime状态的时间坐标)
6. [重放的步长：用时间当 tick](#6-重放的步长用时间当-tick)
7. [纠偏的四档处理](#7-纠偏的四档处理)
8. [它推的是一个人，不是整个世界](#8-它推的是一个人不是整个世界)
9. [为什么服务器不把 cmd 重采样成 20Hz](#9-为什么服务器不把-cmd-重采样成-20hz)
10. [常数速查](#10-常数速查)
11. [代码入口](#11-代码入口)
12. [五个坑](#12-五个坑)
13. [面试口语版](#13-面试口语版)

---

## 0. 术语表

| 词 | 含义 |
|---|---|
| `usercmd_t` | 一条输入采样：这一帧按了什么、朝哪看，带一个 `serverTime` 时间戳 |
| `ps` / `playerState_t` | 玩家状态：位置、速度、视角、武器、计时器……服务器的权威版本 |
| `ps.commandTime` | 这份状态"已经算到"哪个服务器毫秒（水位线） |
| 快照 | 服务器定期下发的状态包：自己的 `ps` + 可见实体的 `entityState` |
| 水位 | 一个时间戳，表示"到这里为止都已结算" |
| 重放 | 从快照的 `ps` 出发，把之后未结算的 cmd 逐条重新跑 `Pmove` |
| 补算区间 | `[ps.commandTime, cg.time]` 这一段，要从头重算的路；长度是时间（ms），条数是派生量 |
| 纠偏 | 重放结果与上一帧预测不一致时，把差值衰减着加回相机 |

---

## 1. 先把问题钉住：三个"现在"

网络有延迟，但玩家按了键必须**立刻**看到反馈，同时服务器必须是**唯一权威**。这两件事不可能同时靠"等服务器"解决，于是拆成两条路：

| 通道 | 方向 | 内容 | 时机 |
|---|---|---|---|
| `usercmd_t` | C→S | 你这一帧按了什么、朝哪看 | 每客户端帧，一包最多 32 条并带重复 |
| 快照 | S→C | 自己的 `ps` + 可见实体的 `entityState` | `sv_fps=20`（50ms），再按 `rate` 限流 |

由此产生三个"现在"：

| 你看到的 | 它对应的时间 |
|---|---|
| **屏幕上的自己** | 现在（输入 0 延迟） |
| **服务器上的自己** | 约半个 ping 之前 |
| **屏幕上的别人** | 半个 ping + 1~2 帧快照插值 |

一句话：

> **看到的自己 = 客户端拿 `usercmd` 本地 `Pmove` 预测出来的，服务器数据只用来纠偏。**

但"纠偏"这个词容易误导，准确的说法是"**换起跑线 + 重放**"，下面逐层拆。

---

## 2. 客户端一帧的流水线

主循环（[cl_main.c](src/client/cl_main.c#L2715-L2725)）：

```
CL_SendCmd()        ← 造 cmd、发 cmd
CL_SetCGameTime()   ← 算出这一帧的 cl.serverTime
SCR_UpdateScreen()  ← 进 cgame，出画面
```

cgame 内部（[cg_view.c](src/cgame/cg_view.c#L1752-L1856)）：

```
CG_DrawActiveFrame(serverTime)
 ├─ cg.time = serverTime                       // 这一帧的渲染时刻
 ├─ CG_ProcessSnapshots()                      // 定住 cg.snap / cg.nextSnap
 ├─ CG_PredictPlayerState()                    // ★ 重放，产出 cg.predictedPlayerState
 └─ CG_CalcViewValues()                        // 相机 = predictedPlayerState + 误差偏移
```

**预测永远发生在出画面之前**，所以同一帧里不存在"没预测的自己"。

### 2.1 造 cmd

```
CL_CreateNewCommands()
 ├─ cl.cmdNumber++                             // 单调递增
 ├─ cl.cmds[cl.cmdNumber & 63] = CL_CreateCmd()
 └─ cmd.serverTime = cl.serverTime              // ★ 盖时间戳（cl_input.c:647）
```

`cl.serverTime` 本身是推出来的（[cl_cgame.c](src/client/cl_cgame.c#L1407)）：

```c
cl.serverTime = cls.realtime + cl.serverTimeDelta - cl_timeNudge;
```

`cl.serverTimeDelta` 每收到快照修一次（[CL_AdjustTimeDelta](src/client/cl_cgame.c#L1248-L1303)）：

- 偏差 > 500ms → 直接重置；
- 偏差 > 100ms → 折半快速收敛；
- 否则每次 ±1~2ms 慢漂（上帧发生外推就回退 2ms）。

目标只有一个：**让渲染时间略早于最新快照**，从而永远有两帧可插值。

### 2.2 发 cmd

`CL_WritePacket`（[cl_input.c](src/client/cl_input.c#L830-L943)）：

- `count = cl.cmdNumber - outPackets[oldPacketNum].p_cmdNumber`，最多 32 条；
- `cl_packetdup`（默认 1）决定往回多带几个包，抗丢包；
- 每条 `MSG_WriteDeltaUsercmdKey`，带 XOR 密钥防伪；
- 记 `outPackets[].p_serverTime`，后面算 ping 用。

服务器按 `serverTime <= lastUsercmd.serverTime` 去重（[sv_client.c](src/server/sv_client.c#L1693)），所以重复发送不会导致重复移动。

---

## 3. 一次按键的完整时间轴

设单程延迟 L = 50ms，RTT = 100ms。

```
t=0     你按下 D
        ├─ 本帧造 cmd：{serverTime = 你估计的服务器时间, rightmove = +}
        ├─ 立刻本地 Pmove 16ms   → 画面里的你开始右移      ← 输入延迟 = 0
        └─ 同帧塞进包发走（还捎带前几条重复的）

t=50    服务器收到
        ├─ msec = ucmd->serverTime - ps.commandTime（夹到 1~200ms）
        ├─ 跑同一份 Pmove → ps.commandTime = 这条 cmd 的时间戳
        └─ ★ 到这一步，服务器才"承认"你动了

t=50~100  服务器攒到下一个 sv_fps 帧（20Hz）
        └─ 快照打包：自己的 ps + 可见实体

t=100   你收到快照
        ├─ 不是"把坐标改成服务器的"
        ├─ 而是：ps 当新起点 → 把起点之后、至今的所有 cmd 重放一遍
        └─ 若与上一帧同一时刻的结果不符 → 差额记账 → 100ms 摊平
```

### 3.1 补算区间为什么约等于一个 RTT

> **术语**：本文说的"区间"，指 `[ps.commandTime, cg.time]` 这一段。业界常叫它**重放窗口 / replay window**，但这个"窗口"和"视口""拥塞窗口""插值窗口""环形缓冲容量"全都不是一回事，所以本文统一叫**补算区间**。
>
> 它是**一段时间长度**（毫秒），不是"多少条 cmd"。条数是它的派生物：`长度 ÷ 帧间隔`。

```
设快照生成于服务器时间 S，单程 L，你收到时本机实时 = S + L
你的 cg.time ≈ S - ε                                   （时钟对齐的结果）
快照里的 ps.commandTime = S - 2L
   因为盖戳时你的时钟已经落后 L，信还要再走 L 才到服务器
所以补算区间 = cg.time - ps.commandTime ≈ 2L = RTT
```

这段区间的四个量，别混：

| 量 | 值（L=50 时） | 谁决定 | 什么时候动 |
|---|---|---|---|
| 左端 | `ps.commandTime` = 850 | 快照里的确认水位 | **只有新快照到达时才跳** |
| 右端 | `cg.time` = 950 | 这一帧的渲染时刻 | **每帧都往前走** |
| 长度 | ≈ 100ms ≈ RTT | 两端之差 | 两端不同步时伸缩 |
| 条数 | ≈ 6 条 | 长度 ÷ 帧间隔（60fps → 16.7ms） | 随长度和帧率变 |

左端只在快照到达时跳、右端每帧都走——这一条就解释了所有异常情况：丢包时左端不动、右端照走，区间被拉长，条数变多，于是进入外推。

100ms ping、60fps 时，补算区间里大约有 **6 条 cmd**，也就是每帧重跑 6 次 `Pmove`。只算自己一个人，开销可忽略。

### 3.2 三个"差多少"

| 比较 | 差值 | 含义 |
|---|---|---|
| 快照水位 → 你的屏幕（`cg.time`） | `2L` = RTT | 这就是补算区间 |
| 快照水位 → 服务器此刻 | `L` | 快照本身是半个 ping 前的照片 |
| 服务器此刻 → 你的屏幕 | `L` | **服务器眼里的你，落后你的屏幕半个 ping** |

最后一行是很多体感的来源：你屏幕上已经贴到墙角了，服务器眼里你可能还差半个 ping——所以"探头先手"真实存在。

> 以上是理想模型。实际会被 `cl_timeNudge`（±30ms）、时钟漂移、`rate` 限流、帧对齐进一步扰动。

---

## 4. 起跑线：重放的输入，不是当前的位置

这是整套机制最反直觉的一点，也是最容易问错的一点。

> **你永远不在起跑线上。** 起跑线是重放的**输入**，不是重放的**输出**；画面上只画最后一步。

### 4.1 坐标上的样子

假设一个补算区间里你按了 60 条 cmd，每条右移 5 单位：

```
起跑线 x = 100                 ← 快照里的 ps.origin
  ├─ 重放 cmd#1  → x = 105
  ├─ 重放 cmd#2  → x = 110
  ├─ ...
  ├─ 重放 cmd#60 → x = 400     ← 这一帧唯一的输出，画到屏幕上
  └─ （中间 59 个位置：只存在于寄存器里，从没上过屏）
```

你"现在"在 x=400，起跑线在 x=100。**你确实不在那儿，你在一整个补算区间的终点。**

### 4.2 为什么非得从这么旧的地方开始

因为只有那个点是"**权威且已知**"的：

- "我现在在哪"是**你自己的猜测**，没有权威性；
- "我在 T 时刻在哪"是**服务器盖章的事实**。

从盖章的事实出发、把之后的输入原样重算，**误差不累积**；如果从"我现在的猜测"往前推，就等于用猜测修正猜测，误差会滚雪球。

> 要的是"一个可信的锚点"+"一段可复现的输入"。锚点是不是当前的位置，无所谓。

具体到代码（[cg_predict.c](src/cgame/cg_predict.c#L953-L987)）：

```c
cg.predictedPlayerState = cg.snap->ps;   // 起跑线
...
if ( cg_pmove.cmd.serverTime <= cg.predictedPlayerState.commandTime ) {
	continue;                             // 已经算过的，不能重算
}
Pmove( &cg_pmove );                       // 逐条重放
```

注意这里用的是 `cg.snap`（**较旧**的那帧快照），不是 `cg.nextSnap`。ET 的 rain 特意把 Q3 原来的 `nextSnap` 分支关掉了（[cg_predict.c](src/cgame/cg_predict.c#L944-L955)），理由是"会提前执行下一帧的事件，导致事件翻倍"。代价是起跑线又老了一帧，补算区间最多再 +50ms。

### 4.3 三种"不在起跑线上"

| 情况 | 你和起跑线的关系 | 引擎怎么办 | 你的感受 |
|---|---|---|---|
| **A. 正常** | 你在补算区间终点，隔着 RTT | 正常重放 | 无感 |
| **B. 起跑线"不是你"** | 位置对不上：挨枪击退、被推、电梯门、传送、脚本改了 `ps` | 差额进 `predictedError`，100ms 摊平；传送/载具清零硬切 | 被"缓一下"拉回，或该瞬移就瞬移 |
| **C. 起跑线太旧，追不上** | 补算区间比 64 条 cmd 还长 | 只能重放手里有的 64 条，追不到 `cg.time` | 操作变慢/发飘，甚至像冻住 |

A 是常态，B 是纠偏存在的理由，C 是容量上限。

C 的判断在 [cg_predict.c](src/cgame/cg_predict.c#L928-L935)：最老的一条 cmd 都比快照水位新，说明中间断档了，打印 `exceeded PACKET_BACKUP on commands`。

---

## 5. `ps.commandTime`：状态的时间坐标

### 5.1 定义

`playerState_t` 的**第一个字段**（[q_shared.h](src/game/q_shared.h#L1208)）：

```c
int commandTime;    // cmd->serverTime of last executed command
```

一句话：

> **这份状态"已经算到"哪个服务器毫秒。**

它是**时间戳**，不是时长。可以理解成账本上的"已记账到第 N 笔"。

### 5.2 谁写它

只有一处，`PmoveSingle`（[bg_pmove.c](src/game/bg_pmove.c#L5405-L5412)）：

```c
pml.msec = pmove->cmd.serverTime - pm->ps->commandTime;  // 该补多少毫秒
if ( pml.msec < 1 )        pml.msec = 1;
else if ( pml.msec > 200 ) pml.msec = 200;               // 防加速外挂
pm->ps->commandTime = pmove->cmd.serverTime;             // 结算到这条 cmd
```

注意：它**自己不会走**，是被 cmd 的时间戳顶上去的。即使站着不动，它也一直在前进，因为 cmd 每帧都在生成。

外层 `Pmove()` 还会把超过 50ms 的间隔切成小步（[bg_pmove.c](src/game/bg_pmove.c#L5665-L5692)），每一步都更新它，最后恰好等于这条 cmd 的时间戳。

### 5.3 谁读它

| 使用点 | 代码 | 用途 |
|---|---|---|
| 服务器执行 | `msec = ucmd->serverTime - ps.commandTime`〔[g_active.c](src/game/g_active.c#L968)〕 | 决定这条 cmd 补几毫秒 |
| 客户端预测 | `cmd.serverTime <= ps.commandTime` 就跳过〔[cg_predict.c](src/cgame/cg_predict.c#L980)〕 | 已算过的输入不能重算 |
| 客户端预测 | 重放起点水位 | 起跑线 |
| 快照 | `PSF(commandTime), 32`〔[msg.c](src/qcommon/msg.c#L1246)〕 | 随 ps 下发 |
| ping 计算 | `ps.commandTime >= outPackets[].p_serverTime`〔[cl_parse.c](src/client/cl_parse.c#L473)〕 | 找出哪一包送来了最后一条 cmd |
| 掉队检测 | 连最老的 cmd 都比它新 → "Connection Interrupted"〔[cg_draw.c](src/cgame/cg_draw.c#L897)〕 | 缓冲追不上 |

### 5.4 和近亲的区别

| 字段 | 在哪 | 含义 |
|---|---|---|
| `ps.commandTime` | playerState | **已执行到哪**（状态水位） |
| `ucmd->serverTime` | usercmd | 这条输入的时间戳（待结算） |
| `cl.serverTime` | 客户端 | 客户端认为"现在几点" |
| `cg.time` | cgame | 这一帧要渲染的时刻 |
| `cl->lastUsercmd.serverTime` | 服务器 | 最近**收到**哪条 cmd（去重用） |
| `level.time` | 服务器 | 服务器认为"现在几点" |
| `clientMarkers[].time` | 服务器 | anti-lag 的历史采样时刻 |

### 5.5 三个容易误解的细节

1. **它是客户端声称的时间**。`cmd.serverTime = cl.serverTime` 是客户端填的，服务器只做夹取（`level.time ± 200/1000`，[g_active.c](src/game/g_active.c#L958-L976)），`Pmove` 里再夹一次 1~200ms。伪造这个差值 = 伪造速度，防御就是这几道夹。
2. **它被复位过**。出生时是 `level.time - 100`，再用一条 `serverTime = level.time` 的假 cmd 跑一次，让角色落地并初始化动画（[g_client.c](src/game/g_client.c#L2203-L2205)）。
3. **它被放在结构体第 0 位**。因为它几乎每个快照都在变，delta 编码的 `lc`（最后一个变化字段下标）会一直停在 1，静止玩家不会因为它变胖（[msg.c](src/qcommon/msg.c#L1412-L1423)）。

---

## 6. 重放的步长：用时间当 tick

### 6.1 delta 不存，现算

每一步的时长**没有字段存**，是相邻两条 cmd 的时间戳相减：

```
cmd#n-1 (stamp 1000)      cmd#n (stamp 1016)        cmd#n+1 (stamp 1033)
        │                          │                          │
   ps.commandTime = 1000      msec = 1016-1000 = 16     msec = 1033-1016 = 17
```

因为上一条 `PmoveSingle` 刚把 `ps->commandTime` 写成那条 cmd 的时间戳，所以下一条只需要减一次。**状态里存的是水位，不是步长。**

好处：只要 cmd 序列在，步长永远能从时间戳链重新推出来——这是"可复现"的根基。

### 6.2 时间戳从哪来

```
① 客户端造 cmd 时盖戳   cmd.serverTime = cl.serverTime
                       = cls.realtime + cl.serverTimeDelta - cl_timeNudge
② 发包                  时间戳随 cmd 一起走
③ 服务器执行            msec = cmd.serverTime - ps.commandTime
④ 客户端重放            同一条 cmd、同一个时间戳、同样的减法
```

②③④ 用的都是①盖的那个数，所以两边算出来的步长一定一样，跟帧率、CPU、时钟频率无关。

### 6.3 三道"折弯"

| 折弯 | 位置 | 作用 |
|---|---|---|
| 夹到 1~200ms | `PmoveSingle` | 太短会 0 时间，太长会穿墙；兼防加速 |
| 切成 ≤50ms 小步 | `Pmove()` 外层 | 120ms 的间隔按 50+50+20 跑三遍，物理不随帧率变 |
| 量化到固定步长 | `pmove_fixed 1` + `pmove_msec`（默认 8，范围 8~33） | 两边都做同一取整，抹平帧率差异 |

### 6.4 `sv_fps=20` 不是移动的 tick

| | 谁决定 | 影响什么 |
|---|---|---|
| 移动步长 | 客户端帧率（cmd 间隔） | 你的轨迹多细 |
| 快照频率 | `sv_fps=20` | 别人多久更新、插值窗多宽 |
| 动画/武器计时 | `pml.msec` 的累减 | 换弹、后坐、连发节奏 |

服务器**不会**把 cmd 重采样成 20Hz，详见第 9 节。

---

## 7. 纠偏的四档处理

| 情况 | 引擎的动作 | 你看到的效果 |
|---|---|---|
| 一切正常 | 换起点，重放结果与上帧重合 | 完全无感 |
| 外力（挨枪、被推、电梯、门） | 差额记入 `cg.predictedError`，按 `cg_errordecay`（默认 100ms）线性衰减后加到**相机位置** | 画面被"缓一下"拉回，不跳 |
| 传送 / 上载具 / 上炮台 | 直接清零误差，硬切 | 该瞬移就瞬移 |
| 丢包 / 这帧没新快照 | 沿用旧起点继续外推 | 自己照常动，别人会"滑" |

### 7.1 误差怎么被"发现"

重放到"上一帧预测到的那个时刻"时，两条时间轴才对齐，可以比较位置（[cg_predict.c](src/cgame/cg_predict.c#L994-L1048)）：

```c
if ( cg.predictedPlayerState.commandTime == oldPlayerState.commandTime ) {
	vec3_t delta;
	CG_AdjustPositionForMover( ..., adjusted, deltaAngles );   // 先扣掉平台位移
	VectorSubtract( oldPlayerState.origin, adjusted, delta );
	...
	VectorAdd( delta, cg.predictedError, cg.predictedError );  // 记账
	cg.predictedErrorTime = cg.oldTime;
}
```

三个特例：

- **传送**：`thisFrameTeleport` → 清零，不衰减（本来就该瞬移）；
- **固定武器/载具**：`BG_PlayerMounted` → 清零（锁在原地，不该有误差）；
- **移动平台**：`CG_AdjustPositionForMover` 先把上一帧位置按平台位移搬家，再比较，否则坐电梯会被当成预测错误。

### 7.2 误差只加在相机上

衰减后的误差在 [cg_view.c](src/cgame/cg_view.c#L1275-L1288) 里加到 `vieworg`：

```c
t = cg.time - cg.predictedErrorTime;
f = ( cg_errorDecay.value - t ) / cg_errorDecay.value;
if ( f > 0 && f < 1 ) {
	VectorMA( cg.refdef_current->vieworg, f, cg.predictedError, cg.refdef_current->vieworg );
}
```

**它不写回 `ps.origin`。** 所以极端情况下，模型和镜头会有短暂错位——这是"画面不跳"的代价。

### 7.3 为什么通常"看不出来"

- 同一份 `bg_pmove.c` 被 server 和 cgame 共享编译；
- 步长从时间戳现算，两边必然一致；
- 起点是权威状态，输入是完整序列；
- ⇒ 确定性的重放，结果通常完全重合，根本没有"纠正"这个动作。

只有外部事件（你不知道的那部分世界）才会让重放结果对不上。

---

## 8. 它推的是一个人，不是整个世界

`cmd.serverTime - ps.commandTime` 是**玩家状态机**的时钟源，但不是世界的时钟。

### 8.1 世界另有其钟，而且是定步长

服务器侧（[sv_main.c](src/server/sv_main.c#L1094-L1101)）：

```c
while ( sv.timeResidual >= frameMsec ) {   // frameMsec = 1000 / sv_fps = 50
	sv.timeResidual -= frameMsec;
	svs.time += frameMsec;
	VM_Call( gvm, GAME_RUN_FRAME, svs.time );
}
```

游戏侧（[g_main.c](src/game/g_main.c#L3757-L3761)）：

```c
level.framenum++;                  // ← 真正的 tick 号
level.previousTime = level.time;
level.time = levelTime;
msec = level.time - level.previousTime;   // 恒等于 50
```

门、电梯、导弹、触发器、AI、重生计时、回合计时，全吃 `level.time` / `level.framenum`。

所以：

> **世界是定步长（50ms/tick），玩家是变步长（时间戳差），两套时间制度在同一个进程里并存。**

### 8.2 两套时间制度并存的原因

| | 世界 | 玩家 |
|---|---|---|
| 时间源 | `level.framenum` / `svs.time` | `cmd.serverTime` |
| 步长 | 固定 50ms | 变长（1~200ms，内部切 50ms） |
| 形态 | 离散事件（门开/关、炸弹倒计时） | 连续物理（摩擦、加速、重力） |
| 为什么 | 事件本来就离散，定步长最省 | 切成 50ms 会明显失真，尤其是跳/蹲 |

### 8.3 三本账，三条时间轴

| 账本 | 存在哪 | 时间轴 | 谁在写 | 怎么"回访" |
|---|---|---|---|---|
| **输入账** | `cl.cmds[64]` | `cmd.serverTime` | 客户端每帧 | **重放**（Pmove 重算） |
| **世界账** | `clientMarkers[10]` | `level.time` | 服务器每帧 | **回溯插值**（anti-lag） |
| **输出账** | demo 文件 | `snapshot.serverTime` | 服务器快照流 | **插值**（不走预测） |

三个"回访"现场：

- **输入账 → 预测重放**：`CG_PredictPlayerState` 从快照水位重放到 `cg.time`。
- **世界账 → anti-lag**：`G_HistoricalTrace` 把别人拉回**射击者**的 `pers.cmd.serverTime`，在 `clientMarkers[]` 里找前后两点插值（[g_antilag.c](src/game/g_antilag.c#L245-L257)）。这是"**A 的时间去查 B 的历史**"，说明时间戳是全局坐标系，实体只是其中一条轨迹。
- **输出账 → demo 播放**：`CG_PredictPlayerState` 一进门就 `return`，改走 `CG_InterpolatePlayerState`（[cg_predict.c](src/cgame/cg_predict.c#L830-L834)）——因为录像里根本没有你的 `usercmd`，录的是服务器发下来的快照流。

> **回放**这个词在这里要劈成两半：预测重放用输入账，demo 回放用输出账，anti-lag 用世界账。

### 8.4 两个缺口

**缺口一：`pmext` 不在快照里。**

`pmoveExt_t`（`jumpTime` / `weapAnimTimer` / `airleft` / `sprintTime` / `proneTime`…）是 Pmove 的输入之一，但它**不随快照发送**（[bg_public.h](src/game/bg_public.h#L533-L534) 注释：*persistant on client, not network transmitted*）。

所以严格讲，客户端重放的起点是：

```
快照的 ps  +  本地残留的 pmext
```

不是 100% 从网络状态复原的。这就是 rain 的 `oldpmext[CMD_BACKUP]` 补丁要解决的问题（[cg_predict.c](src/cgame/cg_predict.c#L801-L808)）：不带历史的话，重放时 `jumpTime` 之类的值会"看起来已经设过"，行为和当时不一样。

**缺口二：时间戳能保证"同输入同结果"，保证不了"起点完备"。**

这是这套机制的真正边界。

---

## 9. 为什么服务器不把 cmd 重采样成 20Hz

`SV_Frame` 的注释就是结论（[sv_main.c](src/server/sv_main.c#L979-L986)）：

```c
// Player movement occurs as a result of packet events, which
// happen before SV_Frame is called
```

### 9.1 两种设计对比

**重采样（错误设计）**：

```
服务器每 50ms 醒一次
  ├─ 问："你现在按着 D 吗？" → 是
  └─ 走一步 50ms
```

后果：

1. 250fps 客户端每 4ms 一条的输入被压成 50ms 一条 → 急停、点射、连跳这类几十毫秒的操作消失；
2. 如果把"每条 cmd"都当 50ms 算 → 12.5 倍速；
3. 服务器根本不知道你在这 50ms 中间松过手。

**ET 的实际做法**：

```
每条 cmd 自己带着"我覆盖到哪个时刻"
服务器只做减法：msec = cmd.serverTime - ps.commandTime
20Hz 只决定两件事：世界走一步、快照拍一张
```

**时间由发送方给出，接收方只负责积分。**

### 9.2 数字上是什么样

同一秒、同一次"按住 D"：

| 客户端帧率 | cmd 间隔 | 一秒跑多少步 | 每步时长 | 总位移 |
|---|---|---|---|---|
| 20fps | 50ms | 20 步 | 50ms | ≈ 一样 |
| 60fps | 16ms | 62 步 | 16ms | ≈ 一样 |
| 250fps | 4ms | 250 步 | 4ms | ≈ 一样 |

`Σmsec ≈ 1000ms` 在三种情况下都成立，所以**总位移守恒**。区别只在折线有多密：20fps 是 20 段折线，250fps 是 250 段折线，描的是同一条曲线。

### 9.3 三个必须打的折

**① 卡顿会真的丢时间。**
`PmoveSingle` 把 `msec` 夹在 1~200ms。你卡了 300ms，服务器只补 200ms，游戏时间变慢。宁可慢，也不能一步穿过墙。帧率低于 5fps 时这条会生效。

**② 物理积分不是严格步长无关。**
摩擦、加速、空中控制都是欧拉积分：

```c
drop += control * speed * speed * friction * frametime;   // 二次项
accelspeed = accel * frametime * wishspeed;               // 每步封顶
```

50ms 步和 4ms 步积出来的结果有细微差别。`Pmove()` 切 50ms 小步是"**用粗步近似细步**"，不是真的细步。这正是 `pmove_fixed` 存在的原因。rain 的注释也很实在（[bg_pmove.c](src/game/bg_pmove.c#L5677-L5680)）：把切分阈值从 66 改成 50，是为了"alleviate some of the framerate dependency with the mg42"。

**③ 服务器 CPU 随客户端帧率线性上涨。**
250fps 客户端 = 每秒 250 次 `Pmove`。所以才有：一包最多 32 条 cmd 的合并、`cl_maxpackets` 限制、`pmove_fixed` 把时间戳量化后让重复 cmd 空转省 CPU。

### 9.4 两个日历

因为玩家移动不受 `level.time` 管辖，`ps.commandTime` **可以跑到 `level.time` 前面**（`ClientThink_real` 允许到 `level.time + 200`）。

这就是 anti-lag 里这一句的由来（[g_antilag.c](src/game/g_antilag.c#L60-L62)）：

```c
if ( time > level.time ) {
	time = level.time;
} // no lerping forward....
```

翻译：**你可以拿着"未来的时间戳"来查别人的位置，但服务器只有过去，所以不许回溯到未来。**

两个日历不同步，正是预测、纠偏、回溯这一整套机制存在的土壤——如果它们同步，就不需要预测了。

---

## 10. 常数速查

| 项 | 值 | 位置 |
|---|---|---|
| `sv_fps` | 20（50ms/帧） | [sv_init.c](src/server/sv_init.c#L791) |
| `CMD_BACKUP` / `CMD_MASK` | 64 / 63 | [cg_public.h](src/cgame/cg_public.h#L31-L32) |
| `PACKET_BACKUP` | 32 | [qcommon.h](src/qcommon/qcommon.h#L146) |
| `MAX_PACKET_USERCMDS` | 32 | [qcommon.h](src/qcommon/qcommon.h#L150) |
| `MAX_CLIENT_MARKERS` | 10 | [g_local.h](src/game/g_local.h#L742) |
| `cl_packetdup` 默认 | 1 | [cl_main.c](src/client/cl_main.c#L3339) |
| `cl_maxpackets` 默认 | 30（夹到 15~100） | [cl_main.c](src/client/cl_main.c#L3338) |
| `cl_timeNudge` 范围 | ±30ms | [cl_cgame.c](src/client/cl_cgame.c#L1400-L1405) |
| `cg_errordecay` 默认 | 100ms（0~500） | [cg_main.c](src/cgame/cg_main.c#L398) |
| `pmove_fixed` / `pmove_msec` 默认 | 0 / 8（8~33） | [cg_main.c](src/cgame/cg_main.c#L429-L430) |
| Pmove 单步上限 | 200ms（夹取）、50ms（切分） | [bg_pmove.c](src/game/bg_pmove.c#L5407-L5411) |

---

## 11. 代码入口

| 环节 | 位置 |
|---|---|
| 造 cmd、盖时间戳 | `CL_CreateCmd` / `CL_FinishMove`〔[cl_input.c](src/client/cl_input.c#L635-L712)〕 |
| 64 格环 + 发包冗余 | `CL_CreateNewCommands` / `CL_WritePacket`〔[cl_input.c](src/client/cl_input.c#L722-L943)〕 |
| 给 cgame 读 cmd 的 syscall | `CL_GetUserCmd`〔[cl_cgame.c](src/client/cl_cgame.c#L74-L91)〕 |
| 时钟对齐 | `CL_AdjustTimeDelta` / `CL_SetCGameTime`〔[cl_cgame.c](src/client/cl_cgame.c#L1248-L1460)〕 |
| 服务器解析 + 去重 | `SV_UserMove`〔[sv_client.c](src/server/sv_client.c#L1603-L1700)〕 |
| 服务器执行 | `ClientThink_real`〔[g_active.c](src/game/g_active.c#L930-L980)〕 |
| 时间积分 | `PmoveSingle` / `Pmove`〔[bg_pmove.c](src/game/bg_pmove.c#L5405-L5692)〕 |
| 快照构建/发送 | `SV_WriteSnapshotToClient` / `SV_BuildClientSnapshot`〔[sv_snapshot.c](src/server/sv_snapshot.c#L129-L600)〕 |
| 客户端解析 | `CL_ParseSnapshot`〔[cl_parse.c](src/client/cl_parse.c#L335-L487)〕 |
| **重放 + 误差检测** | `CG_PredictPlayerState`〔[cg_predict.c](src/cgame/cg_predict.c#L810-L1140)〕 |
| 快照选择/插值 | `CG_ProcessSnapshots`〔[cg_snapshot.c](src/cgame/cg_snapshot.c#L524-L600)〕 |
| 相机误差衰减 | `CG_CalcViewValues`〔[cg_view.c](src/cgame/cg_view.c#L1275-L1288)〕 |
| 反延迟补偿 | `g_antilag.c`〔[g_antilag.c](src/game/g_antilag.c#L31-L257)〕 |

---

## 12. 五个坑

1. **只改 `bg_pmove.c` 的一边** → 每帧纠偏 → 抖动/滑步。改动必须在 `bg_*.c` 里，两边共享编译。
2. **绕过 `ClientThink` 直接改 `ps`**（脚本、载具）→ 预测基线的时间轴错位 → 表现为"打载具永远不中"。
3. **把"只给自己看"的东西塞进快照** → 等于白送透视，还会被 PVS 逻辑绕过。
4. **坐标不取整** → 13 位 float 编码失效（`SnapVector` 是前提）。
5. **以为 `cg_errorDecay` 是万能的** → 它只偏移相机、不写回 `ps`，误差太大时模型和镜头会错位；它救不了"起点本身错了"（传送、重生、被推）。

---

## 13. 面试口语版

> **2 分钟版**

这个问题的本质是：网络有延迟，但玩家按了键必须立刻看到反馈，同时服务器又必须是唯一权威。ET 的做法是把"输入"和"状态"分开传。

客户端每帧做三件事：采样键鼠生成一条 `usercmd`，盖一个服务器时间戳；本地立刻用这条 cmd 跑一遍 `Pmove`，所以你的移动是零延迟的；然后把这条 cmd 发给服务器，而且会把前几条重复发，防丢包。

服务器收到之后不按自己的帧率重算，而是拿 cmd 的时间戳减掉自己算到的水位 `ps.commandTime`，得到这一条该走多少毫秒，再跑同一份 Pmove 代码。所以服务器不是"每 50ms 走一步"，是"你给多少时间就走多少"；20Hz 只决定它多久发一次快照。

快照里带的是服务器权威的 `playerState`，包括 `ps.commandTime`。客户端拿到快照之后，不是把坐标改成服务器的坐标，而是把这份 `ps` 当作起跑线，把起跑线之后自己按过、服务器还没结算的 cmd 全部重放一遍。因为用的是同一份代码、同一串时间戳，重放结果通常和上一帧一模一样，所以绝大多数时候根本没有"纠正"这个动作。

只有出现外部事件——挨枪被击退、被推、电梯、传送——重放结果才会和上一帧对不上。这时候客户端把差值记下来，在 100ms 内线性衰减地加到相机上，所以画面是被"缓一下"拉回去的，不是瞬移。

这里有两个关键点：第一，起跑线是"服务器盖过章的历史状态"，不是你现在的位置，你永远在补算区间的终点；第二，重放的步长不是固定 tick，是相邻 cmd 时间戳的差，所以它是变步长的，长间隔会被夹到 200ms、切成 50ms 小步。

边界也很清楚：`pmoveExt` 那部分状态不在快照里，所以重放起点其实不完整；卡顿超过 200ms 会丢时间；物理是欧拉积分，步长不同结果会有细微差异，所以才有 `pmove_fixed`。最后的兜底是 anti-lag：服务器记住每个人最近 10 帧的位置，你开枪时按你的 cmd 时间把别人拉回过去再判定。

一句话总结：**预测不是猜服务器，是用同样的规则把时间推到现在；服务器不是纠正你的位置，是给你一个更晚的起跑线。**

> **30 秒版**

FPS 的客户端预测就三句话：输入带时间戳发给服务器；本地先用同一份物理代码跑一遍，所以你动起来零延迟；服务器回快照时，客户端拿快照当起点重放未确认的输入，对不上就 100ms 内把误差摊平。服务器只传结果，不传过程；客户端只算自己，不算别人。

> **可能的追问**

- **为什么不干脆用帧同步？** 64 人 FPS 要每个客户端模拟所有玩家，CPU 压在客户端；浮点物理/随机/AI 做 bit-exact 不划算；帧同步等于把全图交给客户端，防不住透视。帧同步适合 RTS/格斗这种实体多、逻辑简单、玩家少的场景。
- **预测会不会被用来作弊？** 会，但防的是"输入"而不是"预测"。速度作弊就是伪造 `cmd.serverTime` 的差值，所以服务器把它夹进 `level.time ± 200/1000`，Pmove 再夹 1~200ms。真正的位置永远是服务器算的。
- **为什么不直接信任服务器、不要预测？** 因为 RTT 100ms 的玩家会感觉像在冰上开船，而且 20Hz 的服务器位置直接拿来渲染会一顿一顿。预测解决的是"手感"，权威解决的是"公平"，两者只能分层解决。

---

## 一句话收尾

> `cmd.serverTime - ps.commandTime` 是玩家状态机的心跳，也是输入账本的页码；世界被 `level.time` 推着走，快照被 `sv_fps` 推着走。**帧是时间的产物，时间戳才是一等公民**——但一等公民不止一个，`level.time`、`cmd.serverTime`、`snapshot.serverTime` 各有各的账，谁也不能替谁记账。
