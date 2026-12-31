#include "optimizer.h"
#include <tlhelp32.h>
#include <psapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <shlwapi.h>
#include <stdio.h>
#include <stdlib.h>

// 全域白名單狀態
static WCHAR g_Whitelist[64][MAX_PATH] = {0};
static int g_WhitelistCount = 0;

// 宣告動態載入的 IsProcessCritical 函數指標
typedef BOOL (WINAPI *pfnIsProcessCritical)(HANDLE, PBOOL);

// 判斷行程是否為核心關鍵行程
static BOOL CheckIfProcessIsCritical(HANDLE hProcess) {
    static pfnIsProcessCritical pIsCritical = NULL;
    static BOOL resolved = FALSE;
    if (!resolved) {
        HMODULE hKernel = GetModuleHandleW(L"kernel32.dll");
        if (hKernel) pIsCritical = (pfnIsProcessCritical)(void*)GetProcAddress(hKernel, "IsProcessCritical");
        resolved = TRUE;
    }

    BOOL isCritical = FALSE;
    if (pIsCritical) pIsCritical(hProcess, &isCritical);
    return isCritical;
}

// 獲取系統記憶體詳細資訊
BOOL GetSystemMemoryStats(MemoryStats* stats) {
    if (!stats) return FALSE;

    // 獲取實體與虛擬記憶體狀態
    MEMORYSTATUSEX statex;
    statex.dwLength = sizeof(statex);
    if (!GlobalMemoryStatusEx(&statex)) {
        return FALSE;
    }

    stats->totalPhys = statex.ullTotalPhys;
    stats->availPhys = statex.ullAvailPhys;
    stats->totalPageFile = statex.ullTotalPageFile;
    stats->availPageFile = statex.ullAvailPageFile;
    stats->memoryLoad = statex.dwMemoryLoad;

    return TRUE;
}

// 效能計數器索引
enum { CTR_STANDBY_CORE, CTR_STANDBY_NORMAL, CTR_STANDBY_RESERVE, CTR_MODIFIED, CTR_FREE, CTR_PAGE_READS, CTR_COUNT };

static PDH_HQUERY g_PdhQuery = NULL;
static PDH_HCOUNTER g_PdhCounters[CTR_COUNT] = {0};
static BOOL g_PdhInitialized = FALSE;

static void InitMemoryCounters() {
    static const WCHAR* paths[CTR_COUNT] = {
        L"\\Memory\\Standby Cache Core Bytes",
        L"\\Memory\\Standby Cache Normal Priority Bytes",
        L"\\Memory\\Standby Cache Reserve Bytes",
        L"\\Memory\\Modified Page List Bytes",
        L"\\Memory\\Free & Zero Page List Bytes",
        L"\\Memory\\Page Reads/sec"
    };
    g_PdhInitialized = TRUE; // 失敗時不每秒重試，UI 會顯示無法取得
    if (PdhOpenQueryW(NULL, 0, &g_PdhQuery) != ERROR_SUCCESS) {
        g_PdhQuery = NULL;
        return;
    }
    for (int i = 0; i < CTR_COUNT; i++) {
        // 使用英文名稱版本，中文版 Windows 也能找到計數器
        if (PdhAddEnglishCounterW(g_PdhQuery, paths[i], 0, &g_PdhCounters[i]) != ERROR_SUCCESS) {
            g_PdhCounters[i] = NULL;
        }
    }
}

static BOOL ReadCounter(int index, double* value) {
    PDH_FMT_COUNTERVALUE v;
    if (!g_PdhCounters[index]) return FALSE;
    if (PdhGetFormattedCounterValue(g_PdhCounters[index], PDH_FMT_DOUBLE, NULL, &v) != ERROR_SUCCESS) return FALSE;
    if (v.CStatus != PDH_CSTATUS_VALID_DATA && v.CStatus != PDH_CSTATUS_NEW_DATA) return FALSE;
    *value = v.doubleValue;
    return TRUE;
}

void SampleMemoryCounters(MemoryCounters* counters) {
    if (!counters) return;
    ZeroMemory(counters, sizeof(*counters));
    if (!g_PdhInitialized) InitMemoryCounters();
    if (!g_PdhQuery || PdhCollectQueryData(g_PdhQuery) != ERROR_SUCCESS) return;

    double core, normal, reserve, modified, freeZero;
    if (ReadCounter(CTR_STANDBY_CORE, &core) && ReadCounter(CTR_STANDBY_NORMAL, &normal) &&
        ReadCounter(CTR_STANDBY_RESERVE, &reserve) && ReadCounter(CTR_MODIFIED, &modified) &&
        ReadCounter(CTR_FREE, &freeZero)) {
        counters->standbyBytes = (ULONGLONG)(core + normal + reserve);
        counters->modifiedBytes = (ULONGLONG)modified;
        counters->freeBytes = (ULONGLONG)freeZero;
        counters->compositionValid = TRUE;
    }
    counters->pageReadsValid = ReadCounter(CTR_PAGE_READS, &counters->pageReadsPerSec);
}

void CloseMemoryCounters() {
    if (g_PdhQuery) PdhCloseQuery(g_PdhQuery);
    g_PdhQuery = NULL;
    g_PdhInitialized = FALSE;
}

// 依行程本身的特性分類 (不含白名單)
static void ClassifyProcess(ProcessInfo* proc, DWORD sessionId, BOOL isKernelCritical) {
    // 預設為安全
    proc->safety = SAFETY_SAFE;
    wcscpy(proc->description, L"第三方應用程式。可以安全關閉以釋放記憶體。");

    // 1. 強制核心關鍵行程 (IsProcessCritical 回傳 TRUE)
    if (isKernelCritical) {
        proc->safety = SAFETY_CRITICAL;
        wcscpy(proc->description, L"系統核心關鍵行程！結束此行程會導致 Windows 立即藍屏 (BSOD)。");
        return;
    }

    // 2. 比對知名關鍵行程名稱
    const struct {
        const WCHAR* name;
        int safety;
        const WCHAR* desc;
    } knownProcesses[] = {
        { L"System", SAFETY_CRITICAL, L"Windows 系統核心核心，不可終止。" },
        { L"Idle", SAFETY_CRITICAL, L"系統空閒行程，用以量測 CPU 閒置容量。" },
        { L"smss.exe", SAFETY_CRITICAL, L"Session Manager Subsystem (對話管理子系統)，結束會立即藍屏！" },
        { L"csrss.exe", SAFETY_CRITICAL, L"Client Server Runtime Process (客戶端服務子系統)，結束會立即藍屏！" },
        { L"wininit.exe", SAFETY_CRITICAL, L"Windows 啟動初始化行程，結束會立即藍屏！" },
        { L"services.exe", SAFETY_CRITICAL, L"Windows 服務管理員，結束會引發系統崩潰與藍屏！" },
        { L"lsass.exe", SAFETY_CRITICAL, L"本地安全性授權子系統，結束會強制系統在一分鐘內重啟！" },
        { L"winlogon.exe", SAFETY_CRITICAL, L"Windows 登入行程，結束會導致使用者登出或重啟。" },
        { L"dwm.exe", SAFETY_CRITICAL, L"桌面視窗管理員 (DWM)，負責視窗圖形渲染，結束會閃屏重啟。" },
        
        { L"explorer.exe", SAFETY_CAUTION, L"Windows 資源管理器，結束後桌面與工作列會消失，但可重新執行。" },
        { L"svchost.exe", SAFETY_CAUTION, L"Windows 服務主機，承載多個關鍵後台系統服務，結束會使多個服務失效。" },
        { L"spoolsv.exe", SAFETY_CAUTION, L"列印多工緩衝處理器。若無使用印表機需求，可關閉釋放記憶體。" },
        { L"taskhostw.exe", SAFETY_CAUTION, L"Windows 工作主機，負責執行系統排程任務。建議保留。" },
        { L"ctfmon.exe", SAFETY_CAUTION, L"輸入法文字服務，結束後可能導致中文輸入法無法正常切換。" },
        { L"sihost.exe", SAFETY_CAUTION, L"Shell Infrastructure Host (殼層基礎結構主機)，不建議終止。" },
        { L"fontdrvhost.exe", SAFETY_CAUTION, L"使用者模式字型驅動程式主機。建議保留。" },
        { L"conhost.exe", SAFETY_CAUTION, L"主控台視窗主機，負責命令提示字元等的介面。建議保留。" },
        { L"SecurityHealthService.exe", SAFETY_CAUTION, L"Windows 安全中心服務行程。建議保留。" }
    };

    int knownCount = sizeof(knownProcesses) / sizeof(knownProcesses[0]);
    for (int i = 0; i < knownCount; i++) {
        if (_wcsicmp(proc->name, knownProcesses[i].name) == 0) {
            proc->safety = knownProcesses[i].safety;
            wcscpy(proc->description, knownProcesses[i].desc);
            return;
        }
    }

    // 3. 根據 Session ID 與執行路徑判斷
    // Session 0 代表 Windows 系統服務，非使用者直接開啟的程式
    if (sessionId == 0) {
        proc->safety = SAFETY_CAUTION;
        wcscpy(proc->description, L"背景系統服務。結束此服務可能會造成某些硬體或系統功能失效。");
        return;
    }

    // 4. 比對路徑是否位於 Windows 目錄
    WCHAR winDir[MAX_PATH];
    if (GetWindowsDirectoryW(winDir, MAX_PATH)) {
        size_t winDirLen = wcslen(winDir);
        if (_wcsnicmp(proc->path, winDir, winDirLen) == 0) {
            proc->safety = SAFETY_CAUTION;
            wcscpy(proc->description, L"位於 Windows 系統目錄下的系統工具或元件，建議保留。");
            return;
        }
    }

    // 5. 常見第三方軟體加速描述
    if (_wcsicmp(proc->name, L"chrome.exe") == 0) {
        wcscpy(proc->description, L"Google Chrome 瀏覽器。通常佔用極高記憶體，可安全關閉。");
    } else if (_wcsicmp(proc->name, L"msedge.exe") == 0) {
        wcscpy(proc->description, L"Microsoft Edge 瀏覽器。通常佔用大量記憶體，可安全關閉。");
    } else if (_wcsicmp(proc->name, L"spotify.exe") == 0) {
        wcscpy(proc->description, L"Spotify 音樂軟體。安全可關閉。");
    } else if (_wcsicmp(proc->name, L"discord.exe") == 0) {
        wcscpy(proc->description, L"Discord 語音社群軟體。安全可關閉。");
    } else if (_wcsicmp(proc->name, L"steam.exe") == 0) {
        wcscpy(proc->description, L"Steam 遊戲平台。安全可關閉。");
    } else if (_wcsicmp(proc->name, L"onedrive.exe") == 0) {
        wcscpy(proc->description, L"Microsoft OneDrive 雲端同步程式。安全可關閉。");
    }
}

// 行程安全分類與描述生成：除了核心行程，白名單優先於其他所有分類
static void EvaluateProcessSafety(ProcessInfo* proc, DWORD sessionId, BOOL isKernelCritical) {
    ClassifyProcess(proc, sessionId, isKernelCritical);
    if (proc->safety != SAFETY_CRITICAL && IsWhitelisted(proc->name)) {
        proc->safety = SAFETY_PROTECTED;
        wcscpy(proc->description, L"[已受白名單保護] 使用者自訂白名單行程。無法點選結束。");
    }
}

// 跨掃描保留的行程資訊：路徑與 Session 在行程生命週期內不變，不必每次重新查詢。
// 以 PID 與建立時間共同識別；沒有鎖定保護，GetProcessList 僅供 UI 執行緒呼叫。
#define MAX_TRACKED MAX_PROCESSES

typedef struct {
    DWORD pid;
    ULONGLONG createTime;
    BOOL staticValid;
    DWORD sessionId;
    WCHAR path[MAX_PATH];
} TrackedProcess;

static TrackedProcess g_TrackTables[2][MAX_TRACKED];
static int g_TrackCount[2] = {0, 0};
static int g_TrackCurrent = 0; // 上次掃描的結果；本次掃描寫入另一個表，已結束的行程自然淘汰

// 掃描順序通常不變，從上次找到的下一筆開始找，多半一次就命中
static const TrackedProcess* FindTracked(DWORD pid, ULONGLONG createTime, int* hint) {
    const TrackedProcess* table = g_TrackTables[g_TrackCurrent];
    int count = g_TrackCount[g_TrackCurrent];
    for (int n = 0; n < count; n++) {
        int i = (*hint + n) % count;
        if (table[i].pid == pid && table[i].createTime == createTime) {
            *hint = i + 1;
            return &table[i];
        }
    }
    return NULL;
}

static void TrackProcess(HANDLE hProcess, ProcessInfo* proc, DWORD* sessionId, int* hint) {
    TrackedProcess scratch;
    int next = 1 - g_TrackCurrent;
    BOOL canStore = (proc->createTime != 0 && g_TrackCount[next] < MAX_TRACKED);
    TrackedProcess* entry = canStore ? &g_TrackTables[next][g_TrackCount[next]++] : &scratch;
    const TrackedProcess* old = proc->createTime ? FindTracked(proc->pid, proc->createTime, hint) : NULL;

    if (old) {
        *entry = *old;
    } else {
        ZeroMemory(entry, sizeof(*entry));
        entry->pid = proc->pid;
        entry->createTime = proc->createTime;
    }

    if (!entry->staticValid) { // 查詢失敗時下次掃描會重試
        DWORD pathSize = MAX_PATH;
        entry->sessionId = *sessionId;
        BOOL pathOk = QueryFullProcessImageNameW(hProcess, 0, entry->path, &pathSize);
        if (!pathOk) entry->path[0] = L'\0';
        entry->staticValid = ProcessIdToSessionId(proc->pid, &entry->sessionId) && pathOk;
    }

    wcscpy(proc->path, entry->path);
    *sessionId = entry->sessionId;
}

// 取得執行中行程清單
int GetProcessList(ProcessInfo* list, int maxCount) {
    if (!list || maxCount <= 0) return 0;

    HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (hSnapshot == INVALID_HANDLE_VALUE) return 0;
    BOOL privileged = BeginThreadPrivileges(); // 讓系統服務也能讀取；失敗時仍列出其餘資訊

    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);

    int count = 0;
    int trackHint = 0;
    g_TrackCount[1 - g_TrackCurrent] = 0;
    if (Process32FirstW(hSnapshot, &pe)) {
        do {
            // 跳過 PID 0 (Idle) 與 PID 4 (System) 以免無法獲取資訊，後續手動填寫或過濾
            if (pe.th32ProcessID == 0 || pe.th32ProcessID == 4) {
                // 手動新增 System 與 Idle 以確保完整性
                ProcessInfo* proc = &list[count];
                proc->pid = pe.th32ProcessID;
                lstrcpynW(proc->name, pe.szExeFile, MAX_PATH);
                proc->path[0] = L'\0';
                proc->createTime = 0;
                proc->memoryUsage = (pe.th32ProcessID == 4) ? (1024 * 1024 * 16) : 0; // 粗略數值
                EvaluateProcessSafety(proc, 0, TRUE);
                count++;
                if (count >= maxCount) break;
                continue;
            }

            // 以下查詢都只需要最低的 QUERY_LIMITED 權限，一次開啟即可
            HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);

            ProcessInfo* proc = &list[count];
            proc->pid = pe.th32ProcessID;
            lstrcpynW(proc->name, pe.szExeFile, MAX_PATH);
            proc->path[0] = L'\0';
            proc->memoryUsage = 0;
            proc->createTime = 0;
            proc->runDuration[0] = L'\0';

            DWORD sessionId = 1; // 預設使用者 Session
            BOOL isCritical = FALSE; // 預設非核心行程

            if (hProcess) {
                // 取得工作集記憶體大小
                PROCESS_MEMORY_COUNTERS pmc;
                if (GetProcessMemoryInfo(hProcess, &pmc, sizeof(pmc))) {
                    proc->memoryUsage = pmc.WorkingSetSize;
                }

                // 取得啟動時間並計算上線時長
                FILETIME ftCreation, ftExit, ftKernel, ftUser;
                if (GetProcessTimes(hProcess, &ftCreation, &ftExit, &ftKernel, &ftUser)) {
                    FILETIME ftNow;
                    GetSystemTimeAsFileTime(&ftNow);
                    ULARGE_INTEGER startTime;
                    startTime.LowPart = ftCreation.dwLowDateTime;
                    startTime.HighPart = ftCreation.dwHighDateTime;
                    proc->createTime = startTime.QuadPart;
                    ULARGE_INTEGER nowTime;
                    nowTime.LowPart = ftNow.dwLowDateTime;
                    nowTime.HighPart = ftNow.dwHighDateTime;
                    unsigned long long elapsed100ns = 0ULL;
                    if (nowTime.QuadPart > startTime.QuadPart) {
                        elapsed100ns = nowTime.QuadPart - startTime.QuadPart;
                    }
                    unsigned long long elapsedSeconds = elapsed100ns / 10000000ULL;
                    unsigned long long hours = elapsedSeconds / 3600ULL;
                    unsigned long long minutes = (elapsedSeconds % 3600ULL) / 60ULL;
                    unsigned long long seconds = elapsedSeconds % 60ULL;
                    if (hours > 0ULL) {
                        swprintf(proc->runDuration, 32, L"%02llu:%02llu:%02llu", hours, minutes, seconds);
                    } else {
                        swprintf(proc->runDuration, 32, L"%02llu:%02llu", minutes, seconds);
                    }
                } else {
                    wcscpy(proc->runDuration, L"未知");
                }

                // 取得路徑與 Session ID (需先有建立時間才能比對上次掃描)
                TrackProcess(hProcess, proc, &sessionId, &trackHint);

                // 行程快照會把過長的檔名截斷 (約 130 字元)，改從完整路徑取得
                if (wcslen(proc->name) >= 128) {
                    const WCHAR* fileName = wcsrchr(proc->path, L'\\');
                    if (fileName && fileName[1]) lstrcpynW(proc->name, fileName + 1, MAX_PATH);
                }

                // 判斷是否為 critical 行程
                isCritical = CheckIfProcessIsCritical(hProcess);

                CloseHandle(hProcess);
            } else {
                // 如果無法開啟行程 (例如某些系統保護行程，如 Registry, Audiodg 等)
                // 這類行程通常是系統核心級別，安全評估設為系統核心或服務
                sessionId = 0;
            }

            // 評估安全評級與說明
            EvaluateProcessSafety(proc, sessionId, isCritical);

            // 若無法讀取記憶體用量且不為 System，則嘗試用 GetProcessMemoryInfo 重試
            // 如果還是 0，則可能是受保護的系統服務，賦予一個基礎估計值或保持 0
            if (proc->memoryUsage == 0 && proc->safety == SAFETY_CRITICAL) {
                proc->memoryUsage = 1024 * 1024 * 4; // 預估 4MB
            }

            count++;
            if (count >= maxCount) break;

        } while (Process32NextW(hSnapshot, &pe));
    }

    g_TrackCurrent = 1 - g_TrackCurrent;
    CloseHandle(hSnapshot);
    if (privileged) RevertToSelf();
    return count;
}

// 記憶體用量由大到小；用量相同時依 PID，避免每次刷新時順序跳動
static int CompareByMemoryDesc(const void* a, const void* b) {
    const ProcessInfo* pa = (const ProcessInfo*)a;
    const ProcessInfo* pb = (const ProcessInfo*)b;
    if (pa->memoryUsage != pb->memoryUsage) return (pa->memoryUsage < pb->memoryUsage) ? 1 : -1;
    if (pa->pid != pb->pid) return (pa->pid > pb->pid) ? 1 : -1;
    return 0;
}

void SortProcessesByMemory(ProcessInfo* list, int count) {
    if (list && count > 1) qsort(list, count, sizeof(ProcessInfo), CompareByMemoryDesc);
}

int SelectTrimTargets(const ProcessInfo* list, int count, TrimTarget* targets, int maxTargets) {
    int n = 0;
    for (int i = 0; i < count && n < maxTargets; i++) {
        const ProcessInfo* p = &list[i];
        // 白名單代表使用者不希望變動；沒有建立時間的行程 (如 System) 無法開啟
        if (p->safety == SAFETY_PROTECTED || IsWhitelisted(p->name)) continue;
        if (p->pid == GetCurrentProcessId() || p->createTime == 0) continue;

        targets[n].pid = p->pid;
        targets[n].createTime = p->createTime;
        lstrcpynW(targets[n].name, p->name, MAX_PATH);
        n++;
    }
    return n;
}

// 開啟目標行程，並以建立時間確認 PID 沒有被其他行程重複使用
static HANDLE OpenTarget(const TrimTarget* target, DWORD access) {
    HANDLE hProcess = OpenProcess(access | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target->pid);
    if (!hProcess) return NULL;
    FILETIME created, exited, kernel, user;
    if (GetProcessTimes(hProcess, &created, &exited, &kernel, &user)) {
        ULARGE_INTEGER t;
        t.LowPart = created.dwLowDateTime;
        t.HighPart = created.dwHighDateTime;
        if (t.QuadPart == target->createTime) return hProcess;
    }
    CloseHandle(hProcess);
    return NULL;
}

int TrimWorkingSets(const TrimTarget* targets, int count) {
    int trimmed = 0;
    BOOL privileged = BeginThreadPrivileges(); // 讓系統服務也能開啟；失敗時仍處理其餘行程
    for (int i = 0; i < count; i++) {
        HANDLE hProcess = OpenTarget(&targets[i], PROCESS_SET_QUOTA);
        if (!hProcess) continue;
        if (EmptyWorkingSet(hProcess)) trimmed++;
        CloseHandle(hProcess);
    }
    if (privileged) RevertToSelf();
    return trimmed;
}

ULONGLONG GetTargetsWorkingSet(const TrimTarget* targets, int count) {
    ULONGLONG total = 0;
    BOOL privileged = BeginThreadPrivileges();
    for (int i = 0; i < count; i++) {
        HANDLE hProcess = OpenTarget(&targets[i], 0);
        if (!hProcess) continue;
        PROCESS_MEMORY_COUNTERS pmc;
        if (GetProcessMemoryInfo(hProcess, &pmc, sizeof(pmc))) total += pmc.WorkingSetSize;
        CloseHandle(hProcess);
    }
    if (privileged) RevertToSelf();
    return total;
}

// 附加文字到固定大小的緩衝，空間不足時截斷
static void AppendText(WCHAR* buf, size_t size, const WCHAR* text) {
    size_t len = wcslen(buf);
    if (len + 1 < size) lstrcpynW(buf + len, text, (int)(size - len));
}

// 附加三個時間點的容量 (MB)；沒有有效資料時留空，不填 0
static void AppendMB(WCHAR* line, size_t size, const ULONGLONG values[3], const BOOL valid[3]) {
    for (int i = 0; i < 3; i++) {
        WCHAR cell[32] = L",";
        if (valid[i]) swprintf(cell, 32, L",%.1f", (double)values[i] / (1024.0 * 1024.0));
        AppendText(line, size, cell);
    }
}

// 現有紀錄的欄位與目前版本不同時，改名保留，避免新舊欄位混在同一個檔案
static BOOL ArchiveOldLog(const WCHAR* path, const char* header, int headerBytes, const SYSTEMTIME* st) {
    HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    char* existing = malloc(headerBytes);
    DWORD read = 0;
    BOOL ok = existing && ReadFile(hFile, existing, headerBytes, &read, NULL);
    CloseHandle(hFile);
    BOOL same = ok && (read == 0 || (read == (DWORD)headerBytes && memcmp(existing, header, headerBytes) == 0));
    free(existing);
    if (!ok) return FALSE;
    if (same) return TRUE;

    WCHAR archived[MAX_PATH + 32];
    swprintf(archived, MAX_PATH + 32, L"%.*ls_%04d%02d%02d_%02d%02d%02d.csv", (int)wcslen(path) - 4, path,
             st->wYear, st->wMonth, st->wDay, st->wHour, st->wMinute, st->wSecond);
    return MoveFileW(path, archived);
}

BOOL AppendExperimentLog(const ExperimentRecord* rec) {
    WCHAR path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return FALSE;
    WCHAR* slash = wcsrchr(path, L'\\');
    if (!slash || (slash - path) + 20 >= MAX_PATH) return FALSE;
    wcscpy(slash + 1, L"experiment_log.csv");

    static WCHAR line[20480];
    static const WCHAR* modeNames[] = { L"清理全部", L"清理全部-對照組", L"釋放待命", L"釋放待命-對照組" };
    const SYSTEMTIME* st = &rec->startTime;
    swprintf(line, 20480, L"%04d-%02d-%02d %02d:%02d:%02d,%ls,%d,%d",
             st->wYear, st->wMonth, st->wDay, st->wHour, st->wMinute, st->wSecond,
             modeNames[rec->mode], rec->targetCount, rec->trimmedCount);

    const MemorySample* s[3] = { &rec->before, &rec->after, &rec->later };
    ULONGLONG values[5][3];
    BOOL always[3] = { TRUE, TRUE, TRUE }, valid[3];
    for (int i = 0; i < 3; i++) {
        values[0][i] = s[i]->targetBytes;
        values[1][i] = s[i]->availBytes;
        values[2][i] = s[i]->counters.standbyBytes;
        values[3][i] = s[i]->counters.modifiedBytes;
        values[4][i] = s[i]->counters.freeBytes;
        valid[i] = s[i]->counters.compositionValid;
    }
    for (int m = 0; m < 5; m++) AppendMB(line, 20480, values[m], m < 2 ? always : valid);

    WCHAR cell[64] = L",";
    if (rec->readSamplesBefore > 0) swprintf(cell, 64, L",%.2f", rec->readsBefore);
    AppendText(line, 20480, cell);
    wcscpy(cell, L",");
    if (rec->readSamplesLater > 0) swprintf(cell, 64, L",%.2f", rec->readsLater);
    AppendText(line, 20480, cell);

    // 碎片數據：各種大小的連續空間、最大連續區 (MB) 與碎片率 (%)；掃描失敗時留空
    BOOL fragValid[3];
    ULONGLONG fragBytes[3];
    for (int i = 0; i < 3; i++) fragValid[i] = rec->frag[i].error == FRAG_OK;
    for (int o = 0; o <= FRAG_ORDERS; o++) {
        for (int i = 0; i < 3; i++) {
            fragBytes[i] = 4096 * (o < FRAG_ORDERS ? rec->frag[i].contiguousFree[o] : rec->frag[i].longestRun);
        }
        AppendMB(line, 20480, fragBytes, fragValid);
    }
    for (int o = 0; o < FRAG_ORDERS; o++) {
        for (int i = 0; i < 3; i++) {
            double percent = fragValid[i] ? FragPercent(&rec->frag[i], o) : -1.0;
            wcscpy(cell, L",");
            if (percent >= 0.0) swprintf(cell, 64, L",%.2f", percent);
            AppendText(line, 20480, cell);
        }
    }

    for (int i = 0; i < 3; i++) {
        AppendText(line, 20480, L",");
        AppendText(line, 20480, FragErrorText(rec->frag[i].error));
    }

    AppendText(line, 20480, L",\"");
    // 同名行程合併為「名稱 x數量」
    for (int i = 0; i < rec->targetCount; i++) {
        int copies = 0;
        BOOL listed = FALSE;
        for (int j = 0; j < rec->targetCount; j++) {
            if (_wcsicmp(rec->targets[i].name, rec->targets[j].name) != 0) continue;
            if (j < i) { listed = TRUE; break; }
            copies++;
        }
        if (listed) continue;
        if (wcslen(line) + MAX_PATH + 32 >= 20480) { // 保留空間給結尾，避免整列格式損壞
            AppendText(line, 20480, L"; ...");
            break;
        }
        if (i > 0) AppendText(line, 20480, L"; ");
        AppendText(line, 20480, rec->targets[i].name);
        if (copies > 1) {
            swprintf(cell, 64, L" x%d", copies);
            AppendText(line, 20480, cell);
        }
    }
    AppendText(line, 20480, L"\"\r\n");

    static char utf8[65536];
    static const WCHAR header[] =
        L"\xFEFF時間,模式,目標行程數,成功清理數,"
        L"目標工作集MB_前,目標工作集MB_後,目標工作集MB_最終,"
        L"可用記憶體MB_前,可用記憶體MB_後,可用記憶體MB_最終,"
        L"待命MB_前,待命MB_後,待命MB_最終,"
        L"已修改MB_前,已修改MB_後,已修改MB_最終,"
        L"空閒MB_前,空閒MB_後,空閒MB_最終,"
        L"硬分頁讀取每秒_前平均,硬分頁讀取每秒_後平均,"
        L"連續64KB_MB_前,連續64KB_MB_後,連續64KB_MB_最終,"
        L"連續256KB_MB_前,連續256KB_MB_後,連續256KB_MB_最終,"
        L"連續1MB_MB_前,連續1MB_MB_後,連續1MB_MB_最終,"
        L"連續2MB_MB_前,連續2MB_MB_後,連續2MB_MB_最終,"
        L"最大連續區MB_前,最大連續區MB_後,最大連續區MB_最終,"
        L"碎片率64KB_前,碎片率64KB_後,碎片率64KB_最終,"
        L"碎片率256KB_前,碎片率256KB_後,碎片率256KB_最終,"
        L"碎片率1MB_前,碎片率1MB_後,碎片率1MB_最終,"
        L"碎片率2MB_前,碎片率2MB_後,碎片率2MB_最終,掃描狀態_前,掃描狀態_後,掃描狀態_最終,目標行程\r\n";

    int headerBytes = WideCharToMultiByte(CP_UTF8, 0, header, -1, utf8, sizeof(utf8), NULL, NULL) - 1;
    if (headerBytes <= 0 || !ArchiveOldLog(path, utf8, headerBytes, st)) return FALSE;

    HANDLE hFile = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return FALSE;

    LARGE_INTEGER fileSize;
    BOOL ok = GetFileSizeEx(hFile, &fileSize);
    DWORD written;
    if (ok && fileSize.QuadPart == 0) {
        ok = WriteFile(hFile, utf8, headerBytes, &written, NULL) && written == (DWORD)headerBytes;
    }
    if (ok) {
        int bytes = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), NULL, NULL) - 1;
        ok = bytes > 0 && WriteFile(hFile, utf8, bytes, &written, NULL) && written == (DWORD)bytes;
    }
    CloseHandle(hFile);
    return ok;
}

typedef struct {
    DWORD pid;
    int count;
} CloseWindowsContext;

// 對目標行程的每個可見主視窗送出 WM_CLOSE
static BOOL CALLBACK CloseWindowsProc(HWND hwnd, LPARAM lParam) {
    CloseWindowsContext* ctx = (CloseWindowsContext*)lParam;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx->pid && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == NULL) {
        if (PostMessageW(hwnd, WM_CLOSE, 0, 0)) ctx->count++;
    }
    return TRUE;
}

// 結束目標行程
int CloseTargetProcess(DWORD pid, ULONGLONG createTime, BOOL force) {
    // 預防機制：不能終止自己
    if (pid == GetCurrentProcessId()) return CLOSE_FAILED;

    HANDLE hProcess = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!hProcess) {
        return (GetLastError() == ERROR_INVALID_PARAMETER) ? CLOSE_STALE : CLOSE_FAILED;
    }

    int result = CLOSE_FAILED;
    FILETIME ftCreation, ftExit, ftKernel, ftUser;
    if (GetProcessTimes(hProcess, &ftCreation, &ftExit, &ftKernel, &ftUser)) {
        ULARGE_INTEGER created;
        created.LowPart = ftCreation.dwLowDateTime;
        created.HighPart = ftCreation.dwHighDateTime;

        // PID 會被系統重複使用，建立時間相同才是使用者選取的那個行程
        if (created.QuadPart != createTime || WaitForSingleObject(hProcess, 0) == WAIT_OBJECT_0) {
            result = CLOSE_STALE;
        } else if (!CheckIfProcessIsCritical(hProcess)) {
            CloseWindowsContext ctx = { pid, 0 };
            if (!force) EnumWindows(CloseWindowsProc, (LPARAM)&ctx);

            if (ctx.count > 0) {
                result = (WaitForSingleObject(hProcess, 5000) == WAIT_OBJECT_0) ? CLOSE_OK : CLOSE_TIMEOUT;
            } else if (TerminateProcess(hProcess, 0)) {
                WaitForSingleObject(hProcess, 1000); // TerminateProcess 為非同步，稍候再讓清單刷新
                result = CLOSE_OK;
            }
        }
    }
    CloseHandle(hProcess);
    return result;
}

// 實作白名單管理與儲存讀取函式
BOOL IsWhitelisted(const WCHAR* name) {
    for (int i = 0; i < g_WhitelistCount; i++) {
        if (_wcsicmp(g_Whitelist[i], name) == 0) {
            return TRUE;
        }
    }
    return FALSE;
}

// 取得 %APPDATA%\MemoryOptimizer\whitelist.txt，與程式從哪裡啟動無關
static BOOL GetWhitelistPath(WCHAR* path, BOOL createDir) {
    WCHAR appData[MAX_PATH];
    DWORD len = GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    if (len == 0 || len + 40 >= MAX_PATH) return FALSE; // 40: 足夠容納後面附加的路徑
    swprintf(path, MAX_PATH, L"%ls\\MemoryOptimizer", appData);
    if (createDir && !CreateDirectoryW(path, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
    wcscat(path, L"\\whitelist.txt");
    return TRUE;
}

BOOL SaveWhitelist() {
    WCHAR path[MAX_PATH];
    if (!GetWhitelistPath(path, TRUE)) return FALSE;
    FILE* fp = _wfopen(path, L"w, ccs=UTF-8");
    if (!fp) return FALSE;
    BOOL ok = TRUE;
    for (int i = 0; i < g_WhitelistCount; i++) {
        if (fwprintf(fp, L"%s\n", g_Whitelist[i]) < 0) ok = FALSE;
    }
    if (fclose(fp) != 0) ok = FALSE;
    return ok;
}

void LoadWhitelist() {
    g_WhitelistCount = 0;
    WCHAR path[MAX_PATH] = L"";
    BOOL migrate = FALSE;
    FILE* fp = GetWhitelistPath(path, FALSE) ? _wfopen(path, L"r, ccs=UTF-8") : NULL;
    if (!fp && GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        // 舊版存在執行檔旁或啟動時的工作目錄，第一次執行時匯入 (保留原檔)
        DWORD len = GetModuleFileNameW(NULL, path, MAX_PATH);
        WCHAR* slash = (len > 0 && len < MAX_PATH) ? wcsrchr(path, L'\\') : NULL;
        if (slash && (slash - path) + 15 < MAX_PATH) {
            wcscpy(slash + 1, L"whitelist.txt");
            fp = _wfopen(path, L"r, ccs=UTF-8");
        }
        if (!fp) fp = _wfopen(L"whitelist.txt", L"r, ccs=UTF-8");
        migrate = (fp != NULL);
    }
    if (!fp) return;
    WCHAR line[MAX_PATH + 2]; // 檔名加上換行與結尾
    while (fgetws(line, MAX_PATH + 2, fp)) {
        size_t len = wcslen(line);
        while (len > 0 && (line[len - 1] == L'\n' || line[len - 1] == L'\r')) {
            line[len - 1] = L'\0';
            len--;
        }
        if (len > 0 && len < MAX_PATH && g_WhitelistCount < 64) {
            wcscpy(g_Whitelist[g_WhitelistCount++], line);
        }
    }
    fclose(fp);
    if (migrate) SaveWhitelist();
}

// 回傳 FALSE 代表白名單已滿或寫入檔案失敗
BOOL AddRemoveWhitelist(const WCHAR* name, BOOL add) {
    if (add) {
        if (IsWhitelisted(name)) return TRUE;
        if (g_WhitelistCount >= 64) return FALSE;
        lstrcpynW(g_Whitelist[g_WhitelistCount++], name, MAX_PATH);
        return SaveWhitelist();
    }

    for (int i = 0; i < g_WhitelistCount; i++) {
        if (_wcsicmp(g_Whitelist[i], name) == 0) {
            for (int j = i; j < g_WhitelistCount - 1; j++) {
                wcscpy(g_Whitelist[j], g_Whitelist[j + 1]);
            }
            g_WhitelistCount--;
            return SaveWhitelist();
        }
    }
    return TRUE;
}
