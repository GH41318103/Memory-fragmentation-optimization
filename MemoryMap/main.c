#include "optimizer.h"
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shlwapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <wctype.h>

// UI 識別碼
#define IDC_SEARCH_EDIT    101
#define TIMER_STATS_UPDATE 1001
#define TIMER_PROC_UPDATE  1002
#define TIMER_CLEAR_STATUS 1003

// 背景執行緒完成後通知 UI 執行緒的自訂訊息
#define WM_APP_OPTIMIZE_DONE (WM_APP + 1) // 清理或釋放完成，wParam: 是否成功, lParam: 失敗時的 NTSTATUS
#define WM_APP_MAP_READY     (WM_APP + 3) // lParam: MapResult*，由接收端釋放
#define WM_APP_FINAL_DONE    (WM_APP + 4) // 實驗的最終掃描完成
#define WM_APP_CLOSE_DONE    (WM_APP + 2) // lParam: CloseRequest*，由接收端釋放

// 視窗尺寸
#define WIN_WIDTH  1040
#define WIN_HEIGHT 720
#define MIN_WIDTH  920
#define MIN_HEIGHT 600

// 顏色定義 (深色主題)
#define COLOR_BG          RGB(15, 15, 18)      // 主背景：極深灰
#define COLOR_CARD        RGB(26, 26, 32)      // 卡片底色：深灰藍
#define COLOR_CARD_BORDER RGB(48, 48, 58)      // 卡片邊框
#define COLOR_TEXT_PRI    RGB(255, 255, 255)  // 主要文字：純白
#define COLOR_TEXT_SEC    RGB(150, 150, 160)  // 次要文字：灰色
#define COLOR_TEXT_MUTED  RGB(90, 90, 100)    // 禁用/微小文字：暗灰
#define COLOR_PROTECT     RGB(34, 197, 94)     // 綠色：白名單保護
#define COLOR_PROTECT_BG  RGB(20, 80, 40)

#define COLOR_ACCENT      RGB(14, 165, 233)    // 主題色：亮天藍
#define COLOR_ACCENT_HOV  RGB(56, 189, 248)    // 主題色懸停
#define COLOR_ACCENT_ACT  RGB(2, 132, 199)    // 主題色點擊
#define COLOR_ACCENT_BG   RGB(12, 45, 64)      // 主題色半透明底

#define COLOR_SAFE        RGB(16, 185, 129)    // 安全：翠綠
#define COLOR_SAFE_BG     RGB(6, 70, 50)
#define COLOR_CAUTION     RGB(245, 158, 11)    // 警告：琥珀黃
#define COLOR_CAUTION_BG  RGB(110, 60, 10)
#define COLOR_CRITICAL    RGB(239, 68, 68)     // 核心：鮮紅
#define COLOR_CRITICAL_BG RGB(110, 20, 20)

#define COLOR_LIST_HOVER  RGB(36, 36, 44)      // 行程懸停底色
#define COLOR_LIST_SEP    RGB(34, 34, 40)      // 行程分割線
#define COLOR_SCROLL_BAR  RGB(40, 40, 48)      // 捲軸軌道
#define COLOR_SCROLL_THM  RGB(80, 80, 92)      // 捲軸滑塊

// 過濾器狀態
#define FILTER_ALL      0
#define FILTER_SAFE     1
#define FILTER_CAUTION  2
#define FILTER_CRITICAL 3

// 全域變數
HINSTANCE g_hInstance = NULL;
int g_Dpi = 96;
HFONT g_FontTitle = NULL;
HFONT g_FontHeader = NULL;
HFONT g_FontNormal = NULL;
HFONT g_FontSmall = NULL;

// 記憶體與行程數據
MemoryStats g_Stats = {0};
float g_MemHistory[60] = {0};
float g_PageHistory[60] = {0};
float g_PageReadHistory[60] = {0}; // 硬分頁讀取 (次/秒)
MemoryCounters g_Counters = {0};
ProcessInfo g_AllProcesses[MAX_PROCESSES] = {0};
int g_AllProcessCount = 0;
ProcessInfo g_FilteredProcesses[MAX_PROCESSES] = {0};
int g_FilteredProcessCount = 0;

// 控制項狀態
HWND g_hSearchEdit = NULL;
WCHAR g_SearchQuery[128] = L"";
int g_Filter = FILTER_ALL;
int g_ScrollOffset = 0;
BOOL g_IsOptimizing = FALSE; // 清理或測量進行中

// 實驗狀態：背景執行緒執行期間由該執行緒寫入 frag 與 trimmedCount，完成訊息送達前 UI 執行緒不讀取
ExperimentRecord g_Exp = {0};
BOOL g_ExpMeasuring = FALSE;     // 變更已完成，正在測量
BOOL g_ExpFinishing = FALSE;     // 正在進行最後一次碎片掃描
ULONGLONG g_ExpDoneTick = 0;     // 清理完成的時間
int g_ExpTicks = 0;              // 清理完成後經過的取樣次數
double g_ExpReadSum = 0.0;       // 開始後的硬分頁讀取累計
int g_ReadSampleCount = 0;       // 歷史資料中有效的硬分頁讀取取樣數
BOOL g_IsClosing = FALSE;    // 是否有行程正在背景結束中
WCHAR g_StatusMessage[256] = L"系統狀態：就緒。可清理行程或釋放待命快取，並比較碎片變化。";
COLORREF g_StatusColor = RGB(150, 150, 160);

// 滑鼠互動狀態
int g_HoveredTab = -1;       // 懸停的分頁 (0-3)
int g_HoveredRow = -1;       // 懸停的行程列 (0-filteredCount-1)
BOOL g_HoveredBtn = FALSE;   // 是否懸停在某一列的結束按鈕上
int g_HoveredBtnRow = -1;    // 懸停結束按鈕的列索引
BOOL g_OptimizeBtnHover = FALSE; // 一鍵優化按鈕懸停
BOOL g_OptimizeBtnActive = FALSE;// 一鍵優化按鈕點擊中
BOOL g_RefreshBtnHover = FALSE;  // 重新整理按鈕懸停

// 右側檢視：行程清單或記憶體地圖
enum { VIEW_PROCESSES, VIEW_MAP };
int g_View = VIEW_PROCESSES;
int g_HoveredView = -1;          // 懸停的檢視切換鈕
int g_HoveredMapBtn = -1;        // 0: 掃描, 1: 釋放待命快取
BOOL g_MapScanning = FALSE;      // 手動掃描進行中
FragSummary g_MapSummary = { .error = FRAG_NOT_SCANNED };
FragMap* g_Map = NULL;           // 最近一次成功掃描的地圖
SYSTEMTIME g_MapTime = {0};
DWORD* g_MapPixels = NULL;       // 地圖的像素快取，掃描或大小改變時重建
int g_MapPixelsW = 0, g_MapPixelsH = 0;
int g_MapUnit = 1;               // 每格代表的 2 MB 區塊數

// 重複使用的雙緩衝
HDC g_BackDC = NULL;
HBITMAP g_BackBitmap = NULL;
HBITMAP g_BackOldBitmap = NULL;
SIZE g_BackSize = {0, 0};

// 捲軸拖曳狀態
BOOL g_IsDraggingScroll = FALSE;
int g_DragStartY = 0;
int g_DragStartScrollOffset = 0;

// 自適應佈局全域值（由 UpdateLayout 計算）
int g_Padding = 20;
int g_AvailableW = 0;
int g_LeftW = 0;
int g_RightX = 0;
int g_RightW = 0;
int g_CardY = 0;
int g_CardH = 0;
int g_CardW = 0;
int g_CardGap = 0;
int g_StatusY = 0;
int g_OptX = 0;
int g_OptY = 0;
int g_OptW = 0;
int g_OptH = 0;
int g_RefX = 0;
int g_RefY = 0;
int g_RefW = 0;
int g_RefH = 0;
int g_ListX = 0;
int g_ListY = 0;
int g_ListW = 0;
int g_ListH = 0;
int g_RowH = 0;
int g_TabY = 0;
int g_TabH = 0;
int g_TabWArr[4] = {0,0,0,0};
int g_SearchX = 0;
int g_SearchY = 0;
int g_SearchW = 0;

// 縮放尺寸輔助函數
int Scale(int val) {
    return MulDiv(val, g_Dpi, 96);
}

// 建立適應 DPI 的字型
void UpdateFonts(HWND hwnd) {
    if (g_FontTitle) DeleteObject(g_FontTitle);
    if (g_FontHeader) DeleteObject(g_FontHeader);
    if (g_FontNormal) DeleteObject(g_FontNormal);
    if (g_FontSmall) DeleteObject(g_FontSmall);

    g_FontTitle = CreateFontW(-Scale(20), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g_FontHeader = CreateFontW(-Scale(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g_FontNormal = CreateFontW(-Scale(11), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g_FontSmall = CreateFontW(-Scale(9), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
}

// 應用程式篩選與搜尋邏輯
void ApplyFilterAndSearch() {
    g_FilteredProcessCount = 0;
    for (int i = 0; i < g_AllProcessCount; i++) {
        // 篩選分類
        BOOL matchType = FALSE;
        if (g_Filter == FILTER_ALL) matchType = TRUE;
        else if (g_Filter == FILTER_SAFE && g_AllProcesses[i].safety == SAFETY_SAFE) matchType = TRUE;
        else if (g_Filter == FILTER_CAUTION && g_AllProcesses[i].safety == SAFETY_CAUTION) matchType = TRUE;
        else if (g_Filter == FILTER_CRITICAL && g_AllProcesses[i].safety == SAFETY_CRITICAL) matchType = TRUE;

        if (!matchType) continue;

        // 模糊搜尋 (不區分大小寫)
        BOOL matchSearch = TRUE;
        if (wcslen(g_SearchQuery) > 0) {
            matchSearch = (StrStrIW(g_AllProcesses[i].name, g_SearchQuery) != NULL);
        }

        if (matchSearch) {
            g_FilteredProcesses[g_FilteredProcessCount++] = g_AllProcesses[i];
        }
    }

    // 限制捲動範圍（使用動態行高與清單高度）
    int rowHeight = g_RowH > 0 ? g_RowH : Scale(45);
    int listHeight = g_ListH > 0 ? g_ListH : Scale(290);
    int totalHeight = g_FilteredProcessCount * rowHeight;
    int maxScroll = max(0, totalHeight - listHeight);
    if (g_ScrollOffset > maxScroll) {
        g_ScrollOffset = maxScroll;
    }
}

// 計算所有動態佈局參數（在 WM_SIZE / WM_CREATE / WM_DPICHANGED 及需要時呼叫）
void UpdateLayout(HWND hwnd) {
    RECT rect;
    GetClientRect(hwnd, &rect);
    int width = rect.right;
    int height = rect.bottom;

    g_Padding = Scale(20);
    g_AvailableW = max(0, width - g_Padding * 2);
    int gap = Scale(15);

    // 左欄 38%，其餘留給欄位較多的行程清單
    g_LeftW = max(Scale(260), (int)(g_AvailableW * 0.38));
    g_RightW = max(Scale(260), g_AvailableW - g_LeftW - gap);
    g_RightX = g_Padding + g_LeftW + gap;

    // 視窗底部保留給狀態列
    int bottomReserve = Scale(38);
    g_StatusY = height - Scale(28);

    g_CardY = Scale(60);
    g_CardGap = gap;
    int availableLeftHeight = height - g_CardY - bottomReserve;
    g_CardH = max(Scale(120), (availableLeftHeight - gap * 2) / 3);
    g_CardW = g_LeftW;

    g_OptW = min(Scale(420), g_RightW - Scale(20));
    g_OptH = max(Scale(40), Scale(42));
    g_OptX = g_RightX + (g_RightW - g_OptW) / 2;
    g_OptY = g_CardY;

    g_RefW = Scale(35);
    g_RefH = Scale(35);
    g_RefX = g_RightX + g_RightW - g_RefW - Scale(10);

    g_ListX = g_RightX + Scale(10);
    g_TabY = g_OptY + g_OptH + gap;
    g_TabH = Scale(28);
    int searchMinW = Scale(140);
    int searchMargin = Scale(10);
    int maxSearchX = g_RefX - searchMinW - searchMargin;
    int tabTotalMax = max(0, maxSearchX - g_ListX - Scale(12) - Scale(8) * 3); // 扣除分頁間距
    for (int i = 0; i < 4; i++) g_TabWArr[i] = tabTotalMax / 4;
    g_SearchW = searchMinW;
    g_SearchX = g_RefX - g_SearchW - searchMargin;
    g_SearchY = g_TabY + (g_TabH - Scale(26)) / 2;
    g_RefY = g_TabY + (g_TabH - g_RefH) / 2;

    if (tabTotalMax <= 0) {
        // 空間不足時改換行顯示搜尋框，靠右對齊
        g_SearchX = g_RightX + g_RightW - g_SearchW - searchMargin;
        g_SearchY = g_TabY + g_TabH + Scale(8);
        g_ListY = g_SearchY + Scale(26) + gap + Scale(26);
    } else {
        g_ListY = g_TabY + g_TabH + gap + Scale(26);
    }
    g_ListW = g_RightW - Scale(20);
    g_ListH = max(Scale(180), height - g_ListY - bottomReserve);
    g_RowH = max(Scale(40), height / 18);

    // 調整搜尋框位置
    if (g_hSearchEdit) {
        MoveWindow(g_hSearchEdit, g_SearchX, g_SearchY, g_SearchW, Scale(26), TRUE);
        SendMessageW(g_hSearchEdit, WM_SETFONT, (WPARAM)g_FontNormal, TRUE);
    }
}

// 重新整理行程數據
void RefreshData(HWND hwnd) {
    // 取得記憶體資訊
    GetSystemMemoryStats(&g_Stats);

    // 載入行程清單
    g_AllProcessCount = GetProcessList(g_AllProcesses, MAX_PROCESSES);
    SortProcessesByMemory(g_AllProcesses, g_AllProcessCount);

    // 套用篩選
    ApplyFilterAndSearch();

    // 重繪畫面
    InvalidateRect(hwnd, NULL, FALSE);
}

// 繪製圓角矩形框線與填充 (GDI)
void DrawRoundedRect(HDC hdc, int x, int y, int w, int h, int rx, int ry, COLORREF fillCol, COLORREF borderCol, int borderThickness) {
    HPEN hPen = (borderThickness > 0) ? CreatePen(PS_SOLID, borderThickness, borderCol) : CreatePen(PS_NULL, 0, 0);
    HBRUSH hBrush = CreateSolidBrush(fillCol);
    HPEN hOldPen = (HPEN)SelectObject(hdc, hPen);
    HBRUSH hOldBrush = (HBRUSH)SelectObject(hdc, hBrush);

    RoundRect(hdc, x, y, x + w, y + h, rx, ry);

    SelectObject(hdc, hOldPen);
    SelectObject(hdc, hOldBrush);
    DeleteObject(hPen);
    DeleteObject(hBrush);
}

// 繪製文字輔助函數
void DrawTextHelper(HDC hdc, const WCHAR* text, int x, int y, int w, int h, HFONT hFont, COLORREF color, UINT alignFlags) {
    RECT rect = {x, y, x + w, y + h};
    SelectObject(hdc, hFont);
    SetTextColor(hdc, color);
    SetBkMode(hdc, TRANSPARENT);
    DrawTextW(hdc, text, -1, &rect, alignFlags);
}

// 依歷史最大值選擇圖表上限，至少 100，避免少量讀取看起來像尖峰
int GetChartMax(const float* history) {
    float peak = 0.0f;
    for (int i = 0; i < 60; i++) if (history[i] > peak) peak = history[i];
    int limit = 100;
    while (limit < peak && limit < 100000000) limit *= 2;
    return limit;
}

// 繪製 60 秒趨勢圖 (數值範圍 0 到 maxValue，unit 為刻度單位)
void DrawTrendChart(HDC hdc, int x, int y, int w, int h, const float* history, COLORREF lineColor, int maxValue, const WCHAR* unit) {
    DrawRoundedRect(hdc, x, y, w, h, Scale(3), Scale(3), RGB(24, 30, 38), COLOR_CARD_BORDER, 1);

    int plotLeft = x + Scale(8);
    int plotRight = x + w - Scale(8);
    int plotTop = y + Scale(8);
    int plotBottom = y + h - Scale(8);
    int plotHeight = plotBottom - plotTop;
    int plotWidth = plotRight - plotLeft;
    // 依高度調整刻度密度，避免標籤重疊
    int tickStep = (plotHeight >= Scale(130)) ? 10 : ((plotHeight >= Scale(60)) ? 25 : 50);

    // 座標軸
    HPEN hAxisPen = CreatePen(PS_SOLID, 1, COLOR_TEXT_MUTED);
    HPEN hOldPen = (HPEN)SelectObject(hdc, hAxisPen);
    MoveToEx(hdc, plotLeft, plotTop, NULL);
    LineTo(hdc, plotLeft, plotBottom);
    LineTo(hdc, plotRight, plotBottom);

    // 格線
    HPEN hGridPen = CreatePen(PS_DOT, 1, RGB(64, 64, 72));
    SelectObject(hdc, hGridPen);
    SetBkMode(hdc, TRANSPARENT);
    for (int tick = tickStep; tick < 100; tick += tickStep) {
        int tickY = plotBottom - (plotHeight * tick) / 100;
        MoveToEx(hdc, plotLeft, tickY, NULL);
        LineTo(hdc, plotRight, tickY);
    }
    for (int sec = 0; sec <= 60; sec += 10) {
        int tickX = plotLeft + (plotWidth * sec) / 60;
        MoveToEx(hdc, tickX, plotTop, NULL);
        LineTo(hdc, tickX, plotBottom);
    }

    // 刻度文字
    WCHAR label[24];
    for (int sec = 0; sec <= 60; sec += 10) {
        int tickX = plotLeft + (plotWidth * sec) / 60;
        swprintf(label, 24, L"%ds", sec);
        DrawTextHelper(hdc, label, tickX - Scale(20), plotBottom + Scale(2), Scale(40), Scale(14), g_FontSmall, COLOR_TEXT_MUTED, DT_CENTER | DT_TOP | DT_SINGLELINE);
    }
    for (int tick = 0; tick <= 100; tick += tickStep) {
        int tickY = plotBottom - (plotHeight * tick) / 100;
        swprintf(label, 24, L"%d%ls", (int)((LONGLONG)maxValue * tick / 100), unit);
        DrawTextHelper(hdc, label, plotLeft - Scale(2), tickY - Scale(7), Scale(40), Scale(14), g_FontSmall, COLOR_TEXT_MUTED, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }

    // 趨勢線
    HPEN hLinePen = CreatePen(PS_SOLID, 2, lineColor);
    SelectObject(hdc, hLinePen);
    for (int i = 0; i < 60; i++) {
        int px = plotLeft + (i * plotWidth) / 59;
        int py = plotBottom - (int)((history[i] * plotHeight) / (float)maxValue);
        if (i == 0) MoveToEx(hdc, px, py, NULL);
        else LineTo(hdc, px, py);
    }

    SelectObject(hdc, hOldPen);
    DeleteObject(hLinePen);
    DeleteObject(hGridPen);
    DeleteObject(hAxisPen);
}

// 繪製左側三張資訊卡片
void DrawCards(HDC hdcMem) {
    // === 三大核心儀表板卡片 (動態佈局) ===
    int cardY = g_CardY;
    int cardH = g_CardH;
    int cardW = g_CardW;
    int cardGap = g_CardGap;

    // --- 卡片 1：實體記憶體 ---
    int card1X = g_Padding;
    int card2X = g_Padding;
    int card3X = g_Padding;
    int card3W = cardW;
    int card2Y = cardY + cardH + cardGap;
    int card3Y = card2Y + cardH + cardGap;

    DrawRoundedRect(hdcMem, card1X, cardY, cardW, cardH, Scale(8), Scale(8), COLOR_CARD, COLOR_CARD_BORDER, 1);
    DrawTextHelper(hdcMem, L"實體記憶體用量", card1X + Scale(15), cardY + Scale(12), cardW - Scale(30), Scale(20), g_FontHeader, COLOR_TEXT_SEC, DT_LEFT | DT_SINGLELINE);
    
    double totalPhysGB = (double)g_Stats.totalPhys / (1024.0 * 1024.0 * 1024.0);
    double usedPhysGB = (double)(g_Stats.totalPhys - g_Stats.availPhys) / (1024.0 * 1024.0 * 1024.0);
    WCHAR buf[128];
    swprintf(buf, 128, L"已用 %.2f GB / 總共 %.2f GB", usedPhysGB, totalPhysGB);
    DrawTextHelper(hdcMem, buf, card1X + Scale(15), cardY + Scale(35), cardW - Scale(30), Scale(20), g_FontNormal, COLOR_TEXT_PRI, DT_LEFT | DT_SINGLELINE);
    
    swprintf(buf, 128, L"%u%%", g_Stats.memoryLoad);
    DrawTextHelper(hdcMem, buf, card1X + cardW - Scale(50), cardY + Scale(12), Scale(35), Scale(20), g_FontHeader, COLOR_ACCENT, DT_RIGHT | DT_SINGLELINE);

    int barY = cardY + cardH - Scale(18);
    int barW = cardW - Scale(30);
    int barH = Scale(8);
    DrawRoundedRect(hdcMem, card1X + Scale(15), barY, barW, barH, Scale(4), Scale(4), RGB(40, 40, 50), 0, 0);
    int fillW = (int)((double)barW * (g_Stats.memoryLoad / 100.0));
    COLORREF memColor = (g_Stats.memoryLoad > 85) ? COLOR_CRITICAL : ((g_Stats.memoryLoad > 65) ? COLOR_CAUTION : COLOR_SAFE);
    if (fillW > 0) {
        DrawRoundedRect(hdcMem, card1X + Scale(15), barY, fillW, barH, Scale(4), Scale(4), memColor, 0, 0);
    }

    // --- 卡片 2：虛擬記憶體 ---
    DrawRoundedRect(hdcMem, card2X, card2Y, cardW, cardH, Scale(8), Scale(8), COLOR_CARD, COLOR_CARD_BORDER, 1);
    DrawTextHelper(hdcMem, L"分頁檔 / Commit Charge", card2X + Scale(15), card2Y + Scale(12), cardW - Scale(30), Scale(20), g_FontHeader, COLOR_TEXT_SEC, DT_LEFT | DT_SINGLELINE);

    double totalPageGB = (double)g_Stats.totalPageFile / (1024.0 * 1024.0 * 1024.0);
    double usedPageGB = (double)(g_Stats.totalPageFile - g_Stats.availPageFile) / (1024.0 * 1024.0 * 1024.0);
    swprintf(buf, 128, L"已配置 %.2f GB / 限制 %.2f GB", usedPageGB, totalPageGB);
    DrawTextHelper(hdcMem, buf, card2X + Scale(15), card2Y + Scale(35), cardW - Scale(30), Scale(20), g_FontNormal, COLOR_TEXT_PRI, DT_LEFT | DT_SINGLELINE);

    double commitRatio = totalPageGB > 0 ? (usedPageGB / totalPageGB) : 0.0;
    swprintf(buf, 128, L"%d%%", (int)(commitRatio * 100.0));
    DrawTextHelper(hdcMem, buf, card2X + cardW - Scale(50), card2Y + Scale(12), Scale(35), Scale(20), g_FontHeader, COLOR_ACCENT, DT_RIGHT | DT_SINGLELINE);

    DrawRoundedRect(hdcMem, card2X + Scale(15), card2Y + cardH - Scale(18), barW, barH, Scale(4), Scale(4), RGB(40, 40, 50), 0, 0);
    int fillW2 = (int)((double)barW * commitRatio);
    if (fillW2 > 0) {
        DrawRoundedRect(hdcMem, card2X + Scale(15), card2Y + cardH - Scale(18), fillW2, barH, Scale(4), Scale(4), COLOR_ACCENT, 0, 0);
    }

    // --- 卡片 3：硬分頁讀取與實體記憶體組成 ---
    DrawRoundedRect(hdcMem, card3X, card3Y, card3W, cardH, Scale(8), Scale(8), COLOR_CARD, COLOR_CARD_BORDER, 1);
    DrawTextHelper(hdcMem, L"硬分頁讀取 / 記憶體組成", card3X + Scale(15), card3Y + Scale(12), card3W - Scale(30), Scale(20), g_FontHeader, COLOR_TEXT_SEC, DT_LEFT | DT_SINGLELINE);

    if (g_Counters.pageReadsValid) swprintf(buf, 128, L"%.0f 次/秒", g_Counters.pageReadsPerSec);
    else wcscpy(buf, L"--");
    DrawTextHelper(hdcMem, buf, card3X + card3W - Scale(115), card3Y + Scale(12), Scale(100), Scale(20), g_FontHeader, COLOR_ACCENT, DT_RIGHT | DT_SINGLELINE);

    int bar3X = card3X + Scale(15);
    int bar3Y = card3Y + cardH - Scale(18);
    DrawRoundedRect(hdcMem, bar3X, bar3Y, barW, barH, Scale(4), Scale(4), RGB(40, 40, 50), 0, 0);
    if (g_Counters.compositionValid && g_Stats.totalPhys > 0) {
        // 使用中 = 總量扣除待命、已修改與空閒
        ULONGLONG others = g_Counters.standbyBytes + g_Counters.modifiedBytes + g_Counters.freeBytes;
        const struct { const WCHAR* name; ULONGLONG bytes; COLORREF color; } parts[4] = {
            { L"使用中", g_Stats.totalPhys > others ? g_Stats.totalPhys - others : 0, COLOR_TEXT_SEC },
            { L"已修改", g_Counters.modifiedBytes, COLOR_CAUTION },
            { L"待命", g_Counters.standbyBytes, COLOR_ACCENT },
            { L"空閒", g_Counters.freeBytes, COLOR_SAFE }
        };
        int textX = bar3X;
        ULONGLONG sum = 0;
        for (int i = 0; i < 4; i++) {
            // 分段長條，文字顏色即為圖例
            int segLeft = bar3X + (int)((double)barW * sum / g_Stats.totalPhys);
            sum += parts[i].bytes;
            int segRight = min(bar3X + barW, bar3X + (int)((double)barW * sum / g_Stats.totalPhys));
            RECT seg = {segLeft, bar3Y, segRight, bar3Y + barH};
            HBRUSH hSegBrush = CreateSolidBrush(parts[i].color);
            FillRect(hdcMem, &seg, hSegBrush);
            DeleteObject(hSegBrush);

            swprintf(buf, 128, L"%ls %.1f%ls", parts[i].name, (double)parts[i].bytes / (1024.0 * 1024.0 * 1024.0), i == 3 ? L" GB" : L"");
            DrawTextHelper(hdcMem, buf, textX, card3Y + Scale(35), bar3X + barW - textX, Scale(20), g_FontNormal, parts[i].color, DT_LEFT | DT_SINGLELINE);
            SIZE textSize;
            GetTextExtentPoint32W(hdcMem, buf, (int)wcslen(buf), &textSize);
            textX += textSize.cx + Scale(8);
        }
    } else {
        DrawTextHelper(hdcMem, L"無法取得 Windows 記憶體效能計數器", bar3X, card3Y + Scale(35), barW, Scale(20), g_FontNormal, COLOR_TEXT_MUTED, DT_LEFT | DT_SINGLELINE);
    }

    // === 各項歷史趨勢：位於卡片文字下方、進度條上方 ===
    int chartTop = Scale(58);
    int chartH = max(Scale(30), cardH - Scale(18) - Scale(14) - chartTop);
    int chartX = g_Padding + Scale(15);
    DrawTrendChart(hdcMem, chartX, cardY + chartTop, barW, chartH, g_MemHistory, COLOR_ACCENT, 100, L"%");
    DrawTrendChart(hdcMem, chartX, card2Y + chartTop, barW, chartH, g_PageHistory, COLOR_ACCENT_HOV, 100, L"%");
    DrawTrendChart(hdcMem, chartX, card3Y + chartTop, barW, chartH, g_PageReadHistory, COLOR_CAUTION, GetChartMax(g_PageReadHistory), L"");

}

// 繪製右側控制區：按鈕、篩選分頁與搜尋框背景
void DrawControls(HDC hdcMem) {
    int optW = g_OptW;
    int optH = g_OptH;
    int optX = g_OptX;
    int optY = g_OptY;

    COLORREF btnFill = g_IsOptimizing ? COLOR_CARD_BORDER : 
                      (g_OptimizeBtnActive ? COLOR_ACCENT_ACT : 
                      (g_OptimizeBtnHover ? COLOR_ACCENT_HOV : COLOR_ACCENT));
    DrawRoundedRect(hdcMem, optX, optY, optW, optH, Scale(21), Scale(21), btnFill, 0, 0);
    WCHAR btnText[64] = L"清理全部行程";
    if (g_ExpMeasuring) {
        int elapsed = (int)((GetTickCount64() - g_ExpDoneTick) / 1000);
        swprintf(btnText, 64, L"測量中，剩餘 %d 秒", max(0, MEASURE_SECONDS - elapsed));
    } else if (g_IsOptimizing) {
        wcscpy(btnText, L"處理中...");
    }
    DrawTextHelper(hdcMem, btnText,

                   optX, optY, optW, optH, g_FontHeader, COLOR_TEXT_PRI, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // 重新整理按鈕 (靠右)
    int refW = g_RefW;
    int refH = g_RefH;
    int refX = g_RefX;
    int refY = g_RefY;
    COLORREF refFill = g_RefreshBtnHover ? COLOR_LIST_HOVER : COLOR_CARD;
    DrawRoundedRect(hdcMem, refX, refY, refW, refH, Scale(8), Scale(8), refFill, COLOR_CARD_BORDER, 1);
    DrawTextHelper(hdcMem, L"↻", refX, refY - Scale(1), refW, refH, g_FontTitle, COLOR_TEXT_PRI, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // === 行程清單區段標題與分頁 ===
    int sepY = g_ListY - Scale(31);
    HPEN hSepPen = CreatePen(PS_SOLID, 1, COLOR_LIST_SEP);
    HPEN hOldSepPen = (HPEN)SelectObject(hdcMem, hSepPen);
    MoveToEx(hdcMem, g_ListX, sepY, NULL);
    LineTo(hdcMem, g_ListX + g_ListW, sepY);
    SelectObject(hdcMem, hOldSepPen);
    DeleteObject(hSepPen);

    // 繪製篩選分頁 Tabs
    int tabY = g_TabY;
    int tabH = g_TabH;
    int tabW[4] = { g_TabWArr[0], g_TabWArr[1], g_TabWArr[2], g_TabWArr[3] };
    const WCHAR* tabText[4] = {L"全部行程", L"安全可關閉", L"建議保留", L"系統核心"};
    int tabX = g_ListX;

    for (int i = 0; i < 4; i++) {
        BOOL isActive = (g_Filter == i);
        BOOL isHover = (g_HoveredTab == i);
        
        COLORREF tabBg = isActive ? COLOR_ACCENT_BG : (isHover ? COLOR_LIST_HOVER : COLOR_BG);
        COLORREF tabBorder = isActive ? COLOR_ACCENT : COLOR_CARD_BORDER;
        COLORREF tabTextCol = isActive ? COLOR_TEXT_PRI : COLOR_TEXT_SEC;
        
        DrawRoundedRect(hdcMem, tabX, tabY, tabW[i], tabH, Scale(6), Scale(6), tabBg, tabBorder, 1);
        DrawTextHelper(hdcMem, tabText[i], tabX, tabY, tabW[i], tabH, g_FontNormal, tabTextCol, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        tabX += tabW[i] + Scale(8);
    }

    // 搜尋框背景與邊框
    int searchBoxY = g_TabY + (g_TabH - Scale(26)) / 2;
    COLORREF searchBg = RGB(48, 52, 64);
    DrawRoundedRect(hdcMem, g_SearchX, searchBoxY, g_SearchW, Scale(26), Scale(6), Scale(6), searchBg, COLOR_CARD_BORDER, 1);
}

// 繪製行程清單 (標題列、可見的列與捲軸)
void DrawProcessList(HDC hdcMem) {
    // === 行程清單標題列 ===
    int listHeaderY = g_ListY - Scale(26);
    int listHeaderH = Scale(18);
    // 右側欄位內容長度固定，使用固定寬度；剩餘空間全部給名稱欄
    int col2W = Scale(80);
    int col3W = Scale(104);
    int col4W = Scale(72);
    int actionX = g_ListX + g_ListW - Scale(75);
    int col4X = actionX - col4W;
    int col3X = col4X - col3W;
    int col2X = col3X - col2W;
    int col1X = g_ListX + Scale(10);
    int col1W = col2X - col1X;

    DrawTextHelper(hdcMem, L"行程名稱 (PID)", col1X, listHeaderY, col1W, listHeaderH, g_FontSmall, COLOR_TEXT_MUTED, DT_LEFT | DT_SINGLELINE);
    DrawTextHelper(hdcMem, L"實體記憶體 ▼", col2X, listHeaderY, col2W, listHeaderH, g_FontSmall, COLOR_TEXT_MUTED, DT_LEFT | DT_SINGLELINE);
    DrawTextHelper(hdcMem, L"安全等級", col3X, listHeaderY, col3W, listHeaderH, g_FontSmall, COLOR_TEXT_MUTED, DT_LEFT | DT_SINGLELINE);
    DrawTextHelper(hdcMem, L"運行時長", col4X, listHeaderY, col4W, listHeaderH, g_FontSmall, COLOR_TEXT_MUTED, DT_LEFT | DT_SINGLELINE);
    DrawTextHelper(hdcMem, L"操作", actionX, listHeaderY, Scale(60), listHeaderH, g_FontSmall, COLOR_TEXT_MUTED, DT_CENTER | DT_SINGLELINE);

    // === 行程清單內容 ===
    int listX = g_ListX;
    int listY = g_ListY;
    int listW = g_ListW;
    int listH = g_ListH;
    int rowH = g_RowH;

    // 在既有的重繪範圍內再限制於清單區域
    int savedDC = SaveDC(hdcMem);
    IntersectClipRect(hdcMem, listX, listY, listX + listW, listY + listH);

    int firstRow = max(0, g_ScrollOffset / rowH);
    int lastRow = min(g_FilteredProcessCount - 1, (g_ScrollOffset + listH) / rowH);
    for (int i = firstRow; i <= lastRow; i++) {
        int rowY = listY + i * rowH - g_ScrollOffset;
        RECT rowBounds = {listX, rowY, listX + listW, rowY + rowH};
        if (!RectVisible(hdcMem, &rowBounds)) continue; // 不在重繪範圍內

        ProcessInfo* proc = &g_FilteredProcesses[i];
        BOOL isRowHover = (g_HoveredRow == i);

        COLORREF rowBg = isRowHover ? COLOR_LIST_HOVER : COLOR_BG;
        RECT rowRect = {listX, rowY, listX + listW, rowY + rowH};
        HBRUSH hRowBrush = CreateSolidBrush(rowBg);
        FillRect(hdcMem, &rowRect, hRowBrush);
        DeleteObject(hRowBrush);

        HPEN hRowPen = CreatePen(PS_SOLID, 1, COLOR_LIST_SEP);
        HPEN hOldRowPen = (HPEN)SelectObject(hdcMem, hRowPen);
        MoveToEx(hdcMem, listX, rowY + rowH - 1, NULL);
        LineTo(hdcMem, listX + listW, rowY + rowH - 1);
        SelectObject(hdcMem, hOldRowPen);
        DeleteObject(hRowPen);

        int iconD = Scale(26);
        int iconX = listX + Scale(10);
        int iconY = rowY + (rowH - iconD) / 2;
        COLORREF badgeBg = (proc->safety == SAFETY_CRITICAL) ? COLOR_CRITICAL_BG : 
                          ((proc->safety == SAFETY_PROTECTED) ? COLOR_PROTECT_BG :
                          ((proc->safety == SAFETY_CAUTION) ? COLOR_CAUTION_BG : COLOR_SAFE_BG));
        COLORREF badgeBorder = (proc->safety == SAFETY_CRITICAL) ? COLOR_CRITICAL : 
                             ((proc->safety == SAFETY_PROTECTED) ? COLOR_PROTECT :
                             ((proc->safety == SAFETY_CAUTION) ? COLOR_CAUTION : COLOR_SAFE));
        
        DrawRoundedRect(hdcMem, iconX, iconY, iconD, iconD, iconD, iconD, badgeBg, badgeBorder, 1);
        
        WCHAR initial[2] = {L'\0', L'\0'};
        if (proc->name[0] != L'\0') initial[0] = towupper(proc->name[0]);
        DrawTextHelper(hdcMem, initial, iconX, iconY - Scale(1), iconD, iconD, g_FontHeader, COLOR_TEXT_PRI, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

        int nameX = iconX + iconD + Scale(10);
        int nameW = max(Scale(40), col2X - nameX - Scale(10));
        DrawTextHelper(hdcMem, proc->name, nameX, rowY + Scale(8), nameW, Scale(18), g_FontHeader, COLOR_TEXT_PRI, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
        
        WCHAR pidBuf[64];
        swprintf(pidBuf, 64, L"PID: %u", proc->pid);
        DrawTextHelper(hdcMem, pidBuf, nameX, rowY + Scale(24), nameW, Scale(15), g_FontSmall, COLOR_TEXT_SEC, DT_LEFT | DT_SINGLELINE);

        double memMB = (double)proc->memoryUsage / (1024.0 * 1024.0);
        WCHAR memBuf[64];
        if (memMB >= 1024.0) swprintf(memBuf, 64, L"%.2f GB", memMB / 1024.0);
        else swprintf(memBuf, 64, L"%.1f MB", memMB);
        DrawTextHelper(hdcMem, memBuf, col2X, rowY + (rowH - Scale(18)) / 2, col2W, Scale(18), g_FontNormal, COLOR_TEXT_PRI, DT_LEFT | DT_SINGLELINE);

        COLORREF labelCol = badgeBorder;
        const WCHAR* labelText = (proc->safety == SAFETY_CRITICAL) ? L"● 核心不可關閉" : 
                                ((proc->safety == SAFETY_PROTECTED) ? L"✓ 安全保護中" :
                                ((proc->safety == SAFETY_CAUTION) ? L"▲ 建議保留" : L"✓ 安全可關閉"));
        DrawTextHelper(hdcMem, labelText, col3X, rowY + (rowH - Scale(18)) / 2, col3W, Scale(18), g_FontNormal, labelCol, DT_LEFT | DT_SINGLELINE);

        // 行程歷時顯示
        DrawTextHelper(hdcMem, proc->runDuration, col4X, rowY + (rowH - Scale(18)) / 2, col4W, Scale(18), g_FontNormal, COLOR_TEXT_SEC, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

        int btnW = Scale(60);
        int btnH = Scale(24);
        int btnX = listX + listW - btnW - Scale(15);
        int btnY = rowY + (rowH - btnH) / 2;

        if (proc->safety == SAFETY_CRITICAL) {
            DrawTextHelper(hdcMem, L"系統鎖定", btnX, btnY, btnW, btnH, g_FontNormal, COLOR_TEXT_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else if (proc->safety == SAFETY_PROTECTED) {
            DrawRoundedRect(hdcMem, btnX, btnY, btnW, btnH, Scale(6), Scale(6), COLOR_PROTECT_BG, COLOR_PROTECT, 1);
            DrawTextHelper(hdcMem, L"已保護", btnX, btnY - Scale(1), btnW, btnH, g_FontNormal, COLOR_PROTECT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else {
            BOOL isBtnHover = (g_HoveredBtn && g_HoveredBtnRow == i);
            COLORREF borderCol = (proc->safety == SAFETY_CAUTION) ? COLOR_CAUTION : COLOR_SAFE;
            COLORREF fillCol = isBtnHover ? borderCol : COLOR_BG;
            COLORREF textCol = isBtnHover ? (proc->safety == SAFETY_CAUTION ? RGB(0,0,0) : COLOR_TEXT_PRI) : borderCol;
            DrawRoundedRect(hdcMem, btnX, btnY, btnW, btnH, Scale(6), Scale(6), fillCol, borderCol, 1);
            DrawTextHelper(hdcMem, L"結束", btnX, btnY - Scale(1), btnW, btnH, g_FontNormal, textCol, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    }

    RestoreDC(hdcMem, savedDC);

    int scrollBarX = listX + listW - Scale(8);
    int scrollBarW = Scale(6);
    DrawRoundedRect(hdcMem, scrollBarX, listY, scrollBarW, listH, Scale(3), Scale(3), COLOR_SCROLL_BAR, 0, 0);

    int totalListHeight = g_FilteredProcessCount * rowH;
    if (totalListHeight > listH) {
        int thumbH = (listH * listH) / totalListHeight;
        if (thumbH < Scale(20)) thumbH = Scale(20);
        int maxOffset = totalListHeight - listH;
        int thumbY = listY + (g_ScrollOffset * (listH - thumbH)) / maxOffset;

        COLORREF thumbCol = g_IsDraggingScroll ? COLOR_TEXT_PRI : COLOR_SCROLL_THM;
        DrawRoundedRect(hdcMem, scrollBarX, thumbY, scrollBarW, thumbH, Scale(3), Scale(3), thumbCol, 0, 0);
    }

}

// 右上角檢視切換鈕的位置
RECT ViewTabRect(int index) {
    int w = Scale(100), gap = Scale(8);
    int x = g_RightX + g_RightW - (w * 2 + gap) + index * (w + gap);
    RECT r = {x, Scale(18), x + w, Scale(46)};
    return r;
}

// 地圖檢視的兩個按鈕：掃描、釋放待命快取
RECT MapButtonRect(int index) {
    int gap = Scale(10);
    int w = (g_ListW - gap) / 2;
    int x = g_ListX + index * (w + gap);
    RECT r = {x, g_OptY, x + w, g_OptY + g_OptH};
    return r;
}

void DrawViewTabs(HDC hdc) {
    const WCHAR* text[2] = { L"行程清單", L"記憶體地圖" };
    for (int i = 0; i < 2; i++) {
        RECT r = ViewTabRect(i);
        BOOL active = (g_View == i);
        DrawRoundedRect(hdc, r.left, r.top, r.right - r.left, r.bottom - r.top, Scale(6), Scale(6),
                        active ? COLOR_ACCENT_BG : (g_HoveredView == i ? COLOR_LIST_HOVER : COLOR_BG),
                        active ? COLOR_ACCENT : COLOR_CARD_BORDER, 1);
        DrawTextHelper(hdc, text[i], r.left, r.top, r.right - r.left, r.bottom - r.top, g_FontNormal,
                       active ? COLOR_TEXT_PRI : COLOR_TEXT_SEC, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

// 地圖用色：空閒、待命、行程與檔案、核心
static const COLORREF g_MapColors[4] = { RGB(16, 185, 129), RGB(14, 116, 200), RGB(92, 92, 108), RGB(168, 60, 60) };
#define COLOR_MAP_WHOLE RGB(200, 255, 110) // 完整空閒的 2 MB 區塊

// 依可用空間選擇格子大小並產生像素；每格顏色為區塊內各類頁面的加權平均
void BuildMapPixels(int width, int height) {
    free(g_MapPixels);
    g_MapPixels = NULL;
    if (!g_Map || g_Map->blockCount == 0 || width < 16 || height < 16) return;
    DWORD* pixels = malloc((size_t)width * height * sizeof(DWORD));
    if (!pixels) return;

    int cell = 0, cols = 0;
    size_t cells = 0;
    for (g_MapUnit = 1; cell == 0; g_MapUnit++) {
        cells = (g_Map->blockCount + g_MapUnit - 1) / g_MapUnit;
        for (int c = Scale(14); c >= 3; c--) {
            cols = width / c;
            if (cols > 0 && (cells + cols - 1) / cols * c <= (size_t)height) { cell = c; break; }
        }
        if (cell) break;
    }

    const DWORD background = RGB(18, 15, 15); // DIB 為 BGR 順序，等同 COLOR_BG
    for (int i = 0; i < width * height; i++) pixels[i] = background;
    int gap = cell >= 4 ? 1 : 0;
    for (size_t n = 0; n < cells; n++) {
        ULONG counts[4] = {0};
        for (size_t b = n * g_MapUnit; b < (n + 1) * g_MapUnit && b < g_Map->blockCount; b++) {
            counts[0] += g_Map->blocks[b].freePages;
            counts[1] += g_Map->blocks[b].standbyPages;
            counts[2] += g_Map->blocks[b].userPages;
            counts[3] += g_Map->blocks[b].kernelPages;
        }
        ULONG total = counts[0] + counts[1] + counts[2] + counts[3];
        ULONG r = 0, g = 0, bl = 0;
        for (int k = 0; k < 4; k++) {
            r += GetRValue(g_MapColors[k]) * counts[k];
            g += GetGValue(g_MapColors[k]) * counts[k];
            bl += GetBValue(g_MapColors[k]) * counts[k];
        }
        COLORREF color = counts[0] == total ? COLOR_MAP_WHOLE : RGB(r / total, g / total, bl / total);
        DWORD pixel = (GetRValue(color) << 16) | (GetGValue(color) << 8) | GetBValue(color);
        int x0 = (int)(n % cols) * cell, y0 = (int)(n / cols) * cell;
        for (int y = y0; y < y0 + cell - gap; y++) {
            for (int x = x0; x < x0 + cell - gap; x++) pixels[y * width + x] = pixel;
        }
    }
    g_MapPixels = pixels;
    g_MapPixelsW = width;
    g_MapPixelsH = height;
}

void InvalidateMapPixels() {
    free(g_MapPixels);
    g_MapPixels = NULL;
}

// 繪製右側的記憶體地圖檢視
void DrawMapView(HDC hdc) {
    // 按鈕
    BOOL busy = g_IsOptimizing || g_MapScanning;
    WCHAR purgeText[64] = L"釋放待命快取";
    if (g_ExpMeasuring) {
        int elapsed = (int)((GetTickCount64() - g_ExpDoneTick) / 1000);
        swprintf(purgeText, 64, L"測量中，剩餘 %d 秒", max(0, MEASURE_SECONDS - elapsed));
    } else if (g_IsOptimizing) {
        wcscpy(purgeText, L"處理中...");
    }
    const WCHAR* text[2] = { g_MapScanning ? L"掃描中..." : L"重新掃描", purgeText };
    COLORREF accent[2] = { COLOR_ACCENT, COLOR_CAUTION };
    for (int i = 0; i < 2; i++) {
        RECT r = MapButtonRect(i);
        BOOL hover = (g_HoveredMapBtn == i && !busy);
        DrawRoundedRect(hdc, r.left, r.top, r.right - r.left, r.bottom - r.top, Scale(8), Scale(8),
                        busy ? COLOR_CARD : (hover ? accent[i] : COLOR_BG), busy ? COLOR_CARD_BORDER : accent[i], 1);
        DrawTextHelper(hdc, text[i], r.left, r.top, r.right - r.left, r.bottom - r.top, g_FontHeader,
                       busy ? COLOR_TEXT_SEC : (hover ? (i ? RGB(0, 0, 0) : COLOR_TEXT_PRI) : accent[i]), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    int x = g_ListX, y = g_OptY + g_OptH + Scale(12), w = g_ListW;
    if (g_MapSummary.error != FRAG_OK || !g_Map) {
        WCHAR msg[160];
        COLORREF color = COLOR_CAUTION;
        switch (g_MapSummary.error) {
            case FRAG_NO_PRIVILEGE: wcscpy(msg, L"無法掃描：需要以系統管理員身分執行。"); break;
            case FRAG_MISMATCH:
                swprintf(msg, 160, L"掃描結果與系統統計不符，不予顯示（空閒 %.0f / %.0f MB，待命 %.0f / %.0f MB）。",
                         g_MapSummary.freePages / 256.0, g_MapSummary.kernelFree / 256.0,
                         g_MapSummary.standbyPages / 256.0, g_MapSummary.kernelStandby / 256.0);
                break;

            case FRAG_NO_MEMORY: wcscpy(msg, L"可用記憶體不足，無法掃描。"); break;
            case FRAG_UNSUPPORTED: swprintf(msg, 160, L"此 Windows 版本不支援 (NTSTATUS 0x%08lX)。", (ULONG)g_MapSummary.status); break;
            default: wcscpy(msg, g_MapScanning ? L"正在掃描實體記憶體..." : L"尚未掃描。"); color = COLOR_TEXT_SEC;
        }
        DrawTextHelper(hdc, msg, x, y + Scale(20), w, Scale(24), g_FontNormal, color, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }

    // 各種大小的連續空間
    const FragSummary* s = &g_MapSummary;
    const double MB = 256.0; // 每 MB 的頁數
    const WCHAR* heads[4] = { L"連續區塊大小", L"目前連續空間", L"釋放待命後上限", L"碎片率" };
    const WCHAR* sizes[FRAG_ORDERS] = { L"64 KB", L"256 KB", L"1 MB", L"2 MB" };
    int colW = w / 4, rowH = Scale(18);
    WCHAR buf[160];
    for (int c = 0; c < 4; c++) DrawTextHelper(hdc, heads[c], x + c * colW, y, colW, rowH, g_FontSmall, COLOR_TEXT_MUTED, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    for (int o = 0; o < FRAG_ORDERS; o++) {
        int rowY = y + (o + 1) * rowH;
        double percent = FragPercent(s, o);
        DrawTextHelper(hdc, sizes[o], x, rowY, colW, rowH, g_FontNormal, COLOR_TEXT_PRI, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        swprintf(buf, 160, L"%.1f MB", s->contiguousFree[o] / MB);
        DrawTextHelper(hdc, buf, x + colW, rowY, colW, rowH, g_FontNormal, COLOR_SAFE, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        swprintf(buf, 160, L"%.1f MB", s->contiguousAvail[o] / MB);
        DrawTextHelper(hdc, buf, x + colW * 2, rowY, colW, rowH, g_FontNormal, COLOR_ACCENT_HOV, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (percent >= 0.0) swprintf(buf, 160, L"%.1f%%", percent);
        else wcscpy(buf, L"--");
        DrawTextHelper(hdc, buf, x + colW * 3, rowY, colW, rowH, g_FontNormal, COLOR_TEXT_PRI, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }
    y += rowH * (FRAG_ORDERS + 1) + Scale(6);
    int mapY = y + rowH * 2 + Scale(4);
    int mapH = g_StatusY - Scale(8) - mapY;
    if (!g_MapPixels || g_MapPixelsW != w || g_MapPixelsH != mapH) BuildMapPixels(w, mapH);

    swprintf(buf, 160, L"空閒 %.0f MB，最大連續區 %.1f MB。每格 %d MB，掃描於 %02d:%02d:%02d", s->freePages / MB, s->longestRun / MB,
             g_MapUnit * 2, g_MapTime.wHour, g_MapTime.wMinute, g_MapTime.wSecond);
    DrawTextHelper(hdc, buf, x, y, w, rowH, g_FontNormal, COLOR_TEXT_SEC, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    // 圖例
    const WCHAR* legend[5] = { L"完整空閒", L"空閒", L"待命", L"行程/檔案", L"核心" };
    int legendX = x;
    for (int i = 0; i < 5; i++) {
        RECT box = {legendX, y + rowH + Scale(5), legendX + Scale(9), y + rowH + Scale(14)};
        HBRUSH hBrush = CreateSolidBrush(i == 0 ? COLOR_MAP_WHOLE : g_MapColors[i - 1]);
        FillRect(hdc, &box, hBrush);
        DeleteObject(hBrush);
        SIZE size;
        DrawTextHelper(hdc, legend[i], legendX + Scale(13), y + rowH, Scale(80), rowH, g_FontSmall, COLOR_TEXT_SEC, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        GetTextExtentPoint32W(hdc, legend[i], (int)wcslen(legend[i]), &size);
        legendX += Scale(13) + size.cx + Scale(14);
    }

    if (g_MapPixels) {
        BITMAPINFO bmi = {0};
        bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -mapH;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        SetDIBitsToDevice(hdc, x, mapY, w, mapH, 0, 0, 0, mapH, g_MapPixels, &bmi, DIB_RGB_COLORS);
    }
}

// 釋放雙緩衝
void FreeBackBuffer() {
    if (!g_BackDC) return;
    SelectObject(g_BackDC, g_BackOldBitmap);
    DeleteObject(g_BackBitmap);
    DeleteDC(g_BackDC);
    g_BackDC = NULL;
    g_BackBitmap = NULL;
    g_BackSize.cx = g_BackSize.cy = 0;
}

// 視窗客製化繪製：雙緩衝重複使用，且只重畫 dirty 範圍
void OnPaint(HWND hwnd, HDC hdc, const RECT* dirty) {
    RECT client;
    GetClientRect(hwnd, &client);
    if (client.right <= 0 || client.bottom <= 0 || IsRectEmpty(dirty)) return;

    // 視窗大小改變時才重新建立緩衝；此時系統一定會要求完整重繪
    RECT area = *dirty;
    if (!g_BackDC || g_BackSize.cx != client.right || g_BackSize.cy != client.bottom) {
        FreeBackBuffer();
        g_BackDC = CreateCompatibleDC(hdc);
        g_BackBitmap = CreateCompatibleBitmap(hdc, client.right, client.bottom);
        if (!g_BackDC || !g_BackBitmap) {
            if (g_BackDC) DeleteDC(g_BackDC);
            if (g_BackBitmap) DeleteObject(g_BackBitmap);
            g_BackDC = NULL;
            g_BackBitmap = NULL;
            return;
        }
        g_BackOldBitmap = (HBITMAP)SelectObject(g_BackDC, g_BackBitmap);
        g_BackSize.cx = client.right;
        g_BackSize.cy = client.bottom;
        area = client; // 新緩衝沒有內容，全部重畫
    }

    int savedDC = SaveDC(g_BackDC);
    IntersectClipRect(g_BackDC, area.left, area.top, area.right, area.bottom);

    HBRUSH hBgBrush = CreateSolidBrush(COLOR_BG);
    FillRect(g_BackDC, &area, hBgBrush);
    DeleteObject(hBgBrush);

    // 各區塊只在與重繪範圍重疊時才繪製
    RECT titleRect = {0, 0, client.right, g_CardY};
    RECT cardsRect = {0, g_CardY, g_RightX, client.bottom};
    RECT controlsRect = {g_RightX, 0, client.right, g_ListY};
    RECT listRect = {g_RightX, g_ListY - Scale(26), client.right, client.bottom};
    RECT statusRect = {0, g_StatusY, client.right, client.bottom};

    if (RectVisible(g_BackDC, &titleRect)) {
        DrawTextHelper(g_BackDC, L"管理員模式運行", Scale(20), Scale(15), Scale(600), Scale(30), g_FontTitle, COLOR_TEXT_PRI, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }
    if (RectVisible(g_BackDC, &cardsRect)) DrawCards(g_BackDC);
    if (RectVisible(g_BackDC, &titleRect)) DrawViewTabs(g_BackDC);
    RECT mapRect = {g_RightX, g_CardY, client.right, g_StatusY};
    if (g_View == VIEW_MAP) {
        if (RectVisible(g_BackDC, &mapRect)) DrawMapView(g_BackDC);
    } else if (RectVisible(g_BackDC, &controlsRect)) {
        DrawControls(g_BackDC);
    }
    if (RectVisible(g_BackDC, &statusRect)) {
        DrawTextHelper(g_BackDC, g_StatusMessage, g_Padding, g_StatusY, g_AvailableW, Scale(18), g_FontNormal, g_StatusColor, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    if (g_View == VIEW_PROCESSES && RectVisible(g_BackDC, &listRect)) DrawProcessList(g_BackDC);

    RestoreDC(g_BackDC, savedDC);
    BitBlt(hdc, area.left, area.top, area.right - area.left, area.bottom - area.top, g_BackDC, area.left, area.top, SRCCOPY);
}

// 只重繪指定矩形
void InvalidateArea(HWND hwnd, int x, int y, int w, int h) {
    RECT r = {x, y, x + w, y + h};
    InvalidateRect(hwnd, &r, FALSE);
}

// 只重繪清單中的一列
void InvalidateRow(HWND hwnd, int row) {
    if (row < 0) return;
    RECT list = {g_ListX, g_ListY, g_ListX + g_ListW, g_ListY + g_ListH};
    RECT r = {g_ListX, g_ListY + row * g_RowH - g_ScrollOffset, g_ListX + g_ListW, 0};
    r.bottom = r.top + g_RowH;
    if (IntersectRect(&r, &r, &list)) InvalidateRect(hwnd, &r, FALSE);
}

// 更新狀態列訊息，clearAfterMs 為 0 代表不自動清除 (僅限 UI 執行緒呼叫)
void SetStatus(HWND hwnd, COLORREF color, UINT clearAfterMs, const WCHAR* text) {
    lstrcpynW(g_StatusMessage, text, 256);
    g_StatusColor = color;
    if (clearAfterMs > 0) SetTimer(hwnd, TIMER_CLEAR_STATUS, clearAfterMs, NULL);
    else KillTimer(hwnd, TIMER_CLEAR_STATUS);
    InvalidateRect(hwnd, NULL, FALSE);
}

// 背景掃描的結果
typedef struct {
    FragSummary summary;
    FragMap* map;
} MapResult;

// 掃描並把地圖交給 UI 執行緒；只能在背景執行緒呼叫
void ScanAndPost(HWND hwnd, FragSummary* summary) {
    MapResult* result = calloc(1, sizeof(MapResult));
    FragScan(summary, result ? &result->map : NULL);
    if (!result) return;
    result->summary = *summary;
    if (!PostMessageW(hwnd, WM_APP_MAP_READY, 0, (LPARAM)result)) {
        free(result->map);
        free(result);
    }
}

DWORD WINAPI MapScanThreadFunc(LPVOID lpParam) {
    FragSummary summary;
    ScanAndPost((HWND)lpParam, &summary);
    return 0;
}

BOOL StartBackground(HWND hwnd, LPTHREAD_START_ROUTINE func) {
    HANDLE hThread = CreateThread(NULL, 0, func, hwnd, 0, NULL);
    if (!hThread) return FALSE;
    CloseHandle(hThread);
    return TRUE;
}

void StartMapScan(HWND hwnd) {
    if (g_MapScanning || g_IsOptimizing) return;
    g_MapScanning = StartBackground(hwnd, MapScanThreadFunc);
    InvalidateRect(hwnd, NULL, FALSE);
}

// 切換右側檢視；第一次進入地圖時自動掃描
void SwitchView(HWND hwnd, int view) {
    if (g_View == view) return;
    g_View = view;
    g_HoveredTab = g_HoveredRow = g_HoveredBtnRow = g_HoveredMapBtn = -1;
    g_HoveredBtn = g_OptimizeBtnHover = g_OptimizeBtnActive = g_RefreshBtnHover = FALSE;
    ShowWindow(g_hSearchEdit, view == VIEW_PROCESSES ? SW_SHOW : SW_HIDE);
    if (view == VIEW_MAP && g_MapSummary.error == FRAG_NOT_SCANNED) StartMapScan(hwnd);
    InvalidateRect(hwnd, NULL, FALSE);
}

// 實驗的背景工作：掃描、執行變更、再掃描
DWORD WINAPI ExperimentThreadFunc(LPVOID lpParam) {
    HWND hwnd = (HWND)lpParam;
    LONG status = 0;
    BOOL ok = TRUE;
    ScanAndPost(hwnd, &g_Exp.frag[0]);
    if (g_Exp.mode == EXP_TRIM) g_Exp.trimmedCount = TrimWorkingSets(g_Exp.targets, g_Exp.targetCount);
    else if (g_Exp.mode == EXP_PURGE) ok = FragPurgeStandby(&status);
    if (ok) ScanAndPost(hwnd, &g_Exp.frag[1]);
    PostMessageW(hwnd, WM_APP_OPTIMIZE_DONE, (WPARAM)ok, (LPARAM)status);
    return 0;
}

DWORD WINAPI FinalScanThreadFunc(LPVOID lpParam) {
    ScanAndPost((HWND)lpParam, &g_Exp.frag[2]);
    PostMessageW((HWND)lpParam, WM_APP_FINAL_DONE, 0, 0);
    return 0;
}

// 記錄目前的記憶體狀態 (效能計數器沿用計時器每秒的取樣)
void TakeMemorySample(MemorySample* sample) {
    MemoryStats stats = {0};
    GetSystemMemoryStats(&stats);
    sample->availBytes = stats.availPhys;
    sample->targetBytes = GetTargetsWorkingSet(g_Exp.targets, g_Exp.targetCount);
    sample->counters = g_Counters;
}

// 開始一次實驗 (EXP_*)；對照組執行相同的測量，但不做任何變更
void StartExperiment(HWND hwnd, int mode) {
    if (g_IsOptimizing || g_MapScanning) return;

    ZeroMemory(&g_Exp, sizeof(g_Exp));
    g_Exp.mode = mode;
    for (int i = 0; i < 3; i++) g_Exp.frag[i].error = FRAG_NOT_SCANNED;

    if (mode == EXP_TRIM || mode == EXP_TRIM_CONTROL) {
        RefreshData(hwnd); // 取得最新的行程清單
        g_Exp.targetCount = SelectTrimTargets(g_AllProcesses, g_AllProcessCount, g_Exp.targets, MAX_TRIM_TARGETS);
        if (g_Exp.targetCount == 0) {
            SetStatus(hwnd, COLOR_ACCENT, 6000, L"沒有可清理的行程。");
            return;
        }
    }

    GetLocalTime(&g_Exp.startTime);
    TakeMemorySample(&g_Exp.before);
    int samples = min(g_ReadSampleCount, min(MEASURE_SECONDS, 60));
    double sum = 0.0;
    for (int i = 60 - samples; i < 60; i++) sum += g_PageReadHistory[i];
    g_Exp.readSamplesBefore = samples;
    g_Exp.readsBefore = samples > 0 ? sum / samples : 0.0;
    g_ExpReadSum = 0.0;
    g_ExpMeasuring = FALSE;
    g_ExpFinishing = FALSE;

    static const WCHAR* starting[] = {
        L"正在清理全部行程...", L"對照組測量中：不清理任何行程，只記錄數據...",
        L"正在釋放待命快取...", L"對照組測量中：不釋放快取，只記錄數據..."
    };
    g_IsOptimizing = StartBackground(hwnd, ExperimentThreadFunc);
    if (g_IsOptimizing) SetStatus(hwnd, COLOR_ACCENT_HOV, 0, starting[mode]);
    else SetStatus(hwnd, COLOR_CRITICAL, 5000, L"無法啟動背景工作，未執行任何變更。");
}

// 背景的變更與掃描已完成，開始測量
void OnExperimentApplied(HWND hwnd, BOOL ok, LONG status) {
    if (!ok) {
        g_IsOptimizing = FALSE;
        WCHAR msg[256];
        if (status == (LONG)0xC0000061) wcscpy(msg, L"無法釋放待命快取：需要以系統管理員身分執行。");
        else swprintf(msg, 256, L"無法釋放待命快取 (NTSTATUS 0x%08lX)。", (ULONG)status);
        SetStatus(hwnd, COLOR_CRITICAL, 8000, msg);
        return;
    }
    g_ExpDoneTick = GetTickCount64();
    g_ExpTicks = 0;
    g_ExpMeasuring = TRUE;
}

// 所有數據都已齊全：寫入 CSV 並顯示摘要
void FinishExperiment(HWND hwnd) {
    WCHAR msg[256];
    const double MB = 1024.0 * 1024.0;
    const FragSummary* f = g_Exp.frag;
    g_ExpFinishing = FALSE;
    g_IsOptimizing = FALSE;

    if (!AppendExperimentLog(&g_Exp)) {
        SetStatus(hwnd, COLOR_CRITICAL, 10000, L"測量完成，但無法寫入 experiment_log.csv。若檔案正在 Excel 中開啟，請先關閉再重做。");
    } else {
        const WCHAR* name = EXP_IS_CONTROL(g_Exp.mode) ? L"對照組" : (g_Exp.mode == EXP_PURGE ? L"釋放待命" : L"清理");
        if (f[0].error == FRAG_OK && f[1].error == FRAG_OK && f[2].error == FRAG_OK) {
            // 每 MB 為 256 頁
            swprintf(msg, 256, L"%ls完成（前→後→%d 秒後）：64 KB 連續空間 %.0f→%.0f→%.0f MB，2 MB %.0f→%.0f→%.0f MB。已存入 CSV",
                     name, MEASURE_SECONDS, f[0].contiguousFree[0] / 256.0, f[1].contiguousFree[0] / 256.0, f[2].contiguousFree[0] / 256.0,
                     f[0].contiguousFree[3] / 256.0, f[1].contiguousFree[3] / 256.0, f[2].contiguousFree[3] / 256.0);
        } else {
            swprintf(msg, 256, L"%ls完成：可用記憶體 %+.0f MB，硬分頁讀取 %.1f → %.1f 次/秒。已存入 CSV（無碎片數據）",
                     name, ((double)g_Exp.later.availBytes - (double)g_Exp.before.availBytes) / MB, g_Exp.readsBefore, g_Exp.readsLater);
        }
        SetStatus(hwnd, COLOR_SAFE, 20000, msg);
    }
    RefreshData(hwnd);
}

// 每秒取樣後呼叫：記錄「後」與「最終」數據
void UpdateExperiment(HWND hwnd) {
    if (!g_IsOptimizing || g_ExpFinishing) return;
    if (g_Counters.pageReadsValid) {
        g_ExpReadSum += g_Counters.pageReadsPerSec;
        g_Exp.readSamplesLater++;
    }
    if (!g_ExpMeasuring) return;

    g_ExpTicks++;
    if (g_ExpTicks == 1) {
        TakeMemorySample(&g_Exp.after);
        WCHAR msg[256];
        if (g_Exp.mode == EXP_TRIM) {
            swprintf(msg, 256, L"已清理 %d / %d 個行程，工作集減少 %.0f MB。正在觀察 %d 秒內的變化...", g_Exp.trimmedCount, g_Exp.targetCount,
                     ((double)g_Exp.before.targetBytes - (double)g_Exp.after.targetBytes) / (1024.0 * 1024.0), MEASURE_SECONDS);
            SetStatus(hwnd, COLOR_ACCENT_HOV, 0, msg);
        } else if (g_Exp.mode == EXP_PURGE) {
            swprintf(msg, 256, L"已釋放待命快取。正在觀察 %d 秒內的變化...", MEASURE_SECONDS);
            SetStatus(hwnd, COLOR_ACCENT_HOV, 0, msg);
        }
    }
    InvalidateArea(hwnd, g_RightX, g_OptY, g_RightW, g_OptH); // 更新倒數
    if (GetTickCount64() - g_ExpDoneTick < MEASURE_SECONDS * 1000ULL) return;

    TakeMemorySample(&g_Exp.later);
    if (g_Exp.readSamplesLater > 0) g_Exp.readsLater = g_ExpReadSum / g_Exp.readSamplesLater;
    g_ExpMeasuring = FALSE;
    g_ExpFinishing = TRUE;
    if (!StartBackground(hwnd, FinalScanThreadFunc)) FinishExperiment(hwnd);
}

// 清理全部行程前的確認
void ConfirmTrimAll(HWND hwnd) {
    if (g_IsOptimizing || g_MapScanning) return;
    if (MessageBoxW(hwnd, L"即將清理全部行程的工作集，包含使用中的程式與系統服務。白名單中的程式不會處理。\n\n"
                          L"• 不會關閉程式，也不會遺失資料。\n"
                          L"• 所有程式接下來可能短暫卡頓，並增加磁碟讀寫。\n"
                          L"• 清出的頁面多半會先進入待命，還要釋放待命快取才會變成空閒。\n\n要繼續嗎？",
                    L"清理全部行程", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
        StartExperiment(hwnd, EXP_TRIM);
    }
}

// 釋放待命快取前的確認
void ConfirmPurge(HWND hwnd) {
    if (g_IsOptimizing || g_MapScanning) return;
    WCHAR msg[512], amount[64] = L"目前的檔案快取";
    if (g_Counters.compositionValid) swprintf(amount, 64, L"約 %.1f GB 的檔案快取", (double)g_Counters.standbyBytes / (1024.0 * 1024.0 * 1024.0));
    swprintf(msg, 512, L"即將釋放%ls，以增加連續的空閒記憶體。\n\n"
                       L"• 不會關閉程式，也不會遺失資料。\n"
                       L"• 之後重新開啟程式或檔案時，需要從磁碟重新讀取，可能暫時變慢。\n"
                       L"• 待命記憶體本來就能隨時回收，釋放後電腦不一定會變快。\n\n要繼續嗎？", amount);
    if (MessageBoxW(hwnd, msg, L"釋放待命快取", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) StartExperiment(hwnd, EXP_PURGE);
}

// 在按鈕上按右鍵：以相同流程執行對照組
void ShowExperimentMenu(HWND hwnd, int x, int y, int controlMode) {
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) return;
    AppendMenuW(hMenu, MF_STRING | (g_IsOptimizing || g_MapScanning ? MF_GRAYED : 0), 1,
                controlMode == EXP_PURGE_CONTROL ? L"執行對照組測量（不釋放）" : L"執行對照組測量（不清理）");
    POINT pt = {x, y};
    ClientToScreen(hwnd, &pt);
    int cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
    DestroyMenu(hMenu);
    if (cmd == 1) StartExperiment(hwnd, controlMode);
}

// 收到新的掃描結果
void OnMapReady(HWND hwnd, MapResult* result) {
    free(g_Map);
    g_Map = result->map;
    g_MapSummary = result->summary;
    GetLocalTime(&g_MapTime);
    InvalidateMapPixels();
    free(result);
    if (g_View == VIEW_MAP) InvalidateRect(hwnd, NULL, FALSE);
}

// 依座標找出檢視切換鈕或地圖按鈕，找不到時回傳 -1
int HitTest2(RECT (*rectOf)(int), int x, int y) {
    POINT pt = {x, y};
    for (int i = 0; i < 2; i++) {
        RECT r = rectOf(i);
        if (PtInRect(&r, pt)) return i;
    }
    return -1;
}

// 結束行程的背景工作
typedef struct {
    HWND hwnd;
    ProcessInfo proc; // 複製一份，清單刷新後仍指向使用者選取的行程
    BOOL force;
    int result;
} CloseRequest;

DWORD WINAPI CloseThreadFunc(LPVOID lpParam) {
    CloseRequest* req = (CloseRequest*)lpParam;
    req->result = CloseTargetProcess(req->proc.pid, req->proc.createTime, req->force);
    if (!PostMessageW(req->hwnd, WM_APP_CLOSE_DONE, 0, (LPARAM)req)) free(req);
    return 0;
}

void StartCloseProcess(HWND hwnd, const ProcessInfo* proc, BOOL force) {
    CloseRequest* req = (CloseRequest*)malloc(sizeof(CloseRequest));
    HANDLE hThread = NULL;
    if (req) {
        req->hwnd = hwnd;
        req->proc = *proc;
        req->force = force;
        req->result = CLOSE_FAILED;
        hThread = CreateThread(NULL, 0, CloseThreadFunc, req, 0, NULL);
    }
    if (!hThread) {
        free(req);
        g_IsClosing = FALSE;
        SetStatus(hwnd, COLOR_CRITICAL, 5000, L"無法啟動背景工作，行程未結束。");
        return;
    }
    CloseHandle(hThread);
    g_IsClosing = TRUE;

    WCHAR msg[256];
    swprintf(msg, 256, L"正在結束行程 [%.120s] (PID: %u)...", proc->name, proc->pid);
    SetStatus(hwnd, COLOR_ACCENT_HOV, 0, msg);
}

// 使用者點擊「結束」：proc 必須是呼叫端的複本，因為確認視窗開啟時清單仍會刷新
void ConfirmAndCloseProcess(HWND hwnd, const ProcessInfo* proc) {
    if (g_IsClosing) return;
    g_IsClosing = TRUE; // 確認期間也不接受其他結束要求

    WCHAR msg[512];
    BOOL isCaution = (proc->safety == SAFETY_CAUTION);
    if (isCaution) {
        swprintf(msg, 512, L"您即將強行結束行程 [%.120s] (PID: %u)。\n\n這是一個系統服務或 Windows 元件，強行結束可能導致 Windows 桌面重啟、部分系統服務失效。確定要繼續嗎？", proc->name, proc->pid);
    } else {
        swprintf(msg, 512, L"確定要結束 [%.120s] (PID: %u) 嗎？\n\n有視窗的程式會先收到關閉要求，讓您有機會存檔；沒有視窗的背景行程會直接結束，未儲存的資料將會遺失。", proc->name, proc->pid);
    }
    if (MessageBoxW(hwnd, msg, isCaution ? L"系統安全警告" : L"結束行程", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        g_IsClosing = FALSE;
        return;
    }
    // Windows 元件 (如 explorer.exe) 收到 WM_CLOSE 的行為不同於一般程式，維持直接結束
    StartCloseProcess(hwnd, proc, isCaution);
}

// 背景結束工作完成
void OnCloseDone(HWND hwnd, const CloseRequest* req) {
    const ProcessInfo* proc = &req->proc;
    WCHAR msg[512];

    if (req->result == CLOSE_TIMEOUT) {
        swprintf(msg, 512, L"[%.120s] (PID: %u) 仍在執行，可能正在等待您存檔，或已縮小到系統匣。\n\n要強制結束嗎？未儲存的資料將會遺失。", proc->name, proc->pid);
        if (MessageBoxW(hwnd, msg, L"行程仍在執行", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
            StartCloseProcess(hwnd, proc, TRUE);
            return;
        }
        swprintf(msg, 512, L"已取消強制結束 [%.120s] (PID: %u)。", proc->name, proc->pid);
        SetStatus(hwnd, COLOR_TEXT_SEC, 5000, msg);
    } else if (req->result == CLOSE_OK) {
        swprintf(msg, 512, L"成功結束行程 [%.120s] (PID: %u)。", proc->name, proc->pid);
        SetStatus(hwnd, COLOR_SAFE, 5000, msg);
    } else if (req->result == CLOSE_STALE) {
        swprintf(msg, 512, L"行程 [%.120s] (PID: %u) 已自行結束。", proc->name, proc->pid);
        SetStatus(hwnd, COLOR_TEXT_SEC, 5000, msg);
    } else {
        swprintf(msg, 512, L"無法結束行程 [%.120s] (PID: %u)，可能是權限不足或受系統保護。", proc->name, proc->pid);
        SetStatus(hwnd, COLOR_CRITICAL, 5000, msg);
    }
    g_IsClosing = FALSE;
    RefreshData(hwnd);
}

// 在行程列上按右鍵：加入或移除白名單
void ShowWhitelistMenu(HWND hwnd, int x, int y) {
    if (g_RowH <= 0 || x < g_ListX || x > g_ListX + g_ListW || y < g_ListY || y >= g_ListY + g_ListH) return;
    int row = (y - g_ListY + g_ScrollOffset) / g_RowH;
    if (row < 0 || row >= g_FilteredProcessCount) return;

    ProcessInfo proc = g_FilteredProcesses[row]; // 選單開啟時清單仍會刷新，先複製
    BOOL listed = IsWhitelisted(proc.name);
    BOOL locked = (proc.safety == SAFETY_CRITICAL);

    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) return;
    AppendMenuW(hMenu, MF_STRING | (locked ? MF_GRAYED : 0), 1,
                locked ? L"系統核心行程，無需加入白名單" : (listed ? L"從白名單移除" : L"加入白名單保護"));
    POINT pt = {x, y};
    ClientToScreen(hwnd, &pt);
    int cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
    DestroyMenu(hMenu);
    if (cmd != 1) return;

    WCHAR msg[256];
    if (AddRemoveWhitelist(proc.name, !listed)) {
        swprintf(msg, 256, listed ? L"已將 [%.120s] 從白名單移除。" : L"已將 [%.120s] 加入白名單，所有同名行程都受到保護。", proc.name);
        SetStatus(hwnd, COLOR_SAFE, 5000, msg);
    } else {
        SetStatus(hwnd, COLOR_CRITICAL, 5000, L"白名單更新失敗：已達 64 筆上限，或無法寫入 whitelist.txt。");
    }
    RefreshData(hwnd);
}

// 主視窗程序
LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_CREATE: {
            g_Dpi = GetDpiForWindow(hwnd);
            UpdateFonts(hwnd);

            // 建立標準搜尋輸入方塊 (Edit Control)
            // 平移 70px 至 323
            g_hSearchEdit = CreateWindowExW(
                0, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT,
                0, 0, Scale(225), Scale(26),
                hwnd, (HMENU)IDC_SEARCH_EDIT, g_hInstance, NULL
            );

            // 設定搜尋編輯框的現代化字型
            SendMessageW(g_hSearchEdit, WM_SETFONT, (WPARAM)g_FontNormal, TRUE);

            // 使用系統 Cue Banner 增加搜尋提示文字
            SendMessageW(g_hSearchEdit, EM_SETCUEBANNER, TRUE, (LPARAM)L"🔍 輸入名稱模糊搜尋...");

            // 計算並初始化動態佈局
            UpdateLayout(hwnd);

            // 載入自訂白名單檔案
            LoadWhitelist();

            // 獲取初始資料
            GetSystemMemoryStats(&g_Stats);
            double pageFileLoad = 0.0;
            if (g_Stats.totalPageFile > 0) {
                pageFileLoad = ((double)(g_Stats.totalPageFile - g_Stats.availPageFile) / (double)g_Stats.totalPageFile) * 100.0;
            }
            for (int i = 0; i < 60; i++) {
                g_MemHistory[i] = (float)g_Stats.memoryLoad;
                g_PageHistory[i] = (float)pageFileLoad;
            }

            // 第一次取樣建立速率基準，之後每秒由計時器取樣
            SampleMemoryCounters(&g_Counters);

            RefreshData(hwnd);

            // 設定統計更新計時器 (每秒)
            SetTimer(hwnd, TIMER_STATS_UPDATE, 1000, NULL);
            // 設定行程更新計時器 (每8秒，且滑鼠不在行程上時才觸發)
            SetTimer(hwnd, TIMER_PROC_UPDATE, 8000, NULL);

            return 0;
        }

        case WM_DPICHANGED: {
            g_Dpi = LOWORD(wParam);
            UpdateFonts(hwnd);
            // 套用系統建議的視窗大小，再重新計算佈局
            RECT* suggested = (RECT*)lParam;
            SetWindowPos(hwnd, NULL, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            UpdateLayout(hwnd);
            RefreshData(hwnd);
            return 0;
        }

        // 修改輸入框背景與文字顏色 (配合深色主題)
        case WM_CTLCOLOREDIT: {
            HDC hdcEdit = (HDC)wParam;
            SetTextColor(hdcEdit, COLOR_TEXT_PRI);
            SetBkColor(hdcEdit, COLOR_CARD);
            static HBRUSH hEditBg = NULL;
            if (hEditBg) DeleteObject(hEditBg);
            hEditBg = CreateSolidBrush(COLOR_CARD);
            return (INT_PTR)hEditBg;
        }

        case WM_COMMAND: {
            // 處理搜尋編輯框內容改變
            if (LOWORD(wParam) == IDC_SEARCH_EDIT && HIWORD(wParam) == EN_CHANGE) {
                GetWindowTextW(g_hSearchEdit, g_SearchQuery, 128);
                ApplyFilterAndSearch();
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            break;
        }

        case WM_APP_OPTIMIZE_DONE: {
            OnExperimentApplied(hwnd, (BOOL)wParam, (LONG)lParam); // 後續由每秒計時器記錄數據
            return 0;
        }

        case WM_APP_FINAL_DONE: {
            FinishExperiment(hwnd);
            return 0;
        }

        case WM_APP_MAP_READY: {
            // 實驗期間的掃描不會與手動掃描同時進行，因此可直接清除旗標
            g_MapScanning = FALSE;
            OnMapReady(hwnd, (MapResult*)lParam);
            return 0;
        }

        case WM_APP_CLOSE_DONE: {
            CloseRequest* req = (CloseRequest*)lParam;
            OnCloseDone(hwnd, req);
            free(req);
            return 0;
        }

        case WM_GETMINMAXINFO: {
            // 限制最小尺寸避免內容重疊，但不超過螢幕工作區
            RECT work;
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
            MINMAXINFO* mmi = (MINMAXINFO*)lParam;
            mmi->ptMinTrackSize.x = min(Scale(MIN_WIDTH), (int)(work.right - work.left));
            mmi->ptMinTrackSize.y = min(Scale(MIN_HEIGHT), (int)(work.bottom - work.top));
            return 0;
        }

        case WM_TIMER: {
            if (wParam == TIMER_STATS_UPDATE) {
                // 每秒靜態更新記憶體統計資料，並移位更新折線圖歷史
                GetSystemMemoryStats(&g_Stats);
                
                for (int i = 0; i < 59; i++) {
                    g_MemHistory[i] = g_MemHistory[i + 1];
                    g_PageHistory[i] = g_PageHistory[i + 1];
                    g_PageReadHistory[i] = g_PageReadHistory[i + 1];
                }
                g_MemHistory[59] = (float)g_Stats.memoryLoad;
                g_PageHistory[59] = (float)((g_Stats.totalPageFile > 0)
                    ? ((double)(g_Stats.totalPageFile - g_Stats.availPageFile) / (double)g_Stats.totalPageFile) * 100.0
                    : 0.0);
                SampleMemoryCounters(&g_Counters);
                g_PageReadHistory[59] = g_Counters.pageReadsValid ? (float)g_Counters.pageReadsPerSec : 0.0f;
                if (!g_Counters.pageReadsValid) g_ReadSampleCount = 0;
                else if (g_ReadSampleCount < 60) g_ReadSampleCount++;

                UpdateExperiment(hwnd);
                
                // 只重繪左側卡片區
                RECT redrawRect = {0, g_CardY, g_RightX, g_StatusY};
                InvalidateRect(hwnd, &redrawRect, FALSE);
            }
            else if (wParam == TIMER_PROC_UPDATE) {
                // 若滑鼠不在行程清單上，才自動載入最新行程
                if (g_HoveredRow == -1 && !g_IsDraggingScroll && !IsIconic(hwnd)) {
                    RefreshData(hwnd);
                }
            }
            else if (wParam == TIMER_CLEAR_STATUS) {
                // 清除狀態訊息，還原成預設提示
                KillTimer(hwnd, TIMER_CLEAR_STATUS);
                wcscpy(g_StatusMessage, L"系統狀態：就緒。可清理行程或釋放待命快取，並比較碎片變化。");
                g_StatusColor = COLOR_TEXT_SEC;
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        }

        case WM_SIZE: {
            static BOOL wasMinimized = FALSE;
            if (wParam == SIZE_MINIMIZED) {
                wasMinimized = TRUE;
                return 0;
            }
            if (wasMinimized) {
                // 最小化期間暫停掃描行程，還原時立即補上最新資料
                wasMinimized = FALSE;
                RefreshData(hwnd);
            }
            // 重新計算佈局並重繪
            UpdateLayout(hwnd);
            ApplyFilterAndSearch();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }

        case WM_MOUSEMOVE: {
            int x = GET_X_LPARAM(lParam);
            int y = GET_Y_LPARAM(lParam);

            // 檢視切換鈕
            int hoverView = HitTest2(ViewTabRect, x, y);
            if (hoverView != g_HoveredView) {
                g_HoveredView = hoverView;
                InvalidateArea(hwnd, g_RightX, 0, g_RightW, g_CardY);
            }
            if (g_View == VIEW_MAP) {
                int hoverBtn = HitTest2(MapButtonRect, x, y);
                if (hoverBtn != g_HoveredMapBtn) {
                    g_HoveredMapBtn = hoverBtn;
                    InvalidateArea(hwnd, g_RightX, g_OptY, g_RightW, g_OptH);
                }
                TRACKMOUSEEVENT track = { sizeof(TRACKMOUSEEVENT), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&track);
                return 0;
            }

            // 1. 偵測一鍵加速按鈕
            BOOL inOpt = (x >= g_OptX && x <= g_OptX + g_OptW && y >= g_OptY && y <= g_OptY + g_OptH);
            if (inOpt != g_OptimizeBtnHover) {
                g_OptimizeBtnHover = inOpt;
                InvalidateArea(hwnd, g_OptX, g_OptY, g_OptW, g_OptH);
            }

            // 2. 偵測重新整理按鈕 (平移 70px)
            BOOL inRef = (x >= g_RefX && x <= g_RefX + g_RefW && y >= g_RefY && y <= g_RefY + g_RefH);
            if (inRef != g_RefreshBtnHover) {
                g_RefreshBtnHover = inRef;
                InvalidateArea(hwnd, g_RefX, g_RefY, g_RefW, g_RefH);
            }

            // 3. 偵測篩選分頁 Tabs (平移 70px)
            int tabY = g_TabY;
            int tabH = g_TabH;
            int tabW[4] = { g_TabWArr[0], g_TabWArr[1], g_TabWArr[2], g_TabWArr[3] };
            int tabX = g_ListX;
            int currentHoverTab = -1;

            for (int i = 0; i < 4; i++) {
                if (x >= tabX && x <= tabX + tabW[i] && y >= tabY && y <= tabY + tabH) {
                    currentHoverTab = i;
                    break;
                }
                tabX += tabW[i] + Scale(8);
            }

            if (currentHoverTab != g_HoveredTab) {
                g_HoveredTab = currentHoverTab;
                InvalidateArea(hwnd, g_ListX, g_TabY, g_SearchX - g_ListX, g_TabH);
            }

            // 4. 偵測行程清單區域內的滑鼠懸停
            int listX = g_ListX;
            int listY = g_ListY;
            int listW = g_ListW;
            int listH = g_ListH;
            int rowH = g_RowH;

            int prevHoveredRow = g_HoveredRow;
            BOOL prevHoveredBtn = g_HoveredBtn;
            int prevHoveredBtnRow = g_HoveredBtnRow;

            g_HoveredRow = -1;
            g_HoveredBtn = FALSE;
            g_HoveredBtnRow = -1;

            if (x >= listX && x <= listX + listW && y >= listY && y <= listY + listH) {
                int relativeY = y - listY + g_ScrollOffset;
                int rowIdx = relativeY / rowH;
                if (rowIdx >= 0 && rowIdx < g_FilteredProcessCount) {
                    g_HoveredRow = rowIdx;

                    // 偵測是否懸停在「結束」按鈕上
                    int btnW = Scale(60);
                    int btnH = Scale(24);
                    int btnX = listX + listW - btnW - Scale(15);
                    int rowTopY = listY + rowIdx * rowH - g_ScrollOffset;
                    int btnY = rowTopY + (rowH - btnH) / 2;

                    // 只有非核心且非白名單保護的行程有可點擊的結束按鈕
                    if (g_FilteredProcesses[rowIdx].safety != SAFETY_CRITICAL && g_FilteredProcesses[rowIdx].safety != SAFETY_PROTECTED) {
                        if (x >= btnX && x <= btnX + btnW && y >= btnY && y <= btnY + btnH) {
                            g_HoveredBtn = TRUE;
                            g_HoveredBtnRow = rowIdx;
                        }
                    }
                }
            }

            // 若懸停狀態改變，只重繪受影響的列
            if (g_HoveredRow != prevHoveredRow || g_HoveredBtn != prevHoveredBtn || g_HoveredBtnRow != prevHoveredBtnRow) {
                InvalidateRow(hwnd, prevHoveredRow);
                if (g_HoveredRow != prevHoveredRow) InvalidateRow(hwnd, g_HoveredRow);
            }

            // 5. 處理捲軸拖曳
            if (g_IsDraggingScroll) {
                int deltaY = y - g_DragStartY;
                int totalListHeight = g_FilteredProcessCount * rowH;
                int maxOffset = max(0, totalListHeight - listH);

                int thumbH = (listH * listH) / totalListHeight;
                if (thumbH < Scale(20)) thumbH = Scale(20);

                int scrollTrackH = listH - thumbH;
                if (scrollTrackH > 0) {
                    int newOffset = g_DragStartScrollOffset + (deltaY * maxOffset) / scrollTrackH;
                    if (newOffset < 0) newOffset = 0;
                    if (newOffset > maxOffset) newOffset = maxOffset;

                    if (g_ScrollOffset != newOffset) {
                        g_ScrollOffset = newOffset;
                        RECT listRect = {listX, listY, listX + listW, listY + listH};
                        InvalidateRect(hwnd, &listRect, FALSE);
                    }
                }
            }

            // 設定滑鼠離開視窗的追蹤
            TRACKMOUSEEVENT tme;
            tme.cbSize = sizeof(TRACKMOUSEEVENT);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);

            return 0;
        }

        case WM_MOUSELEAVE: {
            // 滑鼠離開，清除所有懸停高亮
            g_HoveredTab = -1;
            g_HoveredRow = -1;
            g_HoveredBtn = FALSE;
            g_HoveredBtnRow = -1;
            g_OptimizeBtnHover = FALSE;
            g_RefreshBtnHover = FALSE;
            g_HoveredView = -1;
            g_HoveredMapBtn = -1;
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }

        case WM_LBUTTONDOWN: {
            int x = GET_X_LPARAM(lParam);
            int y = GET_Y_LPARAM(lParam);

            int viewTab = HitTest2(ViewTabRect, x, y);
            if (viewTab != -1) {
                SwitchView(hwnd, viewTab);
                return 0;
            }
            if (g_View == VIEW_MAP) return 0; // 地圖按鈕在放開時觸發

            // 1. 按下一鍵優化
            if (g_OptimizeBtnHover && !g_IsOptimizing) {
                g_OptimizeBtnActive = TRUE;
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            // 2. 點擊篩選 Tab 分頁
            if (g_HoveredTab != -1) {
                g_Filter = g_HoveredTab;
                g_ScrollOffset = 0; // 重置滾動
                ApplyFilterAndSearch();
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            // 3. 點擊重新整理
            if (g_RefreshBtnHover) {
                RefreshData(hwnd);
                return 0;
            }

            // 4. 偵測並開始拖曳捲軸
            int listX = g_ListX;
            int listY = g_ListY;
            int listW = g_ListW;
            int listH = g_ListH;
            int rowH = g_RowH;
            int scrollBarX = listX + listW - Scale(8);
            int scrollBarW = Scale(6);

            int totalListHeight = g_FilteredProcessCount * rowH;

            if (totalListHeight > listH && x >= scrollBarX - Scale(2) && x <= scrollBarX + scrollBarW + Scale(2)) {
                int thumbH = (listH * listH) / totalListHeight;
                if (thumbH < Scale(20)) thumbH = Scale(20);
                int maxOffset = totalListHeight - listH;
                int thumbY = listY + (g_ScrollOffset * (listH - thumbH)) / maxOffset;

                if (y >= thumbY && y <= thumbY + thumbH) {
                    g_IsDraggingScroll = TRUE;
                    g_DragStartY = y;
                    g_DragStartScrollOffset = g_ScrollOffset;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, NULL, FALSE);
                }
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (g_View == VIEW_MAP) {
                int button = HitTest2(MapButtonRect, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                if (button == 0) StartMapScan(hwnd);
                else if (button == 1) ConfirmPurge(hwnd);
                return 0;
            }

            // 1. 放開一鍵加速按鈕
            if (g_OptimizeBtnActive) {
                g_OptimizeBtnActive = FALSE;
                if (g_OptimizeBtnHover) {
                    InvalidateRect(hwnd, NULL, FALSE);
                    ConfirmTrimAll(hwnd);
                } else {
                    InvalidateRect(hwnd, NULL, FALSE);
                }
                return 0;
            }

            // 2. 釋放捲軸拖曳
            if (g_IsDraggingScroll) {
                g_IsDraggingScroll = FALSE;
                ReleaseCapture();
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }

            // 3. 點擊結束行程按鈕
            if (g_HoveredBtn && g_HoveredBtnRow >= 0 && g_HoveredBtnRow < g_FilteredProcessCount) {
                // 複製一份：確認視窗開啟時計時器仍會刷新清單，不能保留指標
                ProcessInfo proc = g_FilteredProcesses[g_HoveredBtnRow];
                // 清單可能在滑鼠靜止時已刷新，重新確認此列仍可結束
                if (proc.safety != SAFETY_CRITICAL && proc.safety != SAFETY_PROTECTED) {
                    ConfirmAndCloseProcess(hwnd, &proc);
                }
                return 0;
            }
            break;
        }

        case WM_RBUTTONUP: {
            int x = GET_X_LPARAM(lParam);
            int y = GET_Y_LPARAM(lParam);
            if (g_View == VIEW_MAP) {
                if (HitTest2(MapButtonRect, x, y) == 1) ShowExperimentMenu(hwnd, x, y, EXP_PURGE_CONTROL);
                return 0;
            }
            if (x >= g_OptX && x <= g_OptX + g_OptW && y >= g_OptY && y <= g_OptY + g_OptH) ShowExperimentMenu(hwnd, x, y, EXP_TRIM_CONTROL);
            else ShowWhitelistMenu(hwnd, x, y);
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (g_View == VIEW_MAP) return 0;
            int zDelta = GET_WHEEL_DELTA_WPARAM(wParam);
            int listH = g_ListH > 0 ? g_ListH : Scale(315);
            int rowH = g_RowH > 0 ? g_RowH : Scale(45);
            int totalListHeight = g_FilteredProcessCount * rowH;

            if (totalListHeight > listH) {
                int maxOffset = totalListHeight - listH;
                // 一次滾動 2 列
                g_ScrollOffset -= (zDelta / 120) * rowH * 2;
                if (g_ScrollOffset < 0) g_ScrollOffset = 0;
                if (g_ScrollOffset > maxOffset) g_ScrollOffset = maxOffset;

                // 只更新清單部分以防閃爍
                int listX = g_ListX;
                int listY = g_ListY;
                int listW = g_ListW;
                RECT listRect = {listX, listY, listX + listW, listY + listH};
                InvalidateRect(hwnd, &listRect, FALSE);
            }
            return 0;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            OnPaint(hwnd, hdc, &ps.rcPaint);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_DESTROY: {
            FreeBackBuffer();
            InvalidateMapPixels();
            free(g_Map);
            g_Map = NULL;

            // 清理 GDI 字型資源
            if (g_FontTitle) DeleteObject(g_FontTitle);
            if (g_FontHeader) DeleteObject(g_FontHeader);
            if (g_FontNormal) DeleteObject(g_FontNormal);
            if (g_FontSmall) DeleteObject(g_FontSmall);

            KillTimer(hwnd, TIMER_STATS_UPDATE);
            KillTimer(hwnd, TIMER_PROC_UPDATE);
            KillTimer(hwnd, TIMER_CLEAR_STATUS);

            CloseMemoryCounters();

            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// 應用程式進入點
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    g_hInstance = hInstance;

    // 註冊視窗類別
    WNDCLASSEXW wcex;
    wcex.cbSize = sizeof(WNDCLASSEXW);
    wcex.style = CS_HREDRAW | CS_VREDRAW;
    wcex.lpfnWndProc = WndProc;
    wcex.cbClsExtra = 0;
    wcex.cbWndExtra = 0;
    wcex.hInstance     = hInstance;
    wcex.hIcon         = (HICON)LoadImageW(NULL, L"ramr.ico", IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE);
    wcex.hIconSm       = (HICON)LoadImageW(NULL, L"ramr.ico", IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE);
    wcex.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wcex.hbrBackground = NULL; // 自行繪製背景，防止白閃爍
    wcex.lpszMenuName  = NULL;
    wcex.lpszClassName = L"AntigravityMemoryOptimizerClass";

    if (!RegisterClassExW(&wcex)) {
        MessageBoxW(NULL, L"視窗類別註冊失敗！", L"錯誤", MB_ICONERROR);
        return 1;
    }

    // 視窗建立前先取得系統 DPI，初始大小才會正確縮放
    g_Dpi = GetDpiForSystem();

    // 為了計算真實的 client size，需使用 AdjustWindowRectEx（已加入 Scale 縮放支援）
    RECT wr = {0, 0, Scale(WIN_WIDTH), Scale(WIN_HEIGHT)};
    DWORD windowStyle = WS_OVERLAPPEDWINDOW; // 固定大小且沒有最大化按鈕
    /*
    DWORD windowStyle = WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME; // 固定大小且沒有最大化按鈕
    */
    AdjustWindowRectEx(&wr, windowStyle, FALSE, 0);

    // 計算視窗寬高
    int winWidth = wr.right - wr.left;
    int winHeight = wr.bottom - wr.top;

    // 🚀 加強功能：計算螢幕中央座標，讓程式開啟時自動居中
    int screenWidth = GetSystemMetrics(SM_CXSCREEN);
    int screenHeight = GetSystemMetrics(SM_CYSCREEN);
    int posX = (screenWidth - winWidth) / 2;
    int posY = (screenHeight - winHeight) / 2;

    // 建立主視窗
    HWND hwnd = CreateWindowExW(
        0, L"AntigravityMemoryOptimizerClass", L"記憶體碎片分析與優化",
        windowStyle, posX, posY, // 👈 將原來的 CW_USEDEFAULT 替換為置中座標
        winWidth, winHeight,
        NULL, NULL, hInstance, NULL
    );

    if (!hwnd) {
        MessageBoxW(NULL, L"主視窗建立失敗！", L"錯誤", MB_ICONERROR);
        return 1;
    }

    // 設定深色標題列 (DWM Immersive Dark Mode)
    // 適用於 Windows 11 與 Windows 10 Build 17763+
    BOOL useDarkMode = TRUE;
    #ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
    #define DWMWA_USE_IMMERSIVE_DARK_MODE 20
    #endif
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDarkMode, sizeof(useDarkMode));
    DwmSetWindowAttribute(hwnd, 19, &useDarkMode, sizeof(useDarkMode)); // 舊版 Win10 備用

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    // 主訊息迴圈
    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    return (int)msg.wParam;
}
