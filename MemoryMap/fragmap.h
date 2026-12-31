#ifndef FRAGMAP_H
#define FRAGMAP_H

#include <windows.h>

// 實體記憶體碎片分析與待命快取釋放
//
// 逐頁狀態來自未公開的 NtQuerySystemInformation(SystemSuperfetchInformation)，
// 每次掃描都會與核心自己的清單統計比對，不符時視為無效，不提供數值。

#define FRAG_PAGES_PER_BLOCK 512 // 2 MB
#define FRAG_ORDERS 4            // 64 KB、256 KB、1 MB、2 MB
extern const SIZE_T g_FragOrderPages[FRAG_ORDERS];

enum { FRAG_OK, FRAG_NOT_SCANNED, FRAG_NO_PRIVILEGE, FRAG_UNSUPPORTED, FRAG_MISMATCH, FRAG_NO_MEMORY };

typedef struct {
    int error;                             // FRAG_*；不是 FRAG_OK 時其餘欄位無效
    LONG status;                           // 失敗時的 NTSTATUS
    ULONGLONG totalPages;
    ULONGLONG freePages;                   // 空閒與歸零
    ULONGLONG standbyPages;
    ULONGLONG kernelFree, kernelStandby;   // 核心清單的統計，用來檢查掃描結果 (FRAG_MISMATCH 時仍有效)
    ULONGLONG contiguousFree[FRAG_ORDERS]; // 能組成該大小完整對齊區塊的空閒頁數
    ULONGLONG contiguousAvail[FRAG_ORDERS];// 同上，但假設待命頁面也全部釋放
    ULONGLONG longestRun;                  // 最長的連續空閒頁數
} FragSummary;

// 一個 2 MB 區塊的頁面組成，合計 512
typedef struct {
    USHORT freePages, standbyPages, userPages, kernelPages;
} FragBlock;

typedef struct {
    FragSummary summary;
    SIZE_T blockCount;
    FragBlock blocks[1];
} FragMap;

// 掃描實體記憶體 (約 0.3 秒，請在背景執行緒呼叫)。
// map 可為 NULL；成功時傳回地圖，由呼叫端 free，失敗時為 NULL
void FragScan(FragSummary* summary, FragMap** map);

// 只在目前執行緒啟用管理員權限；回傳 TRUE 時，用完必須呼叫 RevertToSelf
BOOL BeginThreadPrivileges(void);

// 釋放所有待命快取；失敗時 status 為 NTSTATUS
BOOL FragPurgeStandby(LONG* status);

// 碎片率 (%)：空閒頁面中無法組成該大小連續區塊的比例；沒有空閒頁面時回傳 -1
// 錯誤代碼的簡短說明
const WCHAR* FragErrorText(int error);

double FragPercent(const FragSummary* summary, int order);

#endif // FRAGMAP_H
