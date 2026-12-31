// fragprobe：實體記憶體碎片的唯讀檢測工具
//
// 只呼叫查詢用的 NtQuerySystemInformation 與 PDH，不會清理、搬移或修改任何記憶體。
// 使用的 SuperfetchPfnQuery / SuperfetchMemoryRangesQuery 是未公開介面，結構定義參考
// https://github.com/winsiderss/phnt (ntpfapi.h, ntexapi.h, ntmmapi.h)，不同 Windows 版本可能不相容，
// 因此最後會與公開的效能計數器交叉比對。需要系統管理員權限，僅支援 64 位元。
//
// 用法：fragprobe.exe [--no-pause] [--selftest]
#include <windows.h>
#include <pdh.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define PAGES_PER_BLOCK 512 // 512 x 4 KB = 2 MB
#define BATCH_PAGES 32768

// ---- 未公開介面的結構 ----
#define SystemSuperfetchInformation 79
#define SUPERFETCH_VERSION 45
#define SUPERFETCH_MAGIC 0x6B756843 // 'kuhC'
#define SuperfetchPfnQuery 6
#define SuperfetchMemoryRangesQuery 17
#define STATUS_BUFFER_TOO_SMALL_ ((LONG)0xC0000023)
#define STATUS_INFO_LENGTH_MISMATCH_ ((LONG)0xC0000004)

typedef LONG (WINAPI *pfnNtQuerySystemInformation)(ULONG, PVOID, ULONG, PULONG);

typedef struct { ULONG Version, Magic; ULONG InfoClass; PVOID Data; ULONG Length; } SUPERFETCH_INFO;
typedef struct { ULONG_PTR BasePfn, PageCount; } MEMORY_RANGE;
typedef struct { ULONG Version, RangeCount; MEMORY_RANGE Ranges[1]; } RANGE_INFO_V1;
typedef struct { ULONG Version, Flags; SIZE_T RangeCount; MEMORY_RANGE Ranges[1]; } RANGE_INFO_V2;
typedef struct {
    ULONGLONG UseDescription : 4;
    ULONGLONG ListDescription : 3;
    ULONGLONG Other : 57;
    ULONG_PTR PageFrameIndex;
    ULONG_PTR Detail; // 位址或檔案識別資訊，本工具不讀取也不輸出
} PFN_IDENTITY;
typedef struct { ULONG Version, RequestFlags; SIZE_T PfnCount; SIZE_T MemInfo[22]; PFN_IDENTITY Pages[1]; } PFN_REQUEST;

_Static_assert(sizeof(PFN_IDENTITY) == 24, "PFN_IDENTITY layout");
_Static_assert(offsetof(PFN_REQUEST, Pages) == 192, "PFN_REQUEST layout");
_Static_assert(offsetof(RANGE_INFO_V2, Ranges) == 16, "RANGE_INFO_V2 layout");

// ListDescription
enum { LIST_ZERO, LIST_FREE, LIST_STANDBY, LIST_MODIFIED, LIST_MODIFIED_NOWRITE, LIST_BAD, LIST_ACTIVE, LIST_TRANSITION };
// UseDescription 中屬於使用者行程或檔案、理論上可被清理的類型：行程私有、對應檔案、分頁檔對應、中繼檔案
#define IS_RECLAIMABLE_USE(u) ((u) == 0 || (u) == 1 || (u) == 2 || (u) == 8)

// ---- 分析結果 ----
#define RUN_BUCKETS 7
#define ORDERS 4
static const SIZE_T g_OrderPages[ORDERS] = { 16, 64, 256, 512 }; // 64 KB、256 KB、1 MB、2 MB
typedef struct {
    ULONGLONG pages;
    ULONGLONG list[8];
    ULONGLONG blocks;            // 完整落在記憶體範圍內的 2 MB 區塊
    ULONGLONG blocksFree;        // 512 頁全部空閒
    ULONGLONG blocksStandby;     // 只有空閒與待命：釋放待命快取即可成為完整區塊
    ULONGLONG blocksUser;        // 其餘為使用者行程或檔案的頁面：清理行程後才有機會
    ULONGLONG blocksKernel;      // 含有核心、驅動程式等無法由程式清理的頁面
    ULONGLONG longestRun;        // 最長的連續空閒頁數
    ULONGLONG runPages[RUN_BUCKETS]; // 依連續長度分組的空閒頁數
    ULONGLONG use[16][8];            // [用途][清單] 的頁數
    ULONGLONG blocksWithUse[16];     // 含有該用途「使用中」頁面的 2 MB 區塊數
    ULONGLONG blocksOnlyUse[16];     // 無法清理的原因只有該用途的區塊數
    ULONGLONG kernelPageBuckets[5];  // 無法清理的區塊中，核心頁面數的分布
    ULONGLONG unitFree[ORDERS];      // 各種大小中，完整空閒的對齊單位所含頁數
    ULONGLONG unitAvail[ORDERS];     // 同上，但把待命頁面也視為可用
} ANALYSIS;

static const WCHAR* g_BucketNames[RUN_BUCKETS] = {
    L"4 KB (單頁)", L"8 - 60 KB", L"64 - 252 KB", L"256 KB - 1 MB", L"1 - 2 MB", L"2 - 16 MB", L"16 MB 以上"
};

static const WCHAR* g_UseNames[16] = {
    L"行程私有", L"對應檔案", L"分頁檔對應", L"分頁表", L"分頁集區", L"非分頁集區", L"系統 PTE", L"工作階段私有",
    L"中繼檔案", L"AWE", L"驅動程式鎖定", L"核心堆疊", L"未知 12", L"未知 13", L"未知 14", L"未知 15"
};

static void CloseRun(ANALYSIS* a, ULONGLONG run) {
    if (run == 0) return;
    if (run > a->longestRun) a->longestRun = run;
    int b = run < 2 ? 0 : run < 16 ? 1 : run < 64 ? 2 : run < 256 ? 3 : run < 512 ? 4 : run < 4096 ? 5 : 6;
    a->runPages[b] += run;
}

// 分析一段連續的實體範圍；state 每頁一個位元組：低 3 位為清單，高 4 位為用途
static void AnalyzeRange(ANALYSIS* a, ULONG_PTR basePfn, const BYTE* state, SIZE_T count) {
    ULONGLONG run = 0;
    for (SIZE_T i = 0; i < count; i++) {
        int list = state[i] & 7;
        a->list[list]++;
        a->use[state[i] >> 4][list]++;
        if (list == LIST_ZERO || list == LIST_FREE) run++;
        else { CloseRun(a, run); run = 0; }
    }
    CloseRun(a, run);
    a->pages += count;

    // 各種大小的完整空閒單位
    for (int o = 0; o < ORDERS; o++) {
        SIZE_T unit = g_OrderPages[o];
        for (SIZE_T u = (unit - basePfn % unit) % unit; u + unit <= count; u += unit) {
            BOOL allFree = TRUE, allAvail = TRUE;
            for (SIZE_T i = u; i < u + unit && allAvail; i++) {
                int list = state[i] & 7;
                if (list > LIST_FREE) allFree = FALSE;
                if (list > LIST_STANDBY) allAvail = FALSE;
            }
            if (allAvail) {
                a->unitAvail[o] += unit;
                if (allFree) a->unitFree[o] += unit;
            }
        }
    }

    // 2 MB 區塊以實體位址對齊，不是以範圍起點對齊
    SIZE_T first = (PAGES_PER_BLOCK - basePfn % PAGES_PER_BLOCK) % PAGES_PER_BLOCK;
    for (SIZE_T b = first; b + PAGES_PER_BLOCK <= count; b += PAGES_PER_BLOCK) {
        BOOL standby = FALSE, user = FALSE;
        int kernel = 0;
        ULONG useMask = 0, kernelMask = 0;
        for (SIZE_T i = b; i < b + PAGES_PER_BLOCK; i++) {
            int list = state[i] & 7, use = state[i] >> 4;
            if (list == LIST_ZERO || list == LIST_FREE) continue;
            if (list == LIST_STANDBY) { standby = TRUE; continue; }
            useMask |= 1u << use;
            if (list != LIST_BAD && IS_RECLAIMABLE_USE(use)) user = TRUE;
            else { kernel++; kernelMask |= 1u << use; }
        }
        a->blocks++;
        for (int u = 0; u < 16; u++) {
            if (useMask & (1u << u)) a->blocksWithUse[u]++;
            if (kernelMask == (1u << u)) a->blocksOnlyUse[u]++;
        }
        if (kernel) a->kernelPageBuckets[kernel <= 1 ? 0 : kernel <= 8 ? 1 : kernel <= 64 ? 2 : kernel < 512 ? 3 : 4]++;
        if (kernel) a->blocksKernel++;
        else if (user) a->blocksUser++;
        else if (standby) a->blocksStandby++;
        else a->blocksFree++;
    }
}

static ULONGLONG FreePages(const ANALYSIS* a) { return a->list[LIST_ZERO] + a->list[LIST_FREE]; }

// 碎片率：空閒頁面中，不屬於任何完整空閒 2 MB 區塊的比例
static double Fragmentation(const ANALYSIS* a) {
    ULONGLONG freePages = FreePages(a);
    return freePages ? 100.0 * (1.0 - (double)(a->blocksFree * PAGES_PER_BLOCK) / (double)freePages) : 0.0;
}

// ---- 輸出：主控台與報告檔 ----
static HANDLE g_Report = INVALID_HANDLE_VALUE;

static void Out(const WCHAR* fmt, ...) {
    WCHAR text[1024];
    char utf8[4096];
    va_list args;
    va_start(args, fmt);
    int len = _vsnwprintf(text, 1023, fmt, args);
    va_end(args);
    if (len < 0) len = 1023;
    text[len] = 0;

    DWORD mode, written;
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, len, utf8, sizeof(utf8), NULL, NULL);
    if (GetConsoleMode(hOut, &mode)) WriteConsoleW(hOut, text, len, &written, NULL);
    else WriteFile(hOut, utf8, bytes, &written, NULL);
    if (g_Report != INVALID_HANDLE_VALUE) WriteFile(g_Report, utf8, bytes, &written, NULL);
}

static void OpenReport(void) {
    WCHAR path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, path, MAX_PATH);
    WCHAR* slash = (len > 0 && len < MAX_PATH) ? wcsrchr(path, L'\\') : NULL;
    if (!slash || (slash - path) + 24 >= MAX_PATH) return;
    wcscpy(slash + 1, L"fragprobe_report.txt");
    g_Report = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

static double MB(ULONGLONG pages) { return (double)pages * 4096.0 / (1024.0 * 1024.0); }

// ---- 查詢 ----
static pfnNtQuerySystemInformation g_NtQuery;

static BOOL EnablePrivilege(const WCHAR* name) {
    HANDLE hToken;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken)) return FALSE;
    TOKEN_PRIVILEGES tp = {0};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    BOOL ok = LookupPrivilegeValueW(NULL, name, &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(hToken, FALSE, &tp, 0, NULL, NULL) && GetLastError() == ERROR_SUCCESS;
    CloseHandle(hToken);
    return ok;
}

static LONG QuerySuperfetch(ULONG infoClass, PVOID data, ULONG length, ULONG* returned) {
    SUPERFETCH_INFO info = { SUPERFETCH_VERSION, SUPERFETCH_MAGIC, infoClass, data, length };
    return g_NtQuery(SystemSuperfetchInformation, &info, sizeof(info), returned);
}

// 取得實體記憶體範圍，先試新版格式再試舊版；成功時由呼叫端 free
static MEMORY_RANGE* QueryRanges(SIZE_T* count, LONG* status) {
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
            if (*status != STATUS_BUFFER_TOO_SMALL_ && *status != STATUS_INFO_LENGTH_MISMATCH_) break;
            size = returned > size ? returned + 1024 : size * 4;
        }
    }
    return NULL;
}

// 查詢一段範圍內每一頁的狀態；mismatches 計算回傳頁碼與要求不符的次數
static LONG QueryStates(ULONG_PTR basePfn, SIZE_T count, BYTE* state, PFN_REQUEST* req, ULONGLONG* mismatches, SIZE_T memInfo[22]) {
    for (SIZE_T done = 0; done < count; ) {
        SIZE_T n = count - done < BATCH_PAGES ? count - done : BATCH_PAGES;
        ULONG size = (ULONG)(offsetof(PFN_REQUEST, Pages) + n * sizeof(PFN_IDENTITY));
        ZeroMemory(req, size);
        req->Version = 1;
        req->RequestFlags = 1;
        req->PfnCount = n;
        for (SIZE_T i = 0; i < n; i++) req->Pages[i].PageFrameIndex = basePfn + done + i;
        ULONG returned = 0;
        LONG status = QuerySuperfetch(SuperfetchPfnQuery, req, size, &returned);
        if (status < 0) return status;
        for (SIZE_T i = 0; i < n; i++) {
            if (req->Pages[i].PageFrameIndex != basePfn + done + i) (*mismatches)++;
            state[done + i] = (BYTE)(req->Pages[i].ListDescription | (req->Pages[i].UseDescription << 4));
        }
        memcpy(memInfo, req->MemInfo, sizeof(req->MemInfo));
        done += n;
    }
    return 0;
}

// 公開效能計數器的數值 (頁數)，作為對照
static BOOL ReadPublicCounters(ULONGLONG* freePages, ULONGLONG* standby, ULONGLONG* modified) {
    static const WCHAR* paths[5] = {
        L"\\Memory\\Free & Zero Page List Bytes", L"\\Memory\\Standby Cache Core Bytes",
        L"\\Memory\\Standby Cache Normal Priority Bytes", L"\\Memory\\Standby Cache Reserve Bytes",
        L"\\Memory\\Modified Page List Bytes"
    };
    PDH_HQUERY query;
    PDH_HCOUNTER counters[5];
    double v[5];
    if (PdhOpenQueryW(NULL, 0, &query) != ERROR_SUCCESS) return FALSE;
    BOOL ok = TRUE;
    for (int i = 0; i < 5 && ok; i++) ok = PdhAddEnglishCounterW(query, paths[i], 0, &counters[i]) == ERROR_SUCCESS;
    ok = ok && PdhCollectQueryData(query) == ERROR_SUCCESS;
    for (int i = 0; i < 5 && ok; i++) {
        PDH_FMT_COUNTERVALUE value;
        ok = PdhGetFormattedCounterValue(counters[i], PDH_FMT_DOUBLE, NULL, &value) == ERROR_SUCCESS;
        if (ok) v[i] = value.doubleValue / 4096.0;
    }
    PdhCloseQuery(query);
    if (ok) {
        *freePages = (ULONGLONG)v[0];
        *standby = (ULONGLONG)(v[1] + v[2] + v[3]);
        *modified = (ULONGLONG)v[4];
    }
    return ok;
}

// 掃描期間系統仍在運作，允許超出前後兩次讀數的範圍，但以該項數值的 10% (至少 32 MB) 為限
static BOOL Compare(const WCHAR* name, ULONGLONG scanned, ULONGLONG before, ULONGLONG after, ULONGLONG kernelCount) {
    ULONGLONG low = before < after ? before : after, high = before < after ? after : before;
    ULONGLONG tolerance = high / 10 > 8192 ? high / 10 : 8192;
    BOOL ok = scanned + tolerance >= low && scanned <= high + tolerance;
    Out(L"  %ls  逐頁 %8.1f   計數器(前/後) %8.1f / %8.1f   核心清單 %8.1f MB   %ls\r\n",
        name, MB(scanned), MB(before), MB(after), MB(kernelCount), ok ? L"相符" : L"不符！");
    return ok;
}

static void PrintAnalysis(const ANALYSIS* a) {
    ULONGLONG freePages = FreePages(a);
    Out(L"\r\n[碎片分析]\r\n");
    Out(L"  空閒記憶體              %9.1f MB\r\n", MB(freePages));
    Out(L"  完整空閒的 2 MB 區塊    %9llu 個 (%.1f MB)\r\n", a->blocksFree, MB(a->blocksFree * PAGES_PER_BLOCK));
    Out(L"  最大連續空閒區          %9.1f MB\r\n", MB(a->longestRun));
    if (freePages) Out(L"  外部碎片率              %9.1f %%\r\n", Fragmentation(a));
    else Out(L"  外部碎片率              無法計算 (沒有空閒頁面)\r\n");

    Out(L"\r\n[空閒頁面的連續長度分布]\r\n");
    for (int i = 0; i < RUN_BUCKETS; i++) {
        Out(L"  %-16ls %9.1f MB  %5.1f %%\r\n", g_BucketNames[i], MB(a->runPages[i]), freePages ? 100.0 * a->runPages[i] / freePages : 0.0);
    }

    ULONGLONG avail = freePages + a->list[LIST_STANDBY];
    static const WCHAR* orderNames[ORDERS] = { L" 64 KB", L"256 KB", L"  1 MB", L"  2 MB" };
    Out(L"\r\n[各種大小的碎片率] 無法組成該大小連續區塊的比例\r\n");
    Out(L"  區塊大小   只算空閒頁面   空閒加待命\r\n");
    for (int o = 0; o < ORDERS; o++) {
        Out(L"  %ls       %6.1f %%      %6.1f %%\r\n", orderNames[o],
            freePages ? 100.0 * (1.0 - (double)a->unitFree[o] / freePages) : 0.0,
            avail ? 100.0 * (1.0 - (double)a->unitAvail[o] / avail) : 0.0);
    }

    double total = a->blocks ? (double)a->blocks : 1.0;
    Out(L"\r\n[2 MB 區塊的優化潛力] 共 %llu 個\r\n", a->blocks);
    Out(L"  已完整空閒                    %7llu 個  %5.1f %%\r\n", a->blocksFree, 100.0 * a->blocksFree / total);
    Out(L"  釋放待命快取後可完整空閒      %7llu 個  %5.1f %%\r\n", a->blocksStandby, 100.0 * a->blocksStandby / total);
    Out(L"  還含有行程或檔案的使用中頁面  %7llu 個  %5.1f %%\r\n", a->blocksUser, 100.0 * a->blocksUser / total);
    Out(L"  含核心或驅動程式頁面，無法清理%7llu 個  %5.1f %%\r\n", a->blocksKernel, 100.0 * a->blocksKernel / total);

    Out(L"\r\n[無法清理的區塊中，核心頁面的數量]\r\n");
    static const WCHAR* names[5] = { L"只有 1 頁", L"2 - 8 頁", L"9 - 64 頁", L"65 - 511 頁", L"整塊 512 頁" };
    for (int i = 0; i < 5; i++) Out(L"  %-12ls %7llu 個\r\n", names[i], a->kernelPageBuckets[i]);

    Out(L"\r\n[頁面用途] 容量為 MB；「影響區塊」為含有該用途使用中頁面的 2 MB 區塊數\r\n");
    Out(L"  代碼    使用中    待命  已修改    轉換中  影響區塊  唯一原因  用途\r\n");
    for (int u = 0; u < 16; u++) {
        const ULONGLONG* p = a->use[u];
        ULONGLONG sum = 0;
        for (int l = LIST_STANDBY; l < 8; l++) sum += p[l];
        if (sum == 0) continue;
        Out(L"  %4d  %8.1f %7.1f %7.1f  %8.1f  %8llu  %8llu  %ls%ls\r\n", u, MB(p[LIST_ACTIVE]), MB(p[LIST_STANDBY]),
            MB(p[LIST_MODIFIED] + p[LIST_MODIFIED_NOWRITE]), MB(p[LIST_TRANSITION]), a->blocksWithUse[u], a->blocksOnlyUse[u],
            g_UseNames[u], IS_RECLAIMABLE_USE(u) ? L"" : L" (無法清理)");
    }
    Out(L"  損壞頁面清單：%llu 頁\r\n", a->list[LIST_BAD]);
}

typedef struct {
    ANALYSIS a;
    ULONGLONG mismatches, elapsed, ranges;
    SIZE_T memInfo[22];
    BOOL haveCounters;
    ULONGLONG before[3], after[3]; // 空閒、待命、已修改
} SCAN;

// 完整掃描一次；成功回傳 0
static int ScanOnce(SCAN* s, const MEMORY_RANGE* ranges, SIZE_T rangeCount, PFN_REQUEST* req) {
    ZeroMemory(s, sizeof(*s));
    s->haveCounters = ReadPublicCounters(&s->before[0], &s->before[1], &s->before[2]);
    ULONGLONG start = GetTickCount64();
    for (SIZE_T r = 0; r < rangeCount; ) {
        // 相鄰的範圍合併後再分析，避免切斷連續區
        ULONG_PTR base = ranges[r].BasePfn;
        SIZE_T count = ranges[r].PageCount;
        for (r++; r < rangeCount && ranges[r].BasePfn == base + count; r++) count += ranges[r].PageCount;
        s->ranges++;
        BYTE* state = malloc(count ? count : 1);
        if (!state) { Out(L"\r\n結果：記憶體不足，無法掃描\r\n"); return 2; }
        LONG status = QueryStates(base, count, state, req, &s->mismatches, s->memInfo);
        if (status >= 0) AnalyzeRange(&s->a, base, state, count);
        free(state);
        if (status < 0) { Out(L"\r\n結果：無法讀取頁面狀態 (NTSTATUS 0x%08lX)\r\n", (ULONG)status); return 2; }
    }
    s->elapsed = GetTickCount64() - start;
    s->haveCounters = s->haveCounters && ReadPublicCounters(&s->after[0], &s->after[1], &s->after[2]);
    return 0;
}

static int Probe(void) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    Out(L"實體記憶體碎片檢測 (唯讀)  %04d-%02d-%02d %02d:%02d:%02d\r\n\r\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    g_NtQuery = (pfnNtQuerySystemInformation)(void*)GetProcAddress(ntdll, "NtQuerySystemInformation");
    if (!g_NtQuery) { Out(L"結果：不支援 (找不到 NtQuerySystemInformation)\r\n"); return 2; }

    BOOL profile = EnablePrivilege(L"SeProfileSingleProcessPrivilege");
    BOOL debug = EnablePrivilege(L"SeDebugPrivilege");
    Out(L"[權限] SeProfileSingleProcess：%ls   SeDebug：%ls\r\n", profile ? L"已啟用" : L"無", debug ? L"已啟用" : L"無");
    if (!profile) { Out(L"\r\n結果：權限不足，請以系統管理員身分執行。\r\n"); return 1; }

    LONG status = 0;
    SIZE_T rangeCount = 0;
    MEMORY_RANGE* ranges = QueryRanges(&rangeCount, &status);
    if (!ranges) { Out(L"\r\n結果：無法取得實體記憶體範圍 (NTSTATUS 0x%08lX)\r\n", (ULONG)status); return 2; }

    PFN_REQUEST* req = malloc(offsetof(PFN_REQUEST, Pages) + BATCH_PAGES * sizeof(PFN_IDENTITY));
    static SCAN s;
    BOOL trusted = TRUE;
    int result = req ? 0 : 2;
    MEMORYSTATUSEX mem = {0};
    mem.dwLength = sizeof(mem);
    GlobalMemoryStatusEx(&mem);

    // 掃描三次，確認數值穩定；詳細分析使用最後一次
    for (int round = 1; round <= 3 && result == 0; round++) {
        if (round > 1) Sleep(1000);
        result = ScanOnce(&s, ranges, rangeCount, req);
        if (result != 0) break;
        const SIZE_T* k = s.memInfo; // 0 歸零、1 空閒、2 已修改、3 已修改不寫入、5-12 各優先權的待命
        ULONGLONG kernelStandby = 0;
        for (int i = 5; i <= 12; i++) kernelStandby += k[i];
        Out(L"\r\n[第 %d 次掃描] %llu 頁 (%.1f MB)，%llu 段範圍，%llu ms，頁碼不符 %llu，單位 MB\r\n",
            round, s.a.pages, MB(s.a.pages), s.ranges, s.elapsed, s.mismatches);
        trusted &= s.mismatches == 0 && s.haveCounters && s.a.pages == mem.ullTotalPhys / 4096;
        trusted &= Compare(L"空閒  ", FreePages(&s.a), s.before[0], s.after[0], k[0] + k[1]);
        trusted &= Compare(L"待命  ", s.a.list[LIST_STANDBY], s.before[1], s.after[1], kernelStandby);
        trusted &= Compare(L"已修改", s.a.list[LIST_MODIFIED], s.before[2], s.after[2], k[2]);
        Out(L"  其他    已修改不寫入 %.1f (核心清單 %.1f)   轉換中 %.1f   使用中 %.1f\r\n", MB(s.a.list[LIST_MODIFIED_NOWRITE]), MB(k[3]),
            MB(s.a.list[LIST_TRANSITION]), MB(s.a.list[LIST_ACTIVE]));
    }
    free(req);
    free(ranges);
    if (result != 0) return result;

    PrintAnalysis(&s.a);
    Out(L"\r\n結果：%ls\r\n", trusted ? L"可行，頁面資料可讀取且與公開數據相符。" : L"可讀取，但有項目與公開數據不符，須先查明原因。");
    return trusted ? 0 : 3;
}

// ---- 分析邏輯自我測試 (合成資料，不需要權限) ----
static int g_Failures = 0;
static void Check(const WCHAR* name, BOOL ok) {
    Out(L"%ls %ls\r\n", ok ? L"PASS" : L"FAIL", name);
    if (!ok) g_Failures++;
}

static int SelfTest(void) {
    static BYTE s[2048];
    ANALYSIS a = {0};
    memset(s, LIST_FREE, sizeof(s));
    AnalyzeRange(&a, 0, s, 2048);
    Check(L"全部空閒：4 個區塊、碎片率 0%", a.blocksFree == 4 && Fragmentation(&a) == 0.0 && a.longestRun == 2048);

    ZeroMemory(&a, sizeof(a));
    AnalyzeRange(&a, 100, s, 1024); // 對齊後只剩一個完整區塊
    Check(L"未對齊的範圍以實體位址對齊", a.blocks == 1 && a.blocksFree == 1 && Fragmentation(&a) == 50.0);

    ZeroMemory(&a, sizeof(a));
    for (int i = 0; i < 2048; i++) s[i] = i % 2 ? LIST_ZERO : LIST_ACTIVE;
    AnalyzeRange(&a, 0, s, 2048);
    Check(L"棋盤狀：碎片率 100%、全為單頁", Fragmentation(&a) == 100.0 && a.longestRun == 1 && a.runPages[0] == 1024 && a.blocksUser == 4);

    ZeroMemory(&a, sizeof(a));
    memset(s, LIST_FREE, sizeof(s));
    s[5] = LIST_STANDBY;                 // 區塊 0：待命
    s[600] = LIST_ACTIVE;                // 區塊 1：行程私有
    s[1100] = LIST_ACTIVE | (5 << 4);    // 區塊 2：非分頁集區
    s[1101] = LIST_STANDBY;
    AnalyzeRange(&a, 0, s, 2048);
    Check(L"區塊分類：待命、使用者、核心、空閒各一", a.blocksStandby == 1 && a.blocksUser == 1 && a.blocksKernel == 1 && a.blocksFree == 1);
    Check(L"用途統計：唯一原因為非分頁集區", a.blocksWithUse[0] == 1 && a.blocksWithUse[5] == 1 && a.blocksOnlyUse[5] == 1 && a.kernelPageBuckets[0] == 1);
    Check(L"2 MB：空閒 1 個單位，加待命為 2 個", a.unitFree[3] == 512 && a.unitAvail[3] == 1024);
    Check(L"64 KB：每個髒頁只影響所在單位", a.unitFree[0] == 2048 - 3 * 16 && a.unitAvail[0] == 2048 - 2 * 16);
    ULONGLONG sum = 0;
    for (int i = 0; i < RUN_BUCKETS; i++) sum += a.runPages[i];
    Check(L"長度分布總和等於空閒頁數", sum == FreePages(&a) && sum == 2044);

    ZeroMemory(&a, sizeof(a));
    memset(s, LIST_ACTIVE, sizeof(s));
    AnalyzeRange(&a, 0, s, 2048);
    Check(L"沒有空閒頁面時不會除以零", FreePages(&a) == 0 && Fragmentation(&a) == 0.0);
    return g_Failures;
}

int main(int argc, char** argv) {
    BOOL pause = TRUE, selftest = FALSE;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-pause") == 0) pause = FALSE;
        if (strcmp(argv[i], "--selftest") == 0) selftest = TRUE;
    }
    if (selftest) return SelfTest();

    OpenReport();
    int result = Probe();
    if (g_Report != INVALID_HANDLE_VALUE) {
        CloseHandle(g_Report);
        g_Report = INVALID_HANDLE_VALUE;
        Out(L"\r\n報告已存成 fragprobe_report.txt (與本程式同一資料夾)\r\n");
    }
    if (pause) {
        Out(L"按 Enter 結束...");
        getchar();
    }
    return result;
}
