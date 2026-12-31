#ifndef OPTIMIZER_H
#define OPTIMIZER_H

#include <windows.h>
#include "fragmap.h"

// 安全級別定義
#define SAFETY_SAFE     0  // 綠色：安全可關閉 (一般使用者軟體)
#define SAFETY_CAUTION  1  // 黃色：建議保留 (系統服務或非關鍵 Windows 工具)
#define SAFETY_CRITICAL 2  // 紅色：核心系統 (絕對不可關閉，否則會藍屏)
#define SAFETY_PROTECTED 3 // 綠色鎖定：白名單安全保護中 (不可點擊關閉)

// 行程資訊結構體
typedef struct {
    DWORD pid;
    WCHAR name[MAX_PATH];
    WCHAR path[MAX_PATH];
    SIZE_T memoryUsage; // 記憶體使用量 (Byte)
    ULONGLONG createTime; // 行程建立時間，與 PID 一起識別行程 (0 = 無法取得)
    int safety;         // 安全分類 (SAFETY_*)
    WCHAR runDuration[32]; // 上線時長文字
    WCHAR description[256]; // 行程功能與安全說明
} ProcessInfo;

// 記憶體統計結構體
typedef struct {
    ULONGLONG totalPhys;
    ULONGLONG availPhys;
    ULONGLONG totalPageFile;
    ULONGLONG availPageFile;
    DWORD memoryLoad;           // 記憶體使用百分比 (0-100)
} MemoryStats;

// Windows 效能計數器 (Memory 物件) 的實測值
typedef struct {
    BOOL compositionValid;    // 下列三個容量是否有效
    ULONGLONG standbyBytes;   // 待命：仍保有快取內容，需要時可立即回收
    ULONGLONG modifiedBytes;  // 已修改：必須先寫回磁碟才能回收
    ULONGLONG freeBytes;      // 空閒：Free 與 Zero 清單
    BOOL pageReadsValid;
    double pageReadsPerSec;   // 為解決硬分頁錯誤而讀取磁碟的次數 (次/秒)
} MemoryCounters;

// 函式宣告
BOOL GetSystemMemoryStats(MemoryStats* stats);
// 速率為距離上次呼叫的平均值，請以固定間隔在同一執行緒呼叫；第一次呼叫沒有速率
void SampleMemoryCounters(MemoryCounters* counters);
void CloseMemoryCounters();
int GetProcessList(ProcessInfo* list, int maxCount);

#ifndef MEASURE_SECONDS
#define MEASURE_SECONDS 30                         // 清理後持續測量的秒數
#endif
#define MAX_PROCESSES 1024
#define MAX_TRIM_TARGETS MAX_PROCESSES

typedef struct {
    DWORD pid;
    ULONGLONG createTime;
    WCHAR name[MAX_PATH];
} TrimTarget;

// 某一時間點的系統記憶體狀態
typedef struct {
    ULONGLONG availBytes;
    ULONGLONG targetBytes;   // 所有目標行程的工作集合計
    MemoryCounters counters;
} MemorySample;

// 實驗模式；對照組執行相同的測量流程，但不做任何變更
enum { EXP_TRIM, EXP_TRIM_CONTROL, EXP_PURGE, EXP_PURGE_CONTROL };
#define EXP_IS_CONTROL(mode) ((mode) == EXP_TRIM_CONTROL || (mode) == EXP_PURGE_CONTROL)

// 一次實驗的完整紀錄
typedef struct {
    SYSTEMTIME startTime;
    int mode;                // EXP_*
    int targetCount;
    int trimmedCount;
    TrimTarget targets[MAX_TRIM_TARGETS];
    MemorySample before;
    MemorySample after;
    MemorySample later;
    FragSummary frag[3];     // 前、後、最終的碎片狀態
    int readSamplesBefore;   // 平均值採用的取樣數，0 代表沒有有效資料
    double readsBefore;      // 開始前的硬分頁讀取平均 (次/秒)
    int readSamplesLater;
    double readsLater;       // 開始後的硬分頁讀取平均 (次/秒)
} ExperimentRecord;

// 選出全部可清理的行程，只排除白名單、本程式與無法識別的系統行程
int SelectTrimTargets(const ProcessInfo* list, int count, TrimTarget* targets, int maxTargets);
int TrimWorkingSets(const TrimTarget* targets, int count); // 回傳成功清理的數量
ULONGLONG GetTargetsWorkingSet(const TrimTarget* targets, int count);
BOOL AppendExperimentLog(const ExperimentRecord* rec);     // 附加至執行檔旁的 experiment_log.csv
void SortProcessesByMemory(ProcessInfo* list, int count);

// 結束行程的結果
#define CLOSE_OK      0  // 行程已結束
#define CLOSE_FAILED  1  // 權限不足、核心行程或終止失敗
#define CLOSE_STALE   2  // 行程已不存在，或 PID 已被其他行程重複使用
#define CLOSE_TIMEOUT 3  // 已要求關閉視窗，但行程仍在執行 (例如正在詢問是否存檔)

// force 為 FALSE 時，有視窗的行程會先收到 WM_CLOSE；此函式會等待，請勿在 UI 執行緒呼叫
int CloseTargetProcess(DWORD pid, ULONGLONG createTime, BOOL force);

// 白名單管理
BOOL IsWhitelisted(const WCHAR* name);
BOOL AddRemoveWhitelist(const WCHAR* name, BOOL add);
void LoadWhitelist(); // 儲存於 %APPDATA%\MemoryOptimizer\whitelist.txt
BOOL SaveWhitelist();

#endif // OPTIMIZER_H
