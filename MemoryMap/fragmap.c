#include "fragmap.h"
#include <stddef.h>
#include <stdlib.h>

// ---- 未公開介面 (結構定義參考 https://github.com/winsiderss/phnt) ----
#define SystemSuperfetchInformation 79
#define SystemMemoryListInformation 80
#define SUPERFETCH_VERSION 45
#define SUPERFETCH_MAGIC 0x6B756843 // 'kuhC'
#define SuperfetchPfnQuery 6
#define SuperfetchMemoryRangesQuery 17
#define MemoryPurgeStandbyList 4
#define NT_BUFFER_TOO_SMALL ((LONG)0xC0000023)
#define NT_LENGTH_MISMATCH ((LONG)0xC0000004)
#define NT_PRIVILEGE_NOT_HELD ((LONG)0xC0000061)
#define NT_NOT_IMPLEMENTED ((LONG)0xC0000002)

typedef LONG (WINAPI *pfnNtQuerySystemInformation)(ULONG, PVOID, ULONG, PULONG);
typedef LONG (WINAPI *pfnNtSetSystemInformation)(ULONG, PVOID, ULONG);

typedef struct { ULONG Version, Magic, InfoClass; PVOID Data; ULONG Length; } SUPERFETCH_INFO;
typedef struct { ULONG_PTR BasePfn, PageCount; } MEMORY_RANGE;
typedef struct { ULONG Version, RangeCount; MEMORY_RANGE Ranges[1]; } RANGE_INFO_V1;
typedef struct { ULONG Version, Flags; SIZE_T RangeCount; MEMORY_RANGE Ranges[1]; } RANGE_INFO_V2;
typedef struct {
    ULONGLONG UseDescription : 4;
    ULONGLONG ListDescription : 3;
    ULONGLONG Other : 57;
    ULONG_PTR PageFrameIndex;
    ULONG_PTR Detail; // 位址或檔案識別資訊，本程式不使用
} PFN_IDENTITY;
// MemInfo：0 歸零、1 空閒、2 已修改、3 已修改不寫入、4 損壞、5-12 各優先權的待命
typedef struct { ULONG Version, RequestFlags; SIZE_T PfnCount; SIZE_T MemInfo[22]; PFN_IDENTITY Pages[1]; } PFN_REQUEST;

_Static_assert(sizeof(PFN_IDENTITY) == 24 && offsetof(PFN_REQUEST, Pages) == 192, "PFN layout (64-bit only)");

enum { LIST_ZERO, LIST_FREE, LIST_STANDBY, LIST_MODIFIED, LIST_MODIFIED_NOWRITE, LIST_BAD, LIST_ACTIVE, LIST_TRANSITION };
#define BATCH_PAGES 32768
#define MIN_TOLERANCE 8192 // 32 MB

const SIZE_T g_FragOrderPages[FRAG_ORDERS] = { 16, 64, 256, 512 };

static LONG WINAPI RealQuery(ULONG infoClass, PVOID data, ULONG length, PULONG returned) {
    pfnNtQuerySystemInformation fn = (pfnNtQuerySystemInformation)(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    return fn ? fn(infoClass, data, length, returned) : NT_NOT_IMPLEMENTED;
}

static LONG WINAPI RealSet(ULONG infoClass, PVOID data, ULONG length) {
    pfnNtSetSystemInformation fn = (pfnNtSetSystemInformation)(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetSystemInformation");
    return fn ? fn(infoClass, data, length) : NT_NOT_IMPLEMENTED;
}

static BOOL EnableTokenPrivilege(HANDLE hToken, const WCHAR* name) {
    TOKEN_PRIVILEGES tp = {0};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    // 權杖沒有該權限時 AdjustTokenPrivileges 仍回傳成功，必須檢查 GetLastError
    return LookupPrivilegeValueW(NULL, name, &tp.Privileges[0].Luid) &&
           AdjustTokenPrivileges(hToken, FALSE, &tp, 0, NULL, NULL) && GetLastError() == ERROR_SUCCESS;
}

// 只在目前執行緒啟用權限，不影響程式其他部分；成功後必須呼叫 RevertToSelf
static BOOL RealBeginPrivileged(void) {
    HANDLE hToken;
    if (!ImpersonateSelf(SecurityImpersonation)) return FALSE;
    BOOL ok = OpenThreadToken(GetCurrentThread(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, TRUE, &hToken);
    if (ok) {
        ok = EnableTokenPrivilege(hToken, L"SeProfileSingleProcessPrivilege");
        if (ok) EnableTokenPrivilege(hToken, L"SeDebugPrivilege"); // 部分版本查詢頁面時需要
        CloseHandle(hToken);
    }
    if (!ok) RevertToSelf();
    return ok;
}

// 以指標呼叫，測試時可替換成模擬資料
static pfnNtQuerySystemInformation g_Query = RealQuery;
static pfnNtSetSystemInformation g_Set = RealSet;
static BOOL (*g_BeginPrivileged)(void) = RealBeginPrivileged;

BOOL BeginThreadPrivileges(void) { return g_BeginPrivileged(); }

static LONG QuerySuperfetch(ULONG infoClass, PVOID data, ULONG length, ULONG* returned) {
    SUPERFETCH_INFO info = { SUPERFETCH_VERSION, SUPERFETCH_MAGIC, infoClass, data, length };
    return g_Query(SystemSuperfetchInformation, &info, sizeof(info), returned);
}

// 取得實體記憶體範圍，先試新版格式再試舊版；成功時由呼叫端 free
static MEMORY_RANGE* QueryRanges(SIZE_T* count, LONG* status) {
    *status = NT_NOT_IMPLEMENTED;
    for (ULONG version = 2; version >= 1; version--) {
        ULONG size = 4096;
        for (int attempt = 0; attempt < 5; attempt++) {
            BYTE* buffer = calloc(1, size);
            if (!buffer) return NULL;
            ULONG returned = 0;
            *(ULONG*)buffer = version;
            *status = QuerySuperfetch(SuperfetchMemoryRangesQuery, buffer, size, &returned);
            if (*status >= 0) {
                SIZE_T header = version == 2 ? offsetof(RANGE_INFO_V2, Ranges) : offsetof(RANGE_INFO_V1, Ranges);
                SIZE_T n = version == 2 ? ((RANGE_INFO_V2*)buffer)->RangeCount : ((RANGE_INFO_V1*)buffer)->RangeCount;
                if (n > 0 && n <= (size - header) / sizeof(MEMORY_RANGE)) {
                    memmove(buffer, buffer + header, n * sizeof(MEMORY_RANGE));
                    *count = n;
                    return (MEMORY_RANGE*)buffer;
                }
                free(buffer);
                break;
            }
            free(buffer);
            if (*status != NT_BUFFER_TOO_SMALL && *status != NT_LENGTH_MISMATCH) break;
            size = returned > size ? returned + 1024 : size * 4;
        }
    }
    return NULL;
}

// 分析一段連續的實體範圍；state 每頁一個位元組：低 3 位為清單，高 4 位為用途
static void AnalyzeRange(FragSummary* s, FragBlock* blocks, SIZE_T* blockCount, ULONG_PTR basePfn, const BYTE* state, SIZE_T count) {
    ULONGLONG run = 0;
    for (SIZE_T i = 0; i < count; i++) {
        int list = state[i] & 7;
        if (list == LIST_STANDBY) s->standbyPages++;
        if (list <= LIST_FREE) {
            s->freePages++;
            if (++run > s->longestRun) s->longestRun = run;
        } else {
            run = 0;
        }
    }
    s->totalPages += count;

    // 以實體位址對齊，不是以範圍起點對齊
    for (int o = 0; o < FRAG_ORDERS; o++) {
        SIZE_T unit = g_FragOrderPages[o];
        for (SIZE_T u = (unit - basePfn % unit) % unit; u + unit <= count; u += unit) {
            BOOL allFree = TRUE, allAvail = TRUE;
            for (SIZE_T i = u; i < u + unit && allAvail; i++) {
                int list = state[i] & 7;
                if (list > LIST_FREE) allFree = FALSE;
                if (list > LIST_STANDBY) allAvail = FALSE;
            }
            if (allAvail) {
                s->contiguousAvail[o] += unit;
                if (allFree) s->contiguousFree[o] += unit;
            }
        }
    }

    for (SIZE_T b = (FRAG_PAGES_PER_BLOCK - basePfn % FRAG_PAGES_PER_BLOCK) % FRAG_PAGES_PER_BLOCK;
         b + FRAG_PAGES_PER_BLOCK <= count; b += FRAG_PAGES_PER_BLOCK) {
        FragBlock* block = &blocks[(*blockCount)++];
        ZeroMemory(block, sizeof(*block));
        for (SIZE_T i = b; i < b + FRAG_PAGES_PER_BLOCK; i++) {
            int list = state[i] & 7, use = state[i] >> 4;
            if (list <= LIST_FREE) block->freePages++;
            else if (list == LIST_STANDBY) block->standbyPages++;
            // 行程私有、對應檔案、分頁檔對應、中繼檔案屬於行程或檔案，其餘為核心與驅動程式
            else if (list != LIST_BAD && (use <= 2 || use == 8)) block->userPages++;
            else block->kernelPages++;
        }
    }
}

// 掃描期間系統仍在運作，容許 10% 的差異，但至少 minimum 頁
static BOOL Matches(ULONGLONG scanned, ULONGLONG expected, ULONGLONG minimum) {
    ULONGLONG tolerance = max(expected / 10, minimum);
    return scanned + tolerance >= expected && scanned <= expected + tolerance;
}

static void ScanPrivileged(FragSummary* s, FragMap** mapOut) {
    SIZE_T rangeCount = 0, totalPages = 0, largest = 0;
    MEMORY_RANGE* ranges = QueryRanges(&rangeCount, &s->status);
    if (!ranges) {
        s->error = s->status == NT_PRIVILEGE_NOT_HELD ? FRAG_NO_PRIVILEGE : FRAG_UNSUPPORTED;
        return;
    }
    // 合併相鄰範圍，避免切斷連續區
    SIZE_T merged = 0;
    for (SIZE_T r = 0; r < rangeCount; r++) {
        if (merged > 0 && ranges[merged - 1].BasePfn + ranges[merged - 1].PageCount == ranges[r].BasePfn) {
            ranges[merged - 1].PageCount += ranges[r].PageCount;
        } else {
            ranges[merged++] = ranges[r];
        }
    }
    for (SIZE_T r = 0; r < merged; r++) {
        totalPages += ranges[r].PageCount;
        if (ranges[r].PageCount > largest) largest = ranges[r].PageCount;
    }

    // 先與公開的實體記憶體總量比對，也避免依照錯誤的範圍配置大量記憶體
    MEMORYSTATUSEX mem = {0};
    mem.dwLength = sizeof(mem);
    GlobalMemoryStatusEx(&mem);
    if (!Matches(totalPages, mem.ullTotalPhys / 4096, MIN_TOLERANCE)) {
        s->error = FRAG_MISMATCH;
        free(ranges);
        return;
    }

    BYTE* state = malloc(largest);
    PFN_REQUEST* req = malloc(offsetof(PFN_REQUEST, Pages) + BATCH_PAGES * sizeof(PFN_IDENTITY));
    FragMap* map = malloc(sizeof(FragMap) + (totalPages / FRAG_PAGES_PER_BLOCK) * sizeof(FragBlock));
    if (!state || !req || !map) s->error = FRAG_NO_MEMORY;
    else map->blockCount = 0;

    for (SIZE_T r = 0; r < merged && s->error == FRAG_OK; r++) {
        ULONG_PTR base = ranges[r].BasePfn;
        for (SIZE_T done = 0; done < ranges[r].PageCount && s->error == FRAG_OK; ) {
            SIZE_T n = min(ranges[r].PageCount - done, (SIZE_T)BATCH_PAGES);
            ULONG size = (ULONG)(offsetof(PFN_REQUEST, Pages) + n * sizeof(PFN_IDENTITY)), returned = 0;
            ZeroMemory(req, size);
            req->Version = 1;
            req->RequestFlags = 1; // 同時取得核心的清單統計
            req->PfnCount = n;
            for (SIZE_T i = 0; i < n; i++) req->Pages[i].PageFrameIndex = base + done + i;
            s->status = QuerySuperfetch(SuperfetchPfnQuery, req, size, &returned);
            if (s->status < 0) {
                s->error = s->status == NT_PRIVILEGE_NOT_HELD ? FRAG_NO_PRIVILEGE : FRAG_UNSUPPORTED;
                break;
            }
            for (SIZE_T i = 0; i < n; i++) {
                if (req->Pages[i].PageFrameIndex != base + done + i) s->error = FRAG_MISMATCH;
                state[done + i] = (BYTE)(req->Pages[i].ListDescription | (req->Pages[i].UseDescription << 4));
            }
            s->kernelFree = req->MemInfo[0] + req->MemInfo[1];
            s->kernelStandby = 0;
            for (int i = 5; i <= 12; i++) s->kernelStandby += req->MemInfo[i];
            done += n;
        }
        if (s->error == FRAG_OK) AnalyzeRange(s, map->blocks, &map->blockCount, base, state, ranges[r].PageCount);
    }
    // 連續空間與碎片率只由空閒頁面計算，因此嚴格比對。
    // 待命只影響「釋放後上限」；實測逐頁統計固定比核心清單多數十 MB，待命很少時不能只看比例，
    // 所以容許值至少為總記憶體的 1%。
    if (s->error == FRAG_OK && (!Matches(s->freePages, s->kernelFree, MIN_TOLERANCE) ||
                                !Matches(s->standbyPages, s->kernelStandby, max(totalPages / 100, (SIZE_T)MIN_TOLERANCE)))) {
        s->error = FRAG_MISMATCH;
    }

    free(ranges);
    free(state);
    free(req);
    if (s->error == FRAG_OK && mapOut) {
        map->summary = *s;
        *mapOut = map;
    } else {
        free(map);
    }
}

void FragScan(FragSummary* summary, FragMap** map) {
    ZeroMemory(summary, sizeof(*summary));
    if (map) *map = NULL;
    if (!g_BeginPrivileged()) {
        summary->error = FRAG_NO_PRIVILEGE;
        return;
    }
    ScanPrivileged(summary, map);
    RevertToSelf();
}

BOOL FragPurgeStandby(LONG* status) {
    *status = NT_PRIVILEGE_NOT_HELD;
    if (!g_BeginPrivileged()) return FALSE;
    ULONG command = MemoryPurgeStandbyList;
    *status = g_Set(SystemMemoryListInformation, &command, sizeof(command));
    RevertToSelf();
    return *status >= 0;
}

const WCHAR* FragErrorText(int error) {
    switch (error) {
        case FRAG_OK: return L"正常";
        case FRAG_NOT_SCANNED: return L"未掃描";
        case FRAG_NO_PRIVILEGE: return L"權限不足";
        case FRAG_MISMATCH: return L"數據不符";
        case FRAG_NO_MEMORY: return L"記憶體不足";
        default: return L"系統不支援";
    }
}

double FragPercent(const FragSummary* summary, int order) {
    if (summary->freePages == 0) return -1.0;
    return 100.0 * (1.0 - (double)summary->contiguousFree[order] / (double)summary->freePages);
}
