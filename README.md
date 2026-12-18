<div align="center">

<img src="./logo.png" alt="Cabbird" width="256" height="256" />

# Cabbird 菜鸡（HomeAutomationV2 增强分支）

**基于 [CabbirdAP/Cabbird](https://github.com/CabbirdAP/Cabbird) 的分支仓库：新增独有插件「家园自动化 V2（HomeAutomationV2）」**

<a href="https://discord.gg/tfeh8QQ9Vy"><img src="https://img.shields.io/badge/Discord-Join%20the%20community-5865F2?style=for-the-badge&logo=discord&logoColor=white" alt="Join the Cabbird Discord" /></a>

<p align="center">
  <a href="#-本项目改动与独有插件家园自动化-v2homeautomationv2">改动与新插件</a> ·
  <a href="#-如何安装与使用-homeautomationv2">安装与使用</a> ·
  <a href="https://github.com/noelfwfaw/Cabbird/releases">插件下载 (Releases)</a> ·
  <a href="https://github.com/CabbirdAP/Cabbird">上游原版仓库</a>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/platform-Windows%20x64-0078D6?logo=windows" alt="Platform" />
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus" alt="C++20" />
  <img src="https://img.shields.io/badge/plugin%20ABI-v1-success" alt="Plugin ABI v1" />
  <img src="https://img.shields.io/badge/Unity-2022.3%20IL2CPP-000000?logo=unity" alt="Unity 2022.3 IL2CPP" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-AGPL--3.0--only-blue" alt="License" /></a>
</p>

</div>

---

## ⚠️ 免责声明

> [!WARNING]
> Cabbird 是**面向研究、诊断与插件开发**的工具，并非游戏官方支持的产品，使用风险自负，并遵守所在地区的法律法规与游戏的用户协议。
>
> 日志、崩溃转储、Profile 数据与诊断包**可能包含敏感信息**，分享前请审查并脱敏。

## 🧾 开源许可

本项目以 [**GNU Affero General Public License v3.0（AGPL-3.0-only）**](LICENSE) 分发，第三方组件及其各自的许可证见 [`NOTICE`](NOTICE) 与 `third_party/licenses/`。

## ✨ 本项目改动与独有插件：家园自动化 V2（HomeAutomationV2）

### v2.4.0 · 订单优先，余料按稀有度分配

[下载手动安装包](https://github.com/noelfwfaw/Cabbird/releases/download/v2.4.0/HomeAutomationV2-2.4.0.zip) · [查看更新记录](CHANGELOG.md) · [插件源码](plugins/HomeAutomationV2/)

在 **工坊 → 商品 → 智能循环** 勾选要生产的商品。只有已勾选、已解锁的商品会参与排产。看板订单优先级最高，补齐后自动恢复常规生产。

| 场景 | 智能循环如何分配材料 |
| --- | --- |
| 需要 60 件公正之仪摆件，已有 21 件，另有 12 件在产或待领 | 只再安排 **27 件**。紫色订单可以优先使用木炭炼镜铁锭。 |
| 订单已补齐，旋转小马音乐盒还缺空铁锭 | 木炭优先用于空铁锭。硬木和硬木板留给金色音乐盒，即使暂时做不了，也不会转去做紫色玩具。 |
| 同一稀有度的商品竞争材料 | 优先安排当日涨价商品，再比较共享材料能换来的销售额。 |
| 其他商品不争用这些材料 | 可以继续生产，无需等待音乐盒完工。 |

木炭只用软木烧制。若希望常规生产也能使用留给高级商品的材料，停止智能循环，取消勾选对应的高级商品后重新启动。

### 任务与领取设置

- **按任务时间检查**。孵蛋、烹饪、商品、石磨和元素炉会参考队列完成时间与领取重试时间。等待下单确认时仍按兜底间隔检查。
- **牧场自动收取**。首次延迟 5 秒，之后每分钟一轮，每批最多 16 次。积压超过一批会继续处理，手动领取可跳过等待。
- **农田保持原有逻辑**。如果已安排游戏内奇波负责农田，可以继续关闭插件的自动浇水、自动收获和自动补种。耕作小屋的种子调度仍可独立开启。
- **领奖静默**。开启「领奖时不弹窗（含经验提示）」后，领取期间会隐藏同等级的家园经验飘字。面板可查看隐藏次数，经验照常结算。

### `HomeAutomationV2` 核心功能

- **多料理混星烹饪**。先补齐有数量目标的料理，再安排目标为 `0` 的持续生产。每轮按背包现货和各星级售价比较同星、混星配料，共用食材只分配一次。小份波波饼仍只用一星原料。
- **预计销售额**。按参与计星的材料数量加权，取整数部分作为基础星级，用小数部分估算升至下一星的概率。按两档售价加权估算销售额，不扣种植成本。游戏实际结算可能有差异。售价不全的配方沿用同星烹饪，组合过多时预览会提示当前方案可能并非最优。
- **真实生长时长 + 实时加速率智能排期（JIT / LPT）**：读取 `TDHomeSeeds` 真实生长时间并结合田地实时加速比计算单轮耗时；在线模式按稳态占田目标动态补种，LPT 慢种优先，避免一次性堆入过多种子导致单作物长时间占满全部田地。
- **优先种植持续叠放**：支持配置优先种植种子（如云棉种子），始终保持在第 1 槽位；收获返种后自动继续叠加回首位直至耗尽。
- **离线备种**：输入离线小时数后，结合可轮种田数与真实单轮耗时计算各作物备种量与预计覆盖时长，一键清理无关种子并按顺序填入耕作小屋队列。
- **家园商店自动买种**：仅购买当前优先种与未达标料理所需种子；支持设置保留家园币（默认 `10000`）；自动记录当日已售罄或余额不足商品，当天跳过不重复尝试，并支持手动重置今日跳过。
- **商品智能循环**。自动补做多层半成品，优先使用专用建筑。可选择智能调整单次数量或限制每批制作次数。在商品页查看售价、库存、在产待领数量、订单缺口及半成品队列。看板或售价暂不可读时暂停新排产，恢复后继续。
- **元素石炉自动平衡**：在 **工坊 > 元素石炉** 读取元素微粒配方、库存与上限，优先在同级微粒间按 3:1 平衡；可选允许普通微粒按 10:1 转为光暗微粒，避免稀有微粒降级与溢出；支持自动领取、重新上线续跑及未确认 60 秒重试。
- **重载续跑与稳定下单**：智能生产、孵蛋、烹饪、商品与石磨任务支持在游戏重新上线后自动接续（相关页面的「重新上线后继续正在运行的任务」默认开启）；石磨与烹饪按实际确认结果扣减库存，修正重复占用库存、订单误确认及耕作小屋种子反复存取；智能生产与商品智能循环中下单未确认时 60 秒后重试；遇到「无匹配种子」提示会自动关闭并 10 秒后重新调仓。
- **防冲突检测与持久化日志**：自动检测游戏内冲突开关并给出提示；支持配置「被果树占用的田数」（例如单棵 2×2 果树占 4 块田）；所有操作日志同时显示于插件「日志」页（最近 80 条）并写入 `Cabbird\logs\cabbird-runtime.log` / `cabbird-runtime.jsonl`。

## 📦 如何安装与使用 HomeAutomationV2

> [!NOTE]
> **前置要求**：需先安装原版 [Cabbird](https://github.com/CabbirdAP/Cabbird) 运行包（Plugin ABI v1，建议 v1.4.0 及以上）。本仓库 Releases 仅分发 `HomeAutomationV2` 插件包。

### 方式一：游戏内第三方插件源安装（推荐，支持后续检测更新）

1. 进入游戏按 `Insert` 打开管理界面，切换到 **插件 > 第三方插件**，开启第三方插件源并添加源地址：
   ```text
   https://github.com/noelfwfaw/Cabbird/releases/latest/download/pluginmaster.json
   ```
2. 切到 **可用** 页刷新目录，安装 **家园自动化 V2**。
3. 切到 **已安装** 页启用 **家园自动化 V2**；若原版 **家园自动化** 正在运行请先停用，避免两个插件重复操作家园。

### 方式二：手动下载插件包解压安装

1. 前往本仓库 [Releases](https://github.com/noelfwfaw/Cabbird/releases) 下载最新 `HomeAutomationV2-<版本号>.zip`。
2. 解压到 Cabbird 运行包的 `Cabbird\plugins\` 目录，使最终目录为 `Cabbird\plugins\HomeAutomationV2\`（内部包含 `manifest.json`、`plugin.dll`、`assets\names.json`、`locales\zh-CN.json`、`locales\zh-TW.json`、`profile\compatibility.profile.json`）。
3. 进入游戏按 `Insert` → **插件 > 已安装** 刷新/重载并启用 **家园自动化 V2**（建议停用原版「家园自动化」）。

### 使用步骤与必看设置

1. **关闭游戏内耕作小屋的两个原生开关**（否则会打乱插件排期顺序；若未关闭，插件顶部会显示提示）：
   - 关闭 **自动领取收获物中的种子**
   - 关闭 **优先播种高星种子**
2. 打开 **家园自动化 V2** 窗口 → **工坊 > 生产预览**：
   - 填写 **被果树占用的田数**（注意 1 棵 2×2 果树占 4 块田）。
   - 在 **料理目标** 勾选要生产的料理并设置目标数量（`0` 表示持续生产，`> 0` 表示达到数量后停止排期）。
   - 按需在 **优先种植** 添加优先消耗的种子。
   - 如需自动补买种子，勾选顶部 **自动买种**，在 **选项** 设置保留家园币（默认 `10000`），也可随时手动点击 **立即买种** 或 **重置今日跳过**。
3. **在线挂机**：开启所需联动开关（`小屋排期`、`按需石磨`、`收益优先烹饪`、`自动买种`），在总览选择料理，核对每批配料和预计销售额后点击 **开启智能生产**。
4. **商品智能循环**：进入 **工坊 > 商品**，选择 **智能循环** 并勾选要生产的商品（可 **全选**）；按需开启 **智能调整单次数量**（关闭后填写 **每批最多制作次数**）及 **领取完成的产物**，点击 **开始**。看板或售价暂不可读时插件会暂停新排产，就绪后自动恢复。
5. **离线挂机前**：进入 **离线备种** 子页，设置 **离线时长（小时）**，确认预计覆盖时长后点击 **一键备种**，等待日志提示「离线备种队列已就位」后即可下线。
6. **重新上线续跑**：在 **工坊 > 选项** 保持勾选 **重新上线后继续正在运行的任务**（默认开启），游戏重新上线后会自动接续上次的智能生产、孵蛋、烹饪与商品任务；石磨页也有独立的同名续跑选项。智能生产与商品智能循环中下单未确认时会在 60 秒后重试。
7. **查看日志**：界面 **日志** 子页查看最新记录；完整持久化日志位于 `Cabbird\logs\cabbird-runtime.log` 与 `Cabbird\logs\cabbird-runtime.jsonl`。

### 开发者单插件构建

```powershell
cmake --preset windows-vs2022
cmake --build --preset windows-relwithdebinfo --target HomeAutomationV2
```

构建产物位于 `.build\windows-vs2022\package\HomeAutomationV2\`。

---

<details>
<summary>📖 展开查看原版 Cabbird 项目介绍（功能列表、内建插件、快速上手、文档与鸣谢）</summary>

## ✨ 功能介绍

- 🚀 **启动与附加**：默认直接启动游戏并自动附加，可关闭此选项以通过官方启动器启动，进程状态自动刷新。
- 🪟 **游戏内管理界面**：按 `Insert` 管理插件、诊断与设置，按 `Delete` 隐藏或恢复界面，已启用的状态条继续显示；支持中英文、配色与自定义背景，默认使用 Paper。
- 🔌 **实用内建插件**：坐标、实体透视、传送、移动速度、帧率与全局速度调整、剧情工具、自由飞行、姿态编辑与相机工具等功能按需启用，设置自动保存。
- 🌐 **第三方插件管理**：添加可信插件源，在游戏内浏览、安装和更新插件，支持停用与热重载。
- 🧩 **开放插件框架**：提供面向 Unity / IL2CPP 的纯 C ABI v1 SDK，插件无需依赖宿主源码，并可使用网页 API 与 WebSocket 服务。
- 🔍 **诊断与开发工具**：查看模块、内存与插件性能，使用 `cabbird-cli` 进行命令行诊断，使用 `cabbird-plugin` 校验和打包插件。

### 🔌 内建插件

内建插件默认关闭，在 **插件 > 已安装** 中按需启用。主要插件如下，详细说明见[内建插件](docs/user-guide/built-in-plugins.md)。

| 插件 | 作用 |
| --- | --- |
| **玩家坐标** | 显示当前受控玩家的世界坐标 |
| **状态条** | 显示帧率、1% Low、时间与 CPU/GPU/内存指标，支持六个屏幕位置与独立显示开关 |
| **实体透视** | 绘制实体方框与名称，支持分类和距离筛选 |
| **玩家传送** | 坐标、地图光标、任务追踪与标记点传送，支持保存和导入导出点位 |
| **实体传送** | 将选中的实体移到玩家身边或指定坐标 |
| **自定义 UID** | 自定义客户端界面上显示的 UID |
| **战斗工具** | 能量、隐身、捕捉冷却、怪物行为、无限冲刺与奇波擂台（对战 NPC） |
| **Buff 管理** | 按名称与目标选择原生 Buff，收藏、查看剩余时间并按需停用 |
| **试用奇波** | 本地奇波试用、属性与因子、皮肤、预设、编队和骑乘 |
| **特殊宿舍服装** | 外穿已拥有的专属宿舍造型，特定造型支持衣物贴合与分部位不透明度 |
| **奇波家园** | 背包、种子、建筑与奇波资料导出，按规则筛选并确认分批放生结果 |
| **家园自动化** | 浇水、收获、补种、牧场收取、建筑与中心奖励，自动收获与牧场按分钟错峰批量处理，领奖可静默奖励窗与同等级家园经验飘字，石磨按目标或黑白名单加工作物 |
| **自动购买** | 从家园与尤尼 NPC 商店购买勾选的商品，按库存与保留余额逐项购买 |
| **简化输出循环** | 法兰塔的普通攻击必定接上追击 |
| **世界工具** | 自动钓鱼、时间天气、画面控制、星脉恢复、迷雾与常用界面 |
| **路线捕捉** | 附近、全图、图鉴和记录点模式，捕捉与击杀名单、路线及等待期任务 |
| **地图标记** | 探索点、奇波蛋与每日宝箱分类，传送和逐个交互 |
| **探索工具** | 探索进度与十一类明细、自动探索与采集巡回、传送点解锁和小地图目标指引 |
| **稀有度扫描** | 全地图稀有奇波扫描、分组巡回、去重与符合条件目标捕捉 |
| **倍攻** | 仅对本机玩家的伤害倍攻 |
| **移动速度** | 调整角色与坐骑的移动速度 |
| **全局速度** | 缩放全局时间速度 |
| **角色模型放大** | 放大或缩小当前受控角色的模型，支持滑块、精确输入与方向键步进，可让相机随模型后退以保持屏幕大小 |
| **帧率解锁** | 解锁帧率上限并关闭垂直同步 |
| **剧情工具** | 剧情、选项与引导处理、批量接取可用支线、任务脱困和已达标奖励领取 |
| **自由飞行** | 按镜头方向移动，自由升降与悬停 |
| **无敌模式** | 启用插件后应用游戏原生无敌效果 |
| **后台静音** | 游戏窗口不在前台时静音游戏音频，回到前台或停用插件时自动恢复 |
| **必定暴击** | 调整受控玩家伤害的暴击随机值 |
| **反虚化** | 镜头贴近或掠过角色时保持模型可见，不再淡出 |
| **收集物** | 扫描当前大地图目标，逐个传送并执行原生收集交互 |
| **奇波放生** | 按规则放生仓库奇波，并导出包裹、家园与奇波数据 |
| **装备助手** | 按规则批量锁定饰品与灵子，二次确认后熔炼或分解其余物品，已装备、已锁定与高价值物品受保护 |
| **自动解谜** | 原生解谜、玩法启动与结算、奖励领取和附近修理确认 |
| **自动拾取** | 按分类拾取物品、砍伐采矿、宝箱、书本与留声 |
| **更好的动作** | 可视化 3D 骨骼姿态编辑，支持骨骼拖拽、双骨 IK、对称镜像、环绕相机与姿态导入导出 |
| **相机工具** | 调整额外视距与 FOV、自由相机及场景跟随加载，开发者模式下支持传送到相机位置 |
| **第一人称视角** | 按角色双眼自动定位，保留鼠标转向，可调整眼高、前后偏移与 FOV，控制自身模型显示 |
| **IL2CPP 导出** | 导出类型、方法、元数据与资源清单，仅在开发者模式下显示 |

### 🌐 第三方插件

按 `Insert` 打开 **插件**：

| 页面 | 用来做什么 |
| --- | --- |
| **可用** | 浏览并安装插件 |
| **更新** | 查看和安装插件的新版本 |
| **已安装** | 启用、停用、重载或卸载插件 |
| **第三方插件** | 添加、停用或移除插件源 |

新安装默认启用第三方插件目录，并预置 [Cabbird 插件源](https://raw.githubusercontent.com/CabbirdAP/Cabbird/main/pluginmaster.json)，其中包含可安装的插件模板示例。在 **插件 > 第三方插件** 中可以添加、停用或移除 HTTPS 插件源，配置保存在 `Cabbird\plugin-repositories.json`。升级会保留已有配置；旧安装需要手动启用并添加上述直链。详见[配置参考](docs/user-guide/configuration.md#4-plugin-repositoriesjson)。

> [!WARNING]
> 第三方插件是运行在游戏进程中的原生 DLL。插件列表和插件包目前没有发布者签名；包结构与兼容性校验不能证明插件本身安全。只安装你信任的来源和作者提供的插件。

## 🚀 快速上手

> [!NOTE]
> 普通用户无需构建源码。完整解压运行包后，运行 `CabbirdLauncher.exe`；启动器需要管理员权限。不要只取出单个 EXE，也不要在压缩包里运行。

1. 打开启动器的 **启动** 页，确认 **启动器目录** 指向官方 `launcher.exe` 所在目录，**游戏目录** 直接包含 `AzurPromilia.exe`。路径不对时用右侧按钮重新选择。
2. 确认游戏已退出，点 **启动并附加**。启动器会启动官方 `launcher.exe`，等待新游戏进程并加载 Core，进程状态自动刷新。
3. 正常进入游戏，按 `Insert` 打开管理界面。
4. 在 **插件 > 已安装** 中选中并启用插件；第三方插件从 **可用** 安装，再回到 **已安装** 启用。
5. 按 `Delete` 可隐藏 Cabbird 窗口和普通叠加层，再按一次恢复，插件功能继续运行，已启用的状态条继续显示。

安装布局与更新步骤见[安装与部署](docs/user-guide/installation.md)。

从源码构建（开发者）：

```powershell
.\build.cmd
```

需要 Windows x64、Visual Studio 2022 C++ 工具链和 CMake 3.22+。`build.cmd` 使用 `windows-vs2022` 与 `windows-relwithdebinfo` 预设，产出运行包 `.build\windows-vs2022\game-package\`；`build.cmd package` 另外暂存 Tools 和 SDK，`build.cmd fixtures` 显式构建平台预览。详见[从源码构建](docs/developer-guide/building.md)。

## 📚 文档

| 文档集 | 面向 | 内容 |
| --- | --- | --- |
| [📘 用户文档](docs/user-guide/README.md) | 使用者 | 安装、内建与第三方插件、配置和故障排查 |
| [🛠️ 开发者文档](docs/developer-guide/README.md) | 插件作者与框架贡献者 | 从源码构建、插件开发、架构和贡献流程 |
| [📑 API 参考](docs/api-reference/README.md) | 插件作者 | 纯 C ABI v1：生命周期、服务表、Manifest 与 capability |

项目级参考：[架构概览](docs/developer-guide/architecture.md)与 [`AGENTS.md`](AGENTS.md)。

## ❓ 常见问题

> [!TIP]
> 更多问题见[故障排查与 FAQ](docs/user-guide/troubleshooting.md)。

- **按 `Insert` 没反应？** 在启动器 **设置 > 启动设置** 修改主窗口快捷键；若用 `Delete` 隐藏过全部界面，再按一次恢复。
- **找不到 IL2CPP 导出？** 在游戏内 **设置 > 高级** 开启开发者模式。
- **“可用”里没有插件？** 到 **插件 > 第三方插件** 检查总开关和源地址，再刷新目录；源尚未收录插件时列表也会为空。
- **插件加载失败？** 确认插件目录包含 `manifest.json` 和 `plugin.dll`；游戏更新后，依赖的 Profile 或服务可能需要重新适配，可在 **诊断** 中查看原因。
- **日志在哪？** 运行包的 `Cabbird\logs\cabbird-runtime.jsonl` 记录宿主与插件日志，`Cabbird\cabbird-platform.log` 记录界面与渲染问题。

## 💻 开发指南

- [从源码构建](docs/developer-guide/building.md) — 环境、构建预设、产物与发布打包
- [架构概览](docs/developer-guide/architecture.md) — 模块边界、线程域与生命周期
- [插件开发](docs/developer-guide/plugin-development.md) — SDK、Manifest、配置持久化与热重载
- [贡献指南](docs/developer-guide/contributing.md) — 工作流、ABI 约定与验证要求

仓库 [`examples/`](examples/README.md) 提供四个独立 SDK 示例：C 界面插件、Tick 计数、配置持久化和 Unity 实体检查。插件还可使用[本机网页 API](docs/api-reference/web.md)与 [WebSocket](docs/api-reference/websocket.md)连接外部界面。

新插件可以从 [CabbirdPluginTemplate](https://github.com/CabbirdAP/CabbirdPluginTemplate) 的 **Use this template** 创建独立仓库，模板包含 SDK 构建、本地化与发布流程。

## ❤️ 鸣谢

- [Dear ImGui](https://github.com/ocornut/imgui) — 内嵌图形界面
- [MinHook](https://github.com/TsudaKageyu/minhook)（含 Hacker Disassembler Engine 32/64）— 函数 hook 与指令长度解码
- [nlohmann/json](https://github.com/nlohmann/json) 与 [JSON schema validator](https://github.com/pboettch/json-schema-validator) — JSON 解析与 Profile / Manifest Schema 校验
- [Noto Sans CJK](https://github.com/notofonts/noto-cjk) — 中英文 UI 字体
- [miniz](https://github.com/richgel999/miniz) — 插件包 ZIP 解析

</details>
