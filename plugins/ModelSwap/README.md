# Model Swap

用游戏内已有角色、奇波、NPC 或其他单位的模型替换目标角色模型，仅影响本机显示

## 使用

启用插件后，先在「来源类别」选择角色、奇波、NPC 或其他模型，再在「搜索来源模型」筛选该类别下的单位；「目标角色」也可按名称筛选，只列出角色。列表通过 combo 控件显示

- 角色：从 `TDHeroClothing` 的角色关联映射到 `TDUnit`，名称优先读取角色表
- 奇波：敌人表的 `GetBasePetId` 能关联到 `TDPet` 时单独归类，不与普通 NPC 合并
- NPC：从敌人表的 unit 关联和本地化名称读取
- 其他：无法从上述关系确认类别的具名单位
- 名称读取优先使用游戏运行时的角色/奇波/NPC名称；仍无名称时显示模型路径或「未命名模型 + unit ID」，不手写猜测名称

停用插件会移除 Hook，并通过游戏原生编队数据刷新、立即派发和编队刷新恢复原模型；若单次刷新未恢复，可点击「强制恢复原模型」，它会关闭替换、清空来源和目标，并再次请求编队刷新。来源与目标不能相同。只替换 `TDUnit.get_model` 返回路径，不改目标的单位 ID、动画、技能、碰撞、服务器状态或游戏文件；不导入外部模型

配置由宿主 `cabbird.config` 保存，schema 为 `model-swap-categories-settings`。模型读取和替换只在 Game 域执行，模型数组由 GC handle 保活
目录来自游戏运行时的 `TDUnitTable` 模型行；角色、奇波和 NPC 名称与分类分别从游戏的服饰/角色表、宠物表和敌人表关联。仅显示有非空模型数组的单位，不限制账号拥有情况。插件首次成功读取后缓存目录，不每次绘制时重新读取
数据表通过游戏枚举器完整遍历，不使用固定行数截断；表提供 `Count` 时会校验枚举行数与 `Count` 相符

登录界面不读取游戏表或应用替换；进入地图且游戏加载结束后才准备模型目录，目录成功读取后缓存，不再定时全量枚举。切图或玩家快照失效时暂停替换，不强制刷新编队，地图就绪后重新应用已保存的选择。停用时若仍在加载，则不触发编队刷新，后续由游戏正常创建原始模型

```powershell
cmake --build --preset windows-relwithdebinfo --target ModelSwap
pwsh -NoProfile -File tools/check_plugin_i18n.ps1 -Plugin ModelSwap
pwsh -NoProfile -File tools/check_plugin_profiles.ps1 -Plugin ModelSwap
```
