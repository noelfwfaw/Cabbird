# SpecialDormOutfit v1.1.0

作者與維護者：**Lazarites**

面向專屬宿舍造型的本地外觀插件，目前支援塗山小玉與米砂，持續維護各造型的骨骼適配、衣物貼合與布料動態。普通宿舍睡衣不在本插件的選單中

適用 Windows x64 / Cabbird 1.4.0，插件 ID 為 `cabbird.special-dorm-outfit`，使用 Cabbird ABI v1、IL2CPP v2 與方法 Hook 服務

## 使用

1. 將完整插件包放到 `Cabbird/plugins/SpecialDormOutfit/`，在插件管理頁啟用
2. 在遊戲宿舍確認已擁有對應造型，插件確認背包中對應睡衣物品數量大於零、且物品與睡衣模型匹配後，展開角色並勾選「是否應用」
3. 按最上方「套用／重建已選造型」，套用目前的角色選擇與全局設定
4. 已套用造型的不透明度與本地膚色覆蓋即時更新，無須再次按套用

首次載入不預選角色，每次重載後都需手動套用，保存的角色選擇不會直接啟動模型替換。要還原造型，取消該角色的「是否應用」後按套用；停用插件也會恢復原模型

「疑難排解」位於套用按鈕與全局設定之間，預設收合；遇到模型異常時可展開查看處理方式與日誌路徑 `Cabbird\logs\cabbird-runtime.jsonl`（相對於啟動器所在資料夾）

全局設定包括造型總開關、角色介面／PV 模型與衣物慣性。角色選擇與全局設定在按套用後生效；透明度與膚色覆蓋可獨立即時調整。關閉窗口不會停用效果

| 角色 | 專屬單位 / 模型 | 不透明度分組 |
| --- | --- | --- |
| 塗山小玉 | `104030` / `pre_1_07_101019` | 雙層蕾絲袖子、外衣與裝飾、內褲、絲襪 |
| 米砂 | `105008` / `pre_1_05_107004` | 外衣與裝飾、內褲、絲襪 |

全部拉條範圍為 0–100%。米砂眼罩獨立跟隨頭部，保持原有不透明度

設定透過宿主 `cabbird.config` 保存至 `config-special-dorm-outfit-settings.json`，由 Worker 寫入，停止時補存未完成的編輯。窗口位置、尺寸與開合由宿主保存

## 模型與衣物處理

- 大世界角色繼續負責原生動畫、操作與戰鬥，專屬宿舍模型作為獨立顯示模型，以原生綁定姿勢校正後跟隨動畫
- 小玉、米砂分別使用自己的骨架、網格與膚色資料；原皮已有的次級骨骼動態透過明確映射轉接，沒有人工放大震盪
- 建立造型時以原皮與專屬皮的原生網格邊界對齊腳底高度，保留遊戲原有的跳躍與移動位移；小玉腳踝絲襪以原始貼合間距為基準作有界修正
- 臉部表情按原生名稱映射並比對目標當幀權重，目標被原生流程改寫後仍會重新同步
- 小玉蕾絲外袖直接綁定實際蒙皮清單中的袖骨，袖口跟隨上臂，自由端分段跟隨前臂並保留有界慣性
- 裙擺與袖料使用有界慣性及身體表面／膠囊排斥，保留自由端動態；貼身衣料每幀從固定參考資料計算接觸修正，避免累積位移
- 米砂腰部缺面在插件私有網格補齊；胸前裝飾、貼身衣料與眼罩分離處理，眼罩使用頭部專用骨骼權重
- 外衣與內褲使用不同繪製順序並保留深度測試，穿插以幾何接觸處理，不用關閉深度測試遮蓋
- 本地膚色覆蓋從各角色自身的原生皮膚取樣，使用私有材質與貼圖；衣物不透明度不會套用至身體
- 世界顯示模型按實際英雄／騎乘者的託管資料識別可見性，切人時隱藏下場角色；騎乘時辨識獨立騎乘者模型，不把坐騎當成英雄
- 其他 3D 介面依可見頁面取得原生顯示模型並沿用其顯示圖層；來源的父節點、網格、圖層或骨骼引用變更時重新綁定，歸還模型池前先釋放私有外觀資源

方法和欄位由 IL2CPP 名稱、型別與尺寸校驗，不使用固定 RVA 或遊戲欄位偏移，沒有空白 Profile。`assets/` 只保留緊湊的分區、稀疏修補、骨骼映射與貼合規則，不含完整客戶端網格。按套用後由宿主 Worker 按角色解析為 C++ 結構並釋放 JSON DOM，未選角色不載入；所有造型停用後釋放快取。原生頂點、UV、蒙皮與 BlendShape 在建立造型時透過 Unity 公開 GPU 緩衝讀取，只用於當次私有網格建立；不寫回遊戲資產。模型操作僅在 Game 域執行

旋轉由 C++ 矩陣直接求得；貼身接觸重用固定的原生與 pinned 托管位置緩衝，不在每幀新建頂點陣列。正式路徑沒有 BakeMesh 探針，著色器屬性 ID 在建立材質時快取。場景角色搜尋間隔至少 1.5 秒，每 1.5 秒檢查宿舍造型擁有狀態；無法確認或失去擁有狀態時恢復原模型

清理對各個角色、子系統及原生資源逐項隔離例外；恢復失敗保留所有權供宿主隔離／重試，不會因前項失敗跳過其餘資源

繪圖只使用預載文案與預配置的設定信箱；設定經 Game 轉交宿主 Worker 保存。跨回呼的托管引用持有 GC handle，使用宿主 `release_handles` 釋放，不保留借用的 IL2CPP 呼叫表

## 相容性與範圍

> [!IMPORTANT]
> 本插件使用 `UpdateSource.RunAfterLateUpdate`。BetterPose 與 CharacterScale 的「相機隨模型後退」也使用此入口，宿主只允許一個所有者，不能保證同時運作。入口被占用時本插件會記錄錯誤並保留原模型，不會覆蓋其他插件的 Hook

DormOutfit 已歸檔、AppearanceTools 已移除，新宿主拒絕載入其舊包。不要讓其他模型替換插件同時接管相同角色。舊 XiaoyuSpecialOutfit 和本插件不能同時套用小玉；本插件不會修改其他插件的設定或程式

造型資源由遊戲原生模型池載入，客戶端需具備對應資源；本插件不提供資源下載、帳號購買狀態或伺服器權益變更。遊戲更新改動模型結構、網格數量或方法形狀後需重新適配

已有本機遊戲測試回饋涵蓋兩個造型及衣物顯示，但本次發布整理後的 DLL 尚未重新完成實機驗收。離線姿勢與接觸測試不涵蓋所有動畫、客戶端或其他插件組合，原生次級動態也需實機確認

## 構建與校驗

在倉庫根目錄使用官方預設：

```powershell
cmake --preset windows-vs2022
cmake --build --preset windows-relwithdebinfo --target SpecialDormOutfit
pwsh -NoProfile -File tools/check_plugin_i18n.ps1 -Plugin SpecialDormOutfit
pwsh -NoProfile -File tools/check_plugin_profiles.ps1 -Plugin SpecialDormOutfit
```

構建包位於 `.build/windows-vs2022/package/SpecialDormOutfit/`，可用 `cabbird-plugin validate` 離線校驗。更新請替換完整包並重載，讓 DLL、manifest、`locales/` 與 `assets/` 保持一致

插件原始碼採 [AGPL-3.0-only](https://github.com/CabbirdAP/Cabbird/blob/main/LICENSE)，作者與維護者 Lazarites。沿用 Cabbird SDK 與 DormOutfit 的來源探索實作（Sakuya），保留其 AGPL 來源聲明；規則資料不主張遊戲資產權利。無新增第三方依賴，nlohmann/json 3.11.3（MIT）由倉庫原有依賴提供，授權見 [共用第三方許可](https://github.com/CabbirdAP/Cabbird/blob/main/third_party/licenses/nlohmann-json-LICENSE.txt) 與 [NOTICE](NOTICE)。標準發行元件在包根目錄統一附 LICENSE／NOTICE／third_party/licenses，不在插件 assets 重複保存
