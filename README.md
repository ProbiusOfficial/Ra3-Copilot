# Ra3-Copilot

红色警戒 3 日冕 Mod（`ra3_1.12.game`，v1.12.3444.25830，32 位）的**注入型进程内作战辅助系统**——以局内覆盖层（overlay）形式接入游戏，按 `F12` 呼出菜单（可改键），提供资源 / 战斗 / 单位 / 召唤 / 空投等辅助能力，并通过 **MCP 脑机接口**把战局开放给 AI。

> 仅用于单机学习与研究。**二进制强绑定**：hook RVA 按目标构建分两列硬编码于 v1.12.3444.25830（零售 / Steam TUC），注入前执行 AOB 字节级校验（fail-closed，不符绝不 patch）；构建由启动器自动判定，也可在主界面手动指定。
> 适配基线：日冕 Mod v1.12；其他版本需重新定位 RVA / AOB。
> **不支持也不提供联机用途**：本工具直接改写游戏内存，联机下会导致数据不同步。
>
> 本项目与 Electronic Arts Inc. 无关联，未获其认可。Command & Conquer 是 Electronic Arts 的商标。本项目不包含任何游戏素材，所需游戏副本请自行合法获取。

**官网** → <https://probiusofficial.github.io/Ra3-Copilot/>　|　**更新说明** → [CHANGELOG.md](CHANGELOG.md)

## 功能一览

| 分类 | 能力 |
|---|---|
| 渲染 | d3d9 inline-hook，ImGui 直接画在游戏画面内 |
| 资源 | 加钱 / 设资金 / 电力 / 科技点 / 全科技 / 快建 |
| 战斗 | 无敌 / 无限弹药 / 超武 / 去迷雾 / 秒杀 / 缩放 |
| 单位 | 变速 / 改血 / 收编 / 摧毁 / 满级，结构可导出 |
| 协议 | 秘密协议与兵种升级直授，按阵营列目录 |
| 建造 | 解除科技锁定 / 忽略前置科技（含许可授予）/ 启用扩展模式科技（四阵营，24 组建造与生产列表） |
| 战役 | 目标调试器：按地图识别关卡、列出目标依赖、逐条拨动；一键修复剧情卡关（测试） |
| 召唤 | 按对象哈希投放单位与建筑，信标按兵种抽 |
| 空投 | 现金 / 治疗 / 晋升箱，海陆投仓，可周期自动 |
| 感知 | 全图对象枚举（归属 / 坐标 / 血量），支持快照 |
| 指挥 | AIUpdate 直调移动 / 攻击 / 建造；落点自动打分 |
| 接口 | MCP 19 个工具：AI 读局势、召唤、指挥、改全局 |
| 辅助 | 光标落点、本地玩家追踪、实时资金、日志 |
| 调试 | 进程内 HTTP 57 条路由，即席读内存与调函数 |

## 快速开始

要求：**VS2022 BuildTools（x86 工具链 + MASM `ml.exe`）+ Windows SDK 10.0.22621**

```bat
ra3-copilot\build.bat
```

产物（均为 x86——游戏是 32 位进程，注入器必须同位数）：

- `ra3-copilot\build_out\Ra3Copilot.exe` —— **单文件发布版**（启动器 + DLL + MCP 自解压）
- `dist\Ra3Copilot.exe` —— 对外发布件（与上面同文件，单独放一份便于分发）
- `ra3copilot.dll` —— 注入模块（开发 / 热重载用）
- `injector.exe` —— 命令行注入器（开发用）

> `build.bat` 不调用 `vcvars32.bat`（其内部调用的 `reg.exe` 会被部分环境的安全策略拦截），而显式设置 `PATH/INCLUDE/LIB`。
> `.bat` 必须保持 CRLF 行尾 + 纯 ASCII 内容，仓库已通过 `.gitattributes` 保证检出为 CRLF。

改 hook / 改 AOB 后，交付前先用真实游戏 exe 做字节级预检：

```bat
python ra3-copilot\tools\precheck_aob.py --game "<ra3_1.12.game 路径>"
rem 也可用环境变量 RA3_GAME_EXE 指定路径
```

### Linux / Steam Proton

Linux 上用 `llvm-mingw` 交叉编译（无 MSVC）：

```bash
cd ra3-copilot
OUT=build_linux bash tools/build_linux.sh     # 产物 build_linux/ra3copilot.dll
```

游戏通过 Proton 运行时，先启动游戏进入对局。Linux 发布包解压到任意独立目录（不要放进游戏目录）：

```bash
./ra3copilot.sh            # 常驻监听：检测到游戏自动注入，脚本退出自动卸载
./ra3copilot.sh inject     # 单次注入
./ra3copilot.sh unload     # 单次卸载
./ra3copilot.sh status     # 查看游戏进程与注入状态
./ra3copilot.sh ping       # 查接口
```

也可把 Steam 启动项写成（路径换成脚本实际位置）：

```
"/path/to/ra3copilot.sh" launch %command%
```

`launch` 原样启动游戏，并在 `RA3_1.12.game` 进程出现后自动注入；日志写到 `~/.local/state/ra3-copilot/`，
不向游戏目录写入任何文件。

排查开关放在 DLL 同目录的 `ra3copilot_debug.ini`（注入型 DLL 读不到注入器的环境变量）：

```ini
[debug]
boot_trace=0      ; 1=每次注入把启动步骤写进 ra3copilot_boot.txt（排障时打开）
disk_log=1        ; 详细日志写 ra3copilot_log.txt
hook_max=-1       ; -1=全部；N=只装前 N 个功能 hook
skip_hooks=0      ; 1=不装功能 hook（诊断）
skip_overlay=0    ; 1=不装渲染层（诊断）
boot_stop=0       ; >0=执行到第 N 步就挂起（步骤级二分）
render_steps=5    ; 1..5 逐段执行 InstallRenderHooks
```

`ra3copilot_boot.txt` 的最后一行就是崩溃/卡死所在的步骤；崩溃时 `ra3copilot_log.txt` 会记录模块基址、`rva` 与 `bootStep`。

## 发版

打 tag 即由 GitHub Actions 构建并发布；Windows 侧用 `windows-latest` + vcvars x86，Linux 侧用 `ubuntu-latest` + llvm-mingw 交叉编译：

```bash
git tag v1.0.0
git push origin v1.0.0
```

产物（资产名都带版本号）：

- `Ra3Copilot-<tag>-win-x86.zip`：Windows 完整包（启动器 + DLL + 注入器 + 诊断器 + 说明）
- `Ra3Copilot-<tag>-win-x86.exe`：Windows 单文件启动器
- `Ra3Copilot-<tag>-linux-proton.tar.gz`：Linux / Steam Proton 包（`Ra3Copilot-win/` + `ra3copilot.sh`，解压到独立目录后运行 `./ra3copilot.sh`）
- `update.txt`：增量更新清单（最新版本号、exe 大小与 sha256、各基线版本的补丁条目）
- `Ra3Copilot-<tag>-from-<prev>.exepatch`：与最近几个已发布版本的差分补丁（通常几十 KB）
- `SHA256SUMS.txt`：覆盖上述全部产物

- 版本号取自 `ra3-copilot/res/launcher.rc` 的 `FILEVERSION`；与 tag 不符时 CI 只告警，exe 属性里的版本会对不上
- `workflow_dispatch` 手动触发只构建、不发布
- CI **不跑 AOB 字节级校验**（游戏 exe 不入库），兼容性以本地 `tools/precheck_aob.py` 的 30/30 为准
- Windows 侧 CI 工具链跟随 runner（当前 MSVC 14.51），本机 `build.bat` 固定在 14.44 ⇒ **两侧产出的二进制不是同一个**（节数、体积都不同）。代码同源，但 CI 产物不等于本地实测过的那一份，对外前建议本地抽验一次
- Linux 侧 CI 固定用 llvm-mingw 20261020 交叉编译出 `ra3copilot.dll`，注入器复用 Windows 侧的 x86 `injector.exe`；本地构建方式见「Linux / Steam Proton」

## 使用

1. 启动游戏并进入对局（遭遇战 / 战役均可）
2. 双击 `Ra3Copilot.exe`：自动识别游戏进程并注入（默认自动注入；关闭启动器时自动卸载并还原游戏内存）
   - 游戏以管理员权限运行时，启动器会请求一次 UAC 提权
   - 已注入时显示「卸载修改器」，另有「重载修改器」用于更新 DLL 后重新注入
3. 游戏内 `F12` 显示 / 隐藏菜单（呼出键可在启动器或局内面板里改）；资源、战斗、单位、召唤、协议、战场感知按面板分组，快捷键在「设置 → 快捷键」里查看与改键
4. AI 接入无需开关：接口注入即**常驻监听** `127.0.0.1:17832`；启动器「MCP 配置」可复制客户端配置
5. 更新：启动器主界面「版本」行 →「检查更新」，有新版本时优先只下差分补丁，退出时自动切换；详见 [docs/增量更新.md](docs/增量更新.md)

> 单文件版运行时会把 `ra3copilot.dll`、MCP 脚本与目录释放到 `%LOCALAPPDATA%\Ra3Copilot\`；
> 日志、按键配置、面板布局也都在这个目录，启动器「打开目录」可直达。

## 目录

```
├── ra3-copilot/            产品本体
│   ├── src/               sdk.h（RVA/AOB 常量表）/ hook / features / overlay / actions
│   │                      aicmd（AIUpdate 直调）/ battlefield（战场枚举）/ httpapi / symres（符号解析）
│   │                      protocol（秘密协议授予）/ updater（自更新：清单 / 差分补丁 / 切换）/ stubs.asm（MASM stub）
│   │                      units_corona.h（可召唤单位代码表）/ protocols_corona.h（技能名与门槛表）
│   ├── imgui/             Dear ImGui v1.91.4（MIT）
│   ├── third_party/       MinHook 1.3.3（BSD-2-Clause）/ zstd 1.5.6 单文件解码器（BSD-3-Clause）
│   ├── tools/             AOB 预检 / 注入诊断 / 渲染探针等脚本
│   ├── mcp/               脑机接口（MCP stdio 服务器 + 单位目录）
│   ├── build.bat / deploy.bat / refresh_dll.bat
│   ├── build_out/         构建产物（Ra3Copilot.exe / ra3copilot.dll）
│   └── README.md          架构 / hook 清单 / 渲染原理
├── unit-codes/            单位代码（SAGE 对象类型哈希）
│   ├── README.md / 单位代码与哈希算法.md   结论与完整报告
│   ├── data/              派生清单（.tsv / .h）
│   └── tools/             提取逻辑：哈希算法 / 图鉴拉取 / 清单生成 / 建站
└── docs/                  面向使用者与二次开发者：AI 接入指南 / HTTP 调试接口 / MCP 脑机接口
                           局内渲染 / 动态注入与热重载 / 单位操作与召唤 / 秘密协议
                           协议技能基地前置 / 召唤状态字根因 / 无限缩放 / 落点与坐标 / 增量更新
```

官网源码不在这棵树上 —— 它单独占 `gh-pages` 分支（`index.html` / `units.html` / `assets/`），
改动提交后由该分支直接发布。

## 单位代码

游戏里每个单位 / 建筑 / 对象都有一个 32 位**对象类型哈希**，创建对象时用它查模板：

```
代码 = StringHasher.Hash( 对象模板名.lower() )     // SAGE 引擎的 SuperFastHash 变体
```

本项目把日冕全量 **5461 条**对象代码整理成表并可离线复算，其中「可召唤且能用」**411 条**。

- 在线查询 → <https://probiusofficial.github.io/Ra3-Copilot/units.html>
- 离线查询 → `gh-pages` 分支的 `units.html`（纯静态，支持按名字离线算代码）

## 第三方组件

- [MinHook](https://github.com/TsudaKageyu/minhook) 1.3.3 —— BSD-2-Clause（`ra3-copilot/third_party/`）
- [zstd](https://github.com/facebook/zstd) 1.5.6（单文件解码器）—— BSD-3-Clause（`ra3-copilot/third_party/zstd/`）
- [Dear ImGui](https://github.com/ocornut/imgui) v1.91.4 —— MIT（`ra3-copilot/imgui/`）

## 致谢

本项目的地址定位与协议相关能力，受益于以下第三方单机修改器的工作。本项目未复用其中任何源代码，实现均为独立完成。

- **RA3 +31 Trainer**（Ken22265，2009，Cheat Engine 5.5 脚本）—— 早期 RVA 与钩子偏移的交叉验证来源。
- **[RayaTrainer](https://github.com/Abgetrennter/raya-trainer)**（Apache-2.0）—— 协议目录的早期对照，以及部分地址线索。
- **日冕「相机桥」CameraBridge**（原作者 RC）—— 游戏内 ImGui 覆盖层的接入方式参考。

## 仓库边界

`main` 分支收录 **产品本体（`ra3-copilot/`）、单位代码研究（`unit-codes/`）、文档（`docs/`）与发版工作流（`.github/`）**；
官网源码在 `gh-pages` 分支，站点地址见上。

游戏原始数据抽取物与第三方图鉴数据（`unit-codes/data/source/`）不随仓库分发，可由 `unit-codes/tools/` 自行重新生成。
