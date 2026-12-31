# MemoryMap：記憶體碎片分析與優化

本專案是一個 Windows 桌面應用程式（C 語言、Win32 API），用來測量實體記憶體的碎片程度、嘗試增加連續空間，並記錄前後數據以判斷是否真的有效。

## 主要功能

- **記憶體地圖**：掃描每個實體頁面的狀態，顯示 64 KB、256 KB、1 MB、2 MB 的連續空間與碎片率。
- **釋放待命快取**：把檔案快取變成空閒頁面，使相鄰頁面有機會組成連續空間。
- **清理全部行程**：把所有行程（白名單除外）的頁面移出工作集。
- **實驗紀錄**：每次操作記錄前、後與 30 秒後的數據，並提供不做任何變更的對照組。
- **行程管理**：搜尋、篩選、白名單與安全分級的結束行程功能。

執行時需要系統管理員權限。

## 操作方式

1. 用 `build.bat` 或 `make` 編譯，再以系統管理員身分執行 `MemoryOptimizer.exe`。
2. 在「行程清單」按藍色的「清理全部行程」，等待約 30 秒測量完成。
3. 切換到「記憶體地圖」，按橘色的「釋放待命快取」，再等待約 30 秒。
4. 在按鈕上按右鍵可執行對照組。
5. 結果寫入執行檔旁的 `experiment_log.csv`。

清理前請先存檔。所有程式都可能短暫卡頓，磁碟讀寫也會增加。

## 初步實測結果

測試環境為 16 GB 記憶體的 Windows 11 電腦，先清理全部行程，約 45 秒後再釋放待命快取。單位為 MB，「最終」為操作後約 30 秒。

**清理全部行程**（262 個目標，成功 249 個）

| 指標 | 前 | 後 | 最終 |
|---|---:|---:|---:|
| 可用記憶體 | 8,596 | 9,953 | 11,010 |
| 待命 | 2,244 | 3,515 | 5,383 |
| 空閒 | 6,356 | 6,438 | 5,627 |
| 連續 64 KB | 4,128 | 4,153 | 3,492 |
| 連續 256 KB | 736 | 744 | 558 |

**釋放待命快取**

| 指標 | 前 | 後 | 最終 |
|---|---:|---:|---:|
| 待命 | 5,160 | 2 | 81 |
| 空閒 | 5,728 | 10,886 | 10,767 |
| 連續 64 KB | 3,534 | 5,387 | 5,357 |
| 連續 256 KB | 568 | 1,245 | 1,212 |
| 連續 1 MB | 4 | 48 | 39 |
| 連續 2 MB | 2 | 16 | 18 |
| 64 KB 碎片率 | 38.3% | 50.5% | 50.2% |

- 單獨清理行程沒有改善碎片：清出的頁面主要進入待命，沒有成為空閒。
- 釋放待命快取後，64 KB 連續空間增加約 52%，256 KB 增加為約 2.1 倍。
- 64 KB 碎片率反而上升，因為空閒總量增加 88%，比連續空間增加得更快。
- 2 MB 連續空間仍然很少，因為使用中的頁面散布各處，而本程式無法搬移它們。
- 代價：硬分頁讀取在清理後由每秒 1 次升至 214 次，釋放快取後由每秒 17 次升至 354 次。

**限制**：以上每種操作只有一次測試，也還沒有對照組數據，不能排除自然變化，僅供初步參考。目前也無法判斷「先清理行程」是否比「只釋放待命快取」更有效。

## 檔案概覽

- `main.c`：主要 UI 與應用程式流程。
- `optimizer.c`：系統記憶體與行程查詢、評估與最佳化邏輯。
- `optimizer.h`：共享資料結構與函式宣告。
- `fragmap.c`、`fragmap.h`：實體記憶體碎片分析與待命快取釋放。
- `tools/fragprobe.c`：獨立的唯讀檢測工具，用來確認電腦是否支援頁面掃描。
- `resource.rc`、`ramr.ico`：資源檔案。
- `build.bat`：編譯腳本。
- `Makefile`：使用 make 的編譯規則。

## main.c 設計介紹

`main.c` 的設計目標是把 UI 表現層與資料邏輯分離：它負責視窗建立、佈局計算、繪製、使用者互動與應用程式流程控制，而不直接實作系統記憶體或行程分析。

### 1. 全域狀態管理

- 使用全域變數儲存應用程式狀態。
- `g_Dpi`、`g_Font*`：支援 DPI-aware 顯示。
- `g_Stats`、`g_AllProcesses`、`g_FilteredProcesses`：快取系統記憶體統計與行程清單。
- `g_SearchQuery`、`g_Filter`、`g_ScrollOffset`：實現搜尋、篩選與列表滾動。
- 按鈕與滑鼠互動狀態：`g_HoveredTab`、`g_HoveredRow`、`g_HoveredBtn`、`g_OptimizeBtnHover` 等。

### 2. DPI 與佈局設計

- `Scale()`：統一所有 UI 尺寸的 DPI 縮放，避免硬編碼像素值。
- `UpdateFonts()`：根據目前 DPI 建立四種 `Segoe UI` 字型，確保文字在不同解析度下清晰。
- `UpdateLayout()`：在 `WM_SIZE`、`WM_CREATE`、`WM_DPICHANGED` 等事件中，根據視窗大小計算左側儀表區、右側控制區、列表區域、按鈕位置與搜尋框位置。
- 設計採用彈性佈局：當寬度不足時可重新排列搜尋欄與 Tab，維持畫面可讀性。

### 3. 資料取得與篩選流程

- `RefreshData()`：重新讀取記憶體統計與行程清單，依實體記憶體用量由大到小排序，並更新畫面。
- `ApplyFilterAndSearch()`：根據目前 `g_Filter` 與 `g_SearchQuery`，對 `g_AllProcesses` 進行篩選並填入 `g_FilteredProcesses`。
- 設計上，資料來源由 `optimizer.c` 提供，`main.c` 僅負責呈現與篩選。

### 4. 自訂繪製設計

- `DrawRoundedRect()`：封裝 GDI 圓角矩形繪製，統一按鈕、卡片、滑桿與清單列樣式。
- `DrawTextHelper()`：封裝文字繪製與對齊。
- `OnPaint()`：核心繪圖函式，重複使用同一份雙緩衝，並只重畫失效範圍；內容由 `DrawCards()`、`DrawControls()`、`DrawProcessList()` 分區繪製。
  - 繪製深色主題背景與標題。
  - 繪製三張資訊卡片：實體記憶體、分頁檔、硬分頁讀取與記憶體組成。
  - 繪製三張折線趨勢圖：記憶體負載、分頁檔用量、硬分頁讀取次數（縱軸依最大值自動調整）。
  - 繪製一鍵優化按鈕、重新整理按鈕、狀態欄。
  - 繪製篩選 Tab、搜尋欄與行程清單。
  - 支援列表內每列行程的安全等級、記憶體、運行時間與「結束」按鈕。

### 5. 使用者互動與事件處理

- `WndProc()`：主事件處理器。
  - `WM_CREATE`：初始化字型、建立搜尋編輯框、載入白名單、設定計時器、取得初始資料。
  - `WM_DPICHANGED`：更新 DPI、重新計算字型與佈局。
  - `WM_CTLCOLOREDIT`：自訂搜尋輸入框顏色，符合深色主題。
  - `WM_COMMAND`：處理搜尋框文字變更與自訂刷新訊息。
  - `WM_TIMER`：定時更新記憶體狀態、行程更新與狀態訊息清除。
  - `WM_SIZE`：視窗大小改變時重新計算佈局。
  - `WM_MOUSEMOVE` / `WM_MOUSELEAVE`：追蹤滑鼠懸停狀態、Tab、按鈕與列表項目。
  - `WM_LBUTTONDOWN` / `WM_LBUTTONUP`：按鈕點擊、一鍵優化啟動、Tab 選擇、行程結束、捲軸拖曳。
  - `WM_MOUSEWHEEL`：支援列表滾輪滾動。
  - `WM_PAINT`：觸發 `OnPaint()`。
  - `WM_DESTROY`：清理資源與結束程序。

### 6. 清理與測量流程

- `StartExperiment()`：選出目標、記錄清理前數據，再由 `ExperimentThreadFunc()` 在背景掃描碎片並執行清理或釋放，避免 UI 卡頓。
- `UpdateExperiment()`：由每秒計時器呼叫，記錄清理後與 30 秒後的數據並寫入 CSV。
- 背景執行緒不直接修改 UI 狀態，以 `PostMessage()` 傳送 `WM_APP_OPTIMIZE_DONE`，由 UI 執行緒更新訊息與清單。

### 7. 程式入口與視窗設定

- `WinMain()`：註冊視窗類別、建立主視窗、設定深色系標題列、啟動主訊息迴圈。
- 設計上採用 `DwmSetWindowAttribute()` 來嘗試啟用 Windows 深色標題列。
- 視窗可調整大小（有最小尺寸限制）並居中顯示，自訂背景避免白閃爍。

## optimizer.c 設計介紹

`optimizer.c` 的設計重點是提供一組系統層級服務：記憶體統計、行程蒐集、安全評估、最佳化操作與白名單管理。這讓 `main.c` 可以專注於 UI 呈現。

### 1. 共用資料模型

- `ProcessInfo`：行程資料結構，包含 PID、名稱、路徑、記憶體使用、運行時長、安全等級與說明。
- `MemoryStats`：系統記憶體統計，包含實體與分頁檔總量、可用量、記憶體使用率。
- `MemoryCounters`：Windows 效能計數器的實測值，包含待命、已修改、空閒容量與硬分頁讀取次數。
- 設計上透過 `optimizer.h` 提供這些結構給 `main.c` 使用。

### 2. 核心函式指標與關鍵行程判斷

- 動態載入 `IsProcessCritical` API，支援不同 Windows 版本。
- `CheckIfProcessIsCritical()`：檢查行程是否為核心關鍵行程，若是則標記為不可終止。
- 設計上避免直接依賴版本特定 API，以增強相容性。

### 3. 記憶體統計評估

- `GetSystemMemoryStats()`：使用 `GlobalMemoryStatusEx()` 取得實體與分頁檔資訊。
- `SampleMemoryCounters()`：透過 PDH 讀取 `\Memory` 效能計數器，由 UI 執行緒每秒取樣一次，不需要管理員權限。

| 指標 | 效能計數器 | 意義 |
|---|---|---|
| 硬分頁讀取 | `Page Reads/sec` | 為解決硬分頁錯誤而讀取磁碟的次數 |
| 待命 | `Standby Cache Core` + `Normal Priority` + `Reserve Bytes` | 仍保有快取內容，需要時可立即回收 |
| 已修改 | `Modified Page List Bytes` | 必須先寫回磁碟才能回收 |
| 空閒 | `Free & Zero Page List Bytes` | 沒有內容，可直接使用 |
| 使用中 | 總量扣除以上三項 | 行程、驅動程式與核心正在使用 |

- 判讀限制：讀取記憶體對應檔案（例如首次啟動程式）也會產生硬分頁讀取，因此短暫尖峰不代表記憶體不足；持續偏高且可用記憶體很低時才是壓力徵兆。


### 4. 行程安全評估

- `EvaluateProcessSafety()`：依序判斷是否核心、已知系統行程、Session ID、是否在 Windows 目錄、以及白名單。
- 將行程安全分為：`SAFETY_SAFE`、`SAFETY_CAUTION`、`SAFETY_CRITICAL`、`SAFETY_PROTECTED`。
- 設計上提供明確的文字說明，讓 UI 顯示時可以提示使用者。

### 5. 行程蒐集與資訊擷取

- `GetProcessList()`：使用 `CreateToolhelp32Snapshot()` 掃描所有行程。
- 為每個行程嘗試打開進程，以讀取完整路徑、記憶體使用、Session ID、啟動時間與是否核心。
- 針對無法打開的系統行程或特殊 PID，使用預設值並仍回傳安全類別。
- 路徑與 Session ID 以 PID 加建立時間快取，避免每次掃描重複查詢。
- 視窗最小化時暫停定時掃描，還原時立即更新。

### 6. 記憶體最佳化實作

- `SelectTrimTargets()`：選出全部行程，包含使用中的程式與系統服務；只排除白名單、本程式，以及無法開啟的核心行程。執行前會詢問使用者。
- `TrimWorkingSets()`：對目標呼叫 `EmptyWorkingSet()`。這只是把頁面移出工作集，行程再次使用時會產生分頁錯誤，因此需要實驗數據判斷是否值得。清出的頁面多半先進入待命或已修改清單，不會直接成為空閒。受保護的行程可能拒絕存取，成功數量會記錄在 CSV。
- `AppendExperimentLog()`：將每次實驗寫成執行檔旁 `experiment_log.csv` 的一列（UTF-8，可直接用 Excel 開啟）。

### 6.1 實驗方法

- 「釋放待命快取」使用相同的流程，同樣可在按鈕上按右鍵執行對照組。
- 每次實驗在前、後與最終各掃描一次碎片狀態，並記錄各種大小的連續空間、最大連續區與碎片率。
- CSV 欄位與舊版不同時，舊檔會改名保留，不會混在一起。
- 左鍵按「清理全部行程」為清理組；在按鈕上按右鍵可執行對照組，選出相同的目標但不清理。
- 「前」為開始當下，「後」為清理完成後的第一次取樣（約 1 秒內），「最終」為 30 秒後。
- 硬分頁讀取比較開始前最多 30 秒的平均與開始後約 30 秒的平均。
- 判讀：清理組的可用記憶體增幅要扣除對照組的自然變化；「目標工作集」若在最終回升，代表行程又把資料載回記憶體。

### 7. 行程終止功能

- `CloseTargetProcess()`：以 PID 加上建立時間確認目標，避免 PID 被重複使用時結束錯誤的行程。
- 一般程式先送出 `WM_CLOSE` 並等待 5 秒；仍在執行時，由 UI 詢問使用者是否強制結束。
- 沒有視窗的行程與「建議保留」的 Windows 元件，在使用者確認後直接終止。

### 8. 白名單管理

- `IsWhitelisted()`：查詢行程是否已列入白名單。
- `LoadWhitelist()` / `SaveWhitelist()`：讀寫 `%APPDATA%\MemoryOptimizer\whitelist.txt`（UTF-8，每行一個檔名），與程式從哪裡啟動無關。新位置沒有檔案時，會自動匯入舊版放在執行檔旁或工作目錄的白名單。
- `AddRemoveWhitelist()`：新增或移除白名單條目。在行程列上按右鍵即可操作；除核心行程外，白名單優先於其他分類。
- 設計上將白名單存取與流程整合，使 UI 能在 `EvaluateProcessSafety()` 中保護行程。

## fragmap.c 設計介紹

### 1. 碎片的定義

Windows 以 4 KB 頁面管理實體記憶體。空閒頁面總量足夠，卻無法組成連續區塊時，就是外部碎片。

- 連續空間：能組成指定大小（64 KB、256 KB、1 MB、2 MB）且實體位址對齊的完整空閒區塊總量。
- 碎片率 = 1 −（該大小的連續空間 ÷ 全部空閒記憶體）。

比較優化效果時應以**連續空間**為主。釋放快取會同時增加分子與分母，即使連續空間大幅增加，碎片率也可能幾乎不變，甚至上升。

### 2. 掃描

- `FragScan()` 透過 `NtQuerySystemInformation` 的 Superfetch 查詢讀取每個頁面的狀態，不讀取記憶體內容。這是未公開介面，結構定義參考 [phnt](https://github.com/winsiderss/phnt)，不同 Windows 版本可能不相容。
- 每次掃描都會比對實體記憶體總量，以及核心的空閒與待命統計；空閒頁面差異超過 10%（至少 32 MB）時不顯示結果；待命頁面的容許值至少為總記憶體的 1%，因為它只影響「釋放待命後上限」。
- 需要系統管理員權限。所需權限只在背景執行緒內短暫啟用。

### 3. 記憶體地圖

- 每格代表一個（視窗較小時為數個）2 MB 區塊，依實體位址排列，顏色為其中空閒、待命、行程／檔案與核心頁面的加權平均。
- 亮黃綠色代表整個區塊完全空閒。

### 4. 釋放待命快取

- `FragPurgeStandby()` 清除待命清單，使相鄰的頁面有機會組成連續空間。執行前一定會詢問使用者。
- 限制：Windows 沒有公開功能可以搬移其他行程或核心的頁面，因此無法真正重排記憶體。含有核心頁面的區塊無法變成完整空閒。
- 代價：檔案快取會消失，之後開啟程式或檔案需要重新從磁碟讀取。待命記憶體本來就能隨時回收，釋放後不代表電腦會變快。

## 主要模組關係

- `main.c` 依賴 `optimizer.h` 宣告的 `MemoryStats`、`ProcessInfo`、`GetSystemMemoryStats()`、`GetProcessList()`、`SelectTrimTargets()`、`TrimWorkingSets()`、`CloseTargetProcess()`、白名單管理函式，以及 `fragmap.h` 的 `FragScan()`、`FragPurgeStandby()`。
- `fragmap.c` 負責碎片掃描與待命快取釋放，並提供 `BeginThreadPrivileges()` 給 `optimizer.c` 使用。
- `optimizer.c` 實作系統監測、行程評估、最佳化、白名單功能，並由 `main.c` 作為 UI 層呼叫。

## 使用流程摘要

1. 啟動程式並建立主視窗。
2. `main.c` 初始化字型、佈局，載入白名單、讀取系統統計與行程清單。
3. 使用者可透過搜尋框、分頁篩選行程，點擊「清理全部行程」，或在記憶體地圖點擊「釋放待命快取」，並記錄前後數據。
4. 程式定時更新記憶體統計與行程清單，並以深色主題 UI 顯示狀態。
5. 若使用者嘗試結束行程，程式會依安全等級顯示警告或禁止操作，一般程式會先收到關閉要求，必要時才強制終止。

## 執行流程圖

以下 Mermaid 流程圖採用「階段分區 + 層次化」視覺風格：

```mermaid
flowchart TD
    classDef phase fill:#fef3c7,stroke:#b45309,stroke-width:2px,color:#1f2937;
    classDef node fill:#fefcbf,stroke:#b45309,stroke-width:2px,color:#1f2937;
    classDef link stroke:#dc2626,stroke-width:2px;
    linkStyle default stroke:#dc2626,stroke-width:2px;

    subgraph L1[第 1 層：啟動與初始化]
        A[啟動 Start]; B[WinMain]; C[註冊視窗]; D[WM_CREATE]
        D1[更新字型]; D2[建立搜尋框]; D3[載入白名單]; D4[設定計時器]
    end
    subgraph L2[第 2 層：資料載入]
        E[RefreshData]; F[取得記憶體統計]; G[取得行程清單]; H[套用篩選]
    end
    subgraph L3[第 3 層：畫面渲染]
        I[OnPaint]; I1[繪製卡片]; I2[繪製圖表]; I3[繪製清單]
    end
    subgraph L4[第 4 層：使用者互動]
        J[使用者互動]; J1[搜尋/篩選]; J2[滾動/懸停]; J3[點擊優化]; J4[點擊終止]
    end
    subgraph L5[第 5 層：系統操作]
        K[ExperimentThreadFunc]; K1[TrimWorkingSets]; K2[測量並寫入 CSV]; L[CloseTargetProcess]
    end
    subgraph L6[執行時更新]
        M[WM_TIMER]
    end
    subgraph L7[DPI 處理]
        N[WM_DPICHANGED]
    end

    %% 連線關係精簡 %%
    A --> B --> C --> D --> D1 & D2 & D3 & D4
    D4 --> E --> F & G & H
    D --> I --> I1 & I2 & I3
    I --> J --> J1 & J2 & J3 & J4
    J3 --> K --> K1 & K2
    J4 --> L
    J --> M --> E
    B --> N --> D1 & D3
```



## Makefile 編譯指引

專案已新增 `Makefile`，可在已安裝 `make` 的 Windows 環境中使用。

執行以下命令進行編譯：

```bat
make
```

清理解產物：

```bat
make clean
```

如果沒有 `make`，請改用：

```bat
build.bat
```

---

若要編譯，請使用 `build.bat` 或 `make`。