# ET 玩家数据同步模型

> 基于 Wolfenstein: Enemy Territory GPL 源码（id Tech 3 系）梳理。
> 全文结论：**服务器权威 + 客户端预测**；玩家数据不是"同步一个玩家对象"，而是被拆成 5 个载荷、走 3 条通道。
> 客户端那半边是帧同步思路（环形输入缓冲、固定步长、重放、预测），服务器那半边才是状态同步（权威快照、PVS、delta、回溯）。

---

## 1. 三条通道

| 通道 | 方向 | 内容 | 时机 |
|---|---|---|---|
| `usercmd_t` | C→S | 你这一帧按了什么、朝哪看 | 每客户端帧，一包最多 32 条并带重复 |
| `snapshot` | S→C | 世界现状：**自己的 `playerState_t`** + **可见实体的 `entityState_t`** | `sv_fps=20`（50ms），再按 rate 限流 |
| 可靠消息 | 双向 | 身份/模型/队伍（configstring）、比分/聊天/投票（文本命令） | 变化时 |

一句话记忆：

- **看到的自己** = 客户端拿 `usercmd` 本地 `Pmove` 预测出来的，服务器数据只用来纠偏；
- **看到的别人** = 服务器只发**可见**实体，客户端在两条快照之间插值；
- **名字/比分/职业** = 根本不进快照，走字符串表和文本命令。

---

## 2. 同步的是什么数据

### 2.1 五个载荷

| 载荷 | 定义 | 实际同步的内容 | 量级（估算） |
|---|---|---|---|
| `playerState_t` | [q_shared.h](src/game/q_shared.h#L1207-L1354) | 自己：位置/速度/视角/状态/武器/事件 | 静止 10~20 B，跑动 ~50 B |
| `entityState_t` | [q_shared.h](src/game/q_shared.h#L1557-L1619) | 别人/物品：位置、朝向、动作、外观 | 每个玩家 ~40 B |
| `usercmd_t` | [q_shared.h](src/game/q_shared.h#L1410-L1424) | 输入采样 | 单条 ~15 B |
| configstring | [q_shared.h](src/game/q_shared.h#L1157-L1162) | 名字/队伍/职业/模型/音效 | 首次 KB 级 |
| 文本命令 | [g_cmds.c](src/game/g_cmds.c#L42-L136) | 比分、XP、ping、队友位置 | 几十~几百 B |

关键约定：**`playerState_t` 是 `entityState_t` 的超集**（[q_shared.h](src/game/q_shared.h#L1202-L1204)），所以自己的 `entityState` 永不发送——`SV_BuildClientSnapshot` 明确把自己从实体列表剔除（[sv_snapshot.c](src/server/sv_snapshot.c#L561-L569)），客户端用 `ps` 自行合成。

### 2.2 每帧真正变化的那十几项

`playerState_t` 有 40+ 字段，但每帧动的只有这些：

```
origin, velocity, viewangles          ← 同步主体
pm_flags, pm_time, eFlags             ← 蹲/跳/趴/死亡/架设
weapon, weaponstate, weapAnim         ← 手上武器
legsAnim, torsoAnim                   ← 动作
groundEntityNum                       ← 地面/空中
events[4] + eventParms[4]             ← 开火/换弹/脚步
commandTime                           ← 纠偏锚点
弹药/血量/伤害反馈                     ← 变化时才出现
```

`entityState_t` 只存"看起来是什么样"，不存"内部怎么算"：

```
pos.trType + trBase + trDelta         ← 位置/速度（子弹靠它外推弹道）
apos.trBase                           ← 朝向
eType, eFlags                         ← 人/尸体/子弹/趴着
weapon, legsAnim, torsoAnim           ← 外观
events[]                              ← 枪口火光、命中特效
```

### 2.3 不进快照的数据

| 数据 | 载体 | 原因 |
|---|---|---|
| 名字/队伍/职业/军衔/技能 | `CS_PLAYERS + n`（[g_client.c](src/game/g_client.c#L1431-L1451) → [cg_players.c](src/cgame/cg_players.c#L160)） | 字符串，变化才发 |
| 比分/XP/ping/复活数 | 文本 `sc0`/`sc1`（[cg_servercmds.c](src/cgame/cg_servercmds.c#L47-L88)） | 丢快照也不影响记分 |
| 队友位置/血量 | 文本 `tinfo`（[cg_servercmds.c](src/cgame/cg_servercmds.c#L97-L112)） | 只有队友可见，避免报点泄露 |

---

## 3. 编码：三个省流量手法

| 手法 | 机制 | 效果 |
|---|---|---|
| 逐字段 delta + 截断（`lc`） | 先扫一遍找"最后一个变化的字段下标"，只写前 `lc` 个字段的变化位与值（[msg.c](src/qcommon/msg.c#L1368)、[msg.c](src/qcommon/msg.c#L964)） | 静止玩家几十字节 → 几字节 |
| float 13 位小整数 | 0 → 1 bit；`(int)f==f` 且落在 ±4096 → 13 bit；否则 32 bit（[msg.c](src/qcommon/msg.c#L1046-L1072)） | 坐标分量 34 bit → 15 bit，**所以必须 `SnapVector`**（[bg_misc.c](src/game/bg_misc.c#L4044-L4046)） |
| 数组位图 + 实体号升序归并 | 弹药/技能先发 16 位掩码再发变化项（[msg.c](src/qcommon/msg.c#L1647-L1695)）；实体列表有序，可像归并两表一样 diff：新增按 baseline 发、消失发删除、存在发 delta（[sv_snapshot.c](src/server/sv_snapshot.c#L62-L120)） | 带宽与"变化量"成正比 |

`usercmd_t` 的 delta 额外用一把 XOR 密钥防伪：
`key = checksumFeed ^ messageAcknowledge ^ Hash(最后一条可靠命令)`，再 `key ^= serverTime`（[msg.c](src/qcommon/msg.c#L722-L760)）。

---

## 4. CS 时序

### 4.1 三个时钟

| 时钟 | 位置 | 走法 |
|---|---|---|
| `svs.time` / `level.time` | 服务器 | `+= 1000/sv_fps`（默认 +50ms），[sv_main.c](src/server/sv_main.c#L1095-L1101) |
| `cl.serverTime` | 客户端 | `cls.realtime + cl.serverTimeDelta - cl_timeNudge`（[cl_cgame.c](src/client/cl_cgame.c#L1407)） |
| `cg.time` | cgame | 每帧 `= serverTime`（[cg_view.c](src/client/cg_view.c#L1752)） |

`CL_AdjustTimeDelta`（[cl_cgame.c](src/client/cl_cgame.c#L1248-L1298)）每收到快照修一次时钟：

- 偏差 > 500ms → 直接重置；
- 偏差 > 100ms → 折半快速收敛；
- 否则每次只 ±1~2ms 慢漂（若上帧发生了外推则回退 2ms）。

目的只有一个：**让渲染时间略早于最新快照**，从而永远有两帧可插值。

### 4.2 上行

```
CL_CreateCmd:  usercmd.serverTime = cl.serverTime → cl.cmds[++cmdNumber & 63]
CL_WritePacket: 带 serverId、ack 的最后快照号、未确认可靠命令
                count = 本包应补的 cmd 数（≤32，cl_packetdup 默认 1 再多重发一包）
                逐条 MSG_WriteDeltaUsercmdKey
                记 outPackets[].p_serverTime（后面算 ping）
```

重复发送是为了抗丢包，服务器按 `serverTime <= lastUsercmd.serverTime` 去重（[sv_client.c](src/server/sv_client.c#L1691-L1697)）。

### 4.3 服务器执行

```
SV_UserMove (sv_client.c:1603)
  ├─ cl->deltaMessage = cl->messageAcknowledge   ← 下一帧快照的 delta 基准
  └─ 每条新 cmd → SV_ClientThink → GAME_CLIENT_THINK
        ClientThink_real (g_active.c:930)
          msec = ucmd->serverTime - ps.commandTime，夹到 [1, 200]
          Pmove() → 更新 ps
          ClientEndFrame → BG_PlayerStateToEntityState (bg_misc.c:4029)
```

`ps.commandTime` 就是"服务器已算到这个时刻"，它随快照下发，是客户端预测的锚点。

### 4.4 下行快照

```
SV_SendClientSnapshot (sv_snapshot.c:775)
 ├─ SV_BuildClientSnapshot (sv_snapshot.c:526)
 │    frame->ps = *ps；视野 = origin + viewheight（含 lean 偏移）
 │    PVS/area 裁剪 → 实体编号排序 → 拷入环形缓冲（2048）
 │    areabits 取反成"可见区掩码"
 └─ SV_WriteSnapshotToClient (sv_snapshot.c:129)
      svc_snapshot / svs.time / lastframe / snapFlags / areabits
      delta(playerState)  ← 自己的数据
      SV_EmitPacketEntities(oldframe, frame) ← 别人的数据
```

`lastframe = outgoingSequence - deltaMessage`。三种情况退回全量（`lastframe=0`，[sv_snapshot.c](src/server/sv_snapshot.c#L138-L160)）：客户端从未 ack、落后 ≥ `PACKET_BACKUP-3`(29)、引用的实体已被环形缓冲挤掉。

限流：`rateMsec = (msglen + 48) * 1000 / rate`，不足 `snapshotMsec` 则补足并清 `rateDelayed`，反之延后下一帧（[sv_snapshot.c](src/server/sv_snapshot.c#L693-L707)）。所以 `rate 5000` 的客户端并非每 50ms 收一帧。

### 4.5 客户端组装

```
CL_ParseSnapshot (cl_parse.c:335)
  serverTime → deltaNum → old = cl.snapshots[deltaNum & 31]
  校验旧帧有效 → 读 areamask → delta(playerState) → packet entities
  cl.snap = newSnap；中间跳过的帧清 valid
  ping = realtime - outPackets[x].p_realtime（用 ps.commandTime 匹配）
```

随后 cgame 两件事并行：

- **别人**：`CG_ProcessSnapshots`〔[cg_snapshot.c](src/cgame/cg_snapshot.c#L524)〕维护 `cg.snap`/`cg.nextSnap`，插值比例 `(cg.time - snap.serverTime) / (next - snap)`；没新帧就外推。
- **自己**：`CG_PredictPlayerState`〔[cg_predict.c](src/cgame/cg_predict.c#L810)〕从 `predictedPlayerState.commandTime` 起重放未确认的 `cl.cmds`，再按快照纠偏。

服务器侧 ping 是另一套：最近 32 帧 `messageAcked - messageSent` 的平均〔sv_main.c `SV_CalcPings`〕，**是纯往返，不含插值延迟**。

### 4.6 一次开火的时间轴（RTT=100ms）

```
t=0    按下开火 → cmd.serverTime=0，客户端立刻预测火光/后坐/弹道
t=50   cmd 发出 → 服务器 Pmove 执行，ps.commandTime=0，写 lastUsercmd
t=100  下一个快照带着这个结果发出
t=150  客户端收到 → 发现预测偏差 → 平滑拉回；播放命中/受击表现
```

本地"我打中了"在 t=0 就画出来，服务器的"算不算"在 t=50 才发生，你看到结果在 t=150。
**anti-lag 就是把 t=50 的判定，倒推回 t=0 的世界状态**：`G_StoreClientPosition` 每帧存 `clientMarkers[10]`〔[g_antilag.c](src/game/g_antilag.c#L31-L55)〕，开火时把其他人拉回 `pers.cmd.serverTime`、两帧之间线性插值、trace 完再恢复〔[g_antilag.c](src/game/g_antilag.c#L229-L257)〕。

---

## 5. 与帧同步的关系

### 5.1 同构骨架

两者解决同一个问题——**延迟下要本地即时反馈，又要最终一致**，所以骨架必然相同：

```
本地预测 → 权威确认 → 误差纠正
```

区别只在"确认"的是什么。

### 5.2 真正相同的点

| 帧同步概念 | ET 对应物 |
|---|---|
| 输入是原子单位 | `usercmd_t` + `cl.cmds[64]` 环 |
| 固定逻辑步长 | `sv_fps=20`；`pmove_fixed`/`pmove_msec` 把命令时间量化到固定毫秒〔[g_active.c](src/game/g_active.c#L978-L980)〕 |
| 同一份模拟代码 | `bg_pmove.c` 被 server / cgame 共享编译 |
| 预测 + 重放 | `CG_PredictPlayerState` 重放未确认 cmd |
| 输入冗余抗丢包 | `cl_packetdup` + 服务器按时间戳去重 |
| 状态历史环形缓冲 | `clientMarkers[10]`（rollback 的 save state） |
| 锁步执行 | `g_synchronousClients` 让每逻辑帧只跑一次 `ClientThink`〔[g_active.c](src/game/g_active.c#L926-L928)〕 |

### 5.3 分水岭：确认"结果"还是"原因"

| | **ET：状态同步** | **帧同步（lockstep）** |
|---|---|---|
| 下行传 | 快照（**结果**） | 他人输入（**原因**） |
| 客户端算 | 只算自己，别人靠插值 | 算所有人 |
| 服务器 | 权威模拟 | 可只转发/校验 |
| 一致性 | 近似即可，每帧纠偏 | **bit-exact**，否则永久 desync |
| 带宽 | ∝ 可见实体数 | ∝ 玩家数 |
| 丢包 | 可容忍（外推） | 需可靠有序 |
| 视野外信息 | 服务器不下发 | 客户端全知 → maphack 原罪 |
| 出错后 | 下一帧自愈 | 校验不符 → 重同步/踢人 |

**一句话**：帧同步传按键，大家各自算出同一个世界；状态同步传世界，大家各自对齐到服务器。

### 5.4 延迟方向相反

```
ET：  自己 ── 现在（本地预测，零延迟）
      别人 ── 过去（RTT/2 + 插值）
帧同步：所有人同一帧（输入延迟），或 rollback 猜输入再回滚
```

对称关系：

| | 谁在预测 | 谁在回溯 |
|---|---|---|
| ET | 客户端预测自己 | **服务器**回溯别人（anti-lag） |
| 帧同步 rollback | 客户端预测所有人 | **客户端**回滚自己 |

### 5.5 ET 为什么不做帧同步

1. **64 人 FPS**：帧同步要每个客户端模拟全部玩家，CPU 压到客户端，低配玩家拖慢全局。
2. **非确定性来源太多**：浮点物理、随机散布、动画、脚本、AI，压成 bit-exact 不划算。
3. **必须防作弊**：帧同步等于把全图交给客户端；ET 的 PVS 裁剪在服务器做。
4. **丢包容忍度**：FPS 宁可"别人卡一下"，不能"全场等一个包"。

帧同步适合 RTS / 格斗 / 小规模确定性模拟：实体多但逻辑简单、玩家少、输入流极小。

### 5.6 现代融合

- **GGPO / rollback netcode** = 帧同步"传输入" + 状态同步"预测纠偏"；
- **ET** = 状态同步"传状态" + 帧同步"本地重放" + 服务器端回滚（anti-lag）。

边界早已模糊：**传原因还是传结果**是架构选择，**预测 + 纠正**是公共底座。

---

## 6. 常量速查

| 项 | 值 |
|---|---|
| `sv_fps` | 20（50ms/帧）〔[sv_init.c](src/server/sv_init.c#L791)〕 |
| `PACKET_BACKUP` / `CMD_BACKUP` | 32 / 64 |
| `MAX_PACKET_USERCMDS` | 32 |
| `MAX_ENTITIES_IN_SNAPSHOT` / `MAX_SNAPSHOT_ENTITIES` | 512 / 2048 |
| `MAX_GENTITIES` / `GENTITYNUM_BITS` | 1024 / 10 |
| `MAX_CLIENTS` | 64 |
| `MAX_CONFIGSTRINGS` | 1024 |
| `MAX_CLIENT_MARKERS`（回溯帧数） | 10 |
| `FLOAT_INT_BITS` / `BIAS` | 13 / 4096 |
| `cl_timeNudge` 范围 | ±30ms |
| `cl_packetdup` 默认 | 1 |
| 快照 delta 最大回看 | `PACKET_BACKUP-3` = 29 帧 |

---

## 7. 改动时的坑

1. **加 `playerState_t`/`entityState_t` 字段必须同步改 `msg.c` 的 netField 表**——文件里有 assert `numFields+1 == sizeof/4`〔[msg.c](src/qcommon/msg.c#L975-L979)〕，漏改会内存错位。
2. **高频字段放表末尾**：`lc` 只发到最后一个变化字段，顺序影响带宽（表本身就是按使用频率手工排的）。
3. **别把"只给自己看"的东西塞进快照**：等于白送透视，还会被 PVS 逻辑绕过。
4. **坐标必须取整**：`SnapVector` 是 13 位 float 编码生效的前提。
5. **改移动/武器逻辑要改 `bg_*.c`**：客户端预测和服务端判定共用同一份代码，只改一边会持续累积误差。
6. **注释会骗人**：`teamNum` 注释写"seems not communicated over the net"〔[q_shared.h](src/game/q_shared.h#L1299)〕，但它确实在 netField 表里。
7. **绕过 `SV_ClientThink` 直接改 `ps`**（脚本、载具）会让 anti-lag 的时间轴错位，表现为"打载具永远不中"。

---

## 8. 代码入口

| 环节 | 位置 |
|---|---|
| 上行解析 | `SV_UserMove`〔[sv_client.c](src/server/sv_client.c#L1603-L1700)〕 |
| 服务器执行 | `ClientThink_real`〔[g_active.c](src/game/g_active.c#L930)〕 |
| 快照构建/发送 | `SV_BuildClientSnapshot`、`SV_WriteSnapshotToClient`〔[sv_snapshot.c](src/server/sv_snapshot.c#L526-L212)〕 |
| 编解码 | `MSG_WriteDeltaPlayerstate` / `MSG_WriteDeltaEntity`〔[msg.c](src/qcommon/msg.c#L964-L1324)〕 |
| 客户端解析 | `CL_ParseSnapshot`〔[cl_parse.c](src/client/cl_parse.c#L335-L487)〕 |
| 时钟同步 | `CL_AdjustTimeDelta` / `CL_SetCGameTime`〔[cl_cgame.c](src/client/cl_cgame.c#L1248-L1460)〕 |
| 预测 | `CG_PredictPlayerState`〔[cg_predict.c](src/cgame/cg_predict.c#L810)〕 |
| 插值 | `CG_ProcessSnapshots`〔[cg_snapshot.c](src/cgame/cg_snapshot.c#L524)〕 |
| 反延迟补偿 | [g_antilag.c](src/game/g_antilag.c) |
