# Wolfenstein: Enemy Territory（GPL 源码）项目大纲

## 1. 一句话定位

本仓库是 **《重返德军总部：敌占区》（Wolfenstein: Enemy Territory，ET 2.60d）的官方 GPL 源码发布**（2010-08-20，id Software / Splash Damage / Activision），即 id Tech 3 引擎的一个多人游戏分支。仓库只含 C 源码与构建脚本，**不含任何游戏数据**（地图、模型、音效、UI 资源仍受原 EULA 约束）。

- 许可：GPL v3（见 `COPYING.txt`），附 id Software 附加条款
- 当前状态：单个初始提交 `40342a9`，纯原始发布版，无任何改动

## 2. 技术栈

| 项目 | 内容 |
|---|---|
| 语言 | C（少量汇编、C++ 仅用于工具/异常处理） |
| 引擎 | id Tech 3（Quake 3 系），OpenGL 1.x 固定管线渲染 |
| 平台 | Windows（VC++ 2008）、Linux x86（SCons）、macOS（旧工程文件） |
| 网络 | UDP + 自研可靠通道（huffman 压缩、快照/增量帧） |
| 资源 | pk3（zip）包，`etmain/` 为游戏数据目录 |
| 导航 | AAS 区域图（由 `bspc` 从 BSP 编译生成），供 bot 与移动使用 |
| 脚本 | 地图实体脚本（`g_script.c`）+ bot 脚本（`ai_script.c`）+ UI 菜单脚本 |

## 3. 运行时架构

```
wolf(.exe)  ── 引擎单体：qcommon / client / server / renderer / botlib
 │
 ├── qagame_mp_x86.dll   服务端游戏逻辑（game/ + botai/），权威判定
 ├── cgame_mp_x86.dll    客户端表现与预测（cgame/），每帧渲染、HUD、预测移动
 └── ui_mp_x86.dll       主菜单 / 服务器浏览器 / 加载界面（ui/）
```

三个游戏模块通过 **系统调用（syscall）+ VM_Call** 与引擎通信，接口定义在 `game/q_shared.h`、`game/bg_public.h`、`qcommon/vm.c`；`game/` 与 `cgame/` 共享 `bg_*.c`（玩家移动 `bg_pmove.c`、武器、职业、统计、滑移等），保证客户端预测与服务端判定一致。

## 4. 模块地图（`src/`）

| 目录 | 职责 | 规模（C 行，约） |
|---|---|---|
| `qcommon/` | 引擎核心：main 循环、cvar/cmd、文件与 pk3、网络通道、VM 加载、碰撞模型（cm_*）、下载（curl） | 23k |
| `client/` | 客户端：输入、控制台、声音（DMA/ADPCM/wavelet）、CGame 交互、快照解析 | 17k |
| `server/` | 专用/监听服务器：客户端管理、快照生成、游戏模块调用、bot 槽位 | 7.5k |
| `renderer/` | OpenGL 渲染器：BSP 世界、MD3/MDM/MDS 模型、着色器、光照、阴影、贴图 | 28.5k |
| `game/` | 游戏逻辑（qagame）：武器、职业、XP/技能、目标与可建造物、指挥地图、投票、反延迟、比赛模式、队伍 | 65k |
| `cgame/` | 客户端表现：HUD、指挥地图、计分板、特效、粒子、预测、火焰喷射器、观战 | 49.5k |
| `ui/` | 前端 UI：主菜单、服务器浏览器、游戏信息解析 | 17.7k |
| `botai/` | QAGame 内置 bot 决策（目标、队伍、脚本动作、局域网机器人） | 25k |
| `botlib/` | bot 库：AAS 寻路/路由/集群、武器/性格/聊天权重、AI 主循环 | 34.4k |
| `bspc/` | 地图编译工具：BSP → AAS 导航文件，泄漏检测、CSG、面合并 | 27.8k |
| `splines/` | 样条曲线工具库（渲染、脚本、相机路径） | 3.3k |
| `win32/`, `unix/`, `mac/` | 平台层：窗口、GL 上下文、声音、网络、信号 | 10k / 8k / 13.6k |
| `null/` | 无客户端/无声音的空实现（专用服务器用） | 0.2k |
| `extractfuncs/` | 开发工具：从源码生成 `g_func_decs.h` 函数声明 | 5.6k |
| `curl-7.12.2/`, `ft2/`, `jpeg-6/` | 第三方库：HTTP 自动下载、FreeType 字体、JPEG 解码 | 77k |

其他关键文件：`src/SConstruct`（Linux 构建，SCons + Python 2）、`src/wolf.sln` / `*.vcproj`（Windows 构建）、`src/makebundle.sh`（打包 `mp_bin.pk3`）、`etmain/ui/menudef.h`、`uncrustify.cfg`（代码风格）、`src/docs/`（原开发者 Todo/Notes/Changelog）。

## 5. 构建与运行

- **Windows**：打开 `src/wolf.sln`（VC++ 2008），产物为 `WolfMP.exe` + 三个 `*_x86.dll`；按 `README.txt` 备份并替换游戏目录中的同名文件，服务器需设 `Pure Server: No`。
- **Linux**：`cd src && scons`，可选项：`BUILD=release`、`DEDICATED=0/1/2`、`TARGET_CORE/BSPC/GAME/CGAME/UI`、`COPYBINS=1`、`BUILDMPBIN=1`；产物在 `build/`。
- **游戏数据**：需另行安装原版游戏；`etmain/` 仅存放 UI 头文件，不提供资源。

## 6. 关键玩法系统的代码位置

| 系统 | 位置 |
|---|---|
| 五职业、技能、XP | `bg_classes.c`、`bg_stats.c`、`g_stats.c`、`g_character.c` |
| 目标 / 可建造 / 炸药 | `g_sv_entities.c`、`g_mover.c`、`g_trigger.c`、`g_target.c` |
| 武器与命中判定 | 服务端 `g_weapon.c`、`g_combat.c`；客户端 `cg_weapons.c`；共享定义 `bg_misc.c`、`bg_pmove.c` |
| 反延迟补偿 | `g_antilag.c` |
| 指挥地图 / 简报 | `cg_commandmap.c`、`cg_missionbriefing.c`、`g_teammapdata.c` |
| 队伍 / 小队语音 | `g_team.c`、`g_fireteams.c`、`cg_fireteamoverlay.c` |
| 比赛 / 战役 / 投票 | `g_match.c`、`bg_campaign.c`、`g_vote.c`、`g_referee.c` |
| 玩家移动物理 | `bg_pmove.c`、`bg_slidemove.c`、`bg_tracemap.c` |

## 7. 建议的下一步（按目标二选一）

**A. 做服务器端 Mod（最常见，成本最低）**
1. 准备原版游戏 + 编译器，先完成一次“原样编译 → 替换 DLL → 进服验证”闭环；
2. 选定玩法方向（新武器/职业/目标模式），只改 `game/` + `cgame/` + `ui/`，保持网络协议与 `GAME_VERSION` 兼容；
3. 用 `src/docs/Todo` 里的已知 bug 列表作为起点；
4. 用 `uncrustify.cfg` 保持风格，`g_func_decs.h` 由 `extractfuncs` 生成。

**B. 做引擎分支 / 现代化移植**
1. 构建系统迁移：`SConstruct` 依赖 Python 2 的 `commands`/`popen2`，需改写为 Python 3 或改用 CMake；
2. 工具链：VC++ 2008 工程需升级到现代 MSVC（64 位、SDK 头、`/MT` 线程模型修正）；
3. 渲染升级（GL1 → GL2/3+ 或 Vulkan）、SDL2 窗口/输入、OpenAL 声音；
4. 先保证协议层不动，再逐步替换子系统，以便仍能与原版服务器/客户端互通。

## 8. 风险与注意事项

- 引擎与游戏模块版本必须严格匹配（`GAME_VERSION`、`Q3_VERSION`），否则握手失败；
- 640×480 时代的代码大量使用固定数组与有符号/无符号混用，移植到 64 位时指针截断是主要坑；
- 仓库无 CI、无测试、无资源，验证只能靠实际开服/进游戏；
- 分发二进制受 GPL 约束：修改版必须开源，且保留版权头。
