// GameAutoSuspend Native - 纯 Win32 C++ 实现，零 .NET / 零 VC++ 运行库依赖
// Windows 11 Fluent 风格：Mica 材质、圆角窗口、Segoe UI Variable、圆角胶囊按钮、卡片布局、系统强调色
// 编译：build_native.bat   授权：MIT
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <uxtheme.h>
#include <dwmapi.h>
#include <stdio.h>
#include <wchar.h>
#include <time.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <algorithm>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "kernel32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "advapi32.lib")

#ifndef PROCESS_SUSPEND_RESUME
#define PROCESS_SUSPEND_RESUME 0x0800
#endif

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#define DWMWCP_ROUND     2
#define DWMSBT_MAINWINDOW 2

#define IDT_POLL       1
#define IDT_CAPTURE    2
#define IDT_SBTRACK    3     // 滚动条拖拽期间的补绘定时器（子控件用）
#define IDT_SBCHECK    4     // 滚动条看门狗：系统绕过 WM_PAINT 重画后补回来

// 私有消息：滚轮滚动后「同一轮消息里」补绘滚动条。
// 用 PostMessage 而不是直接画，是为了排在系统"把滚轮转发给控件并滚动完"之后，
// 又仍然落在当前这轮输入里（下一次 GetMessage 立刻取到），不会出现可见延迟。
#define WM_APP_SBPAINT (WM_APP + 10)

// 图标资源（见 GameAutoSuspendNative.rc / logo.ico）
#define IDI_APPICON    101
#define ID_HOTKEY      1

#define IDM_SHOW       100
#define IDM_RESUME     101
#define IDM_PAUSE      102
#define IDM_EXIT       103

#define IDC_STATUS     200
#define IDC_MSG        201
#define IDC_PROC       202
#define IDC_PID        203
#define IDC_TITLE      204
#define IDC_TREE       205
#define IDC_MANUAL     206
#define IDC_HIDE       207
#define IDC_RESUMEDELAY 208
#define IDC_DEBOUNCE   209
#define IDC_LAUNCHER   210
#define IDC_BTN_CAPTURE 211
#define IDC_BTN_BIND   212
#define IDC_BTN_PAUSE  213
#define IDC_BTN_RESUME 214
#define IDC_BTN_EXIT   215
#define IDC_BTN_REMOVE 216
#define IDC_BTN_UNBIND 217
#define IDC_CHK_TASKBAR 218
#define IDC_BTN_PICK   219
#define IDC_THEME_SEG     230   // 主题分段滑块（220/221 已被滚动条覆盖窗占用）
#define IDC_SBOVERLAY0 220   // 滚动条覆盖子窗口（进程树）
#define IDC_SBOVERLAY1 221   // 滚动条覆盖子窗口（消息框）
#define IDC_HINT       300

#define WM_APP_FREEZE_BEGIN (WM_APP + 1)
#define WM_APP_FREEZE_DONE  (WM_APP + 2)
#define WM_APP_RESUME_BEGIN (WM_APP + 3)
#define WM_APP_RESUME_DONE  (WM_APP + 4)
#define WM_APP_TRAY         (WM_APP + 5)
#define WM_APP_LOG          (WM_APP + 6)   // 工作线程投递日志到 UI 线程
#define WM_APP_TASKBAR_CLICK (WM_APP + 7)  // 检测到点击任务栏（低层鼠标钩子投递）

typedef LONG(NTAPI* PFN_NT_PROCESS)(HANDLE);
static PFN_NT_PROCESS pNtSuspend = nullptr;
static PFN_NT_PROCESS pNtResume = nullptr;

struct ProcInfo { DWORD pid; DWORD parent; std::wstring name; };

static HINSTANCE g_hInst = nullptr;
static HWND g_hwnd = nullptr;
static NOTIFYICONDATAW g_nid = {};
static HMENU g_trayMenu = nullptr;

static CRITICAL_SECTION g_cs;
static bool g_captured = false;
static bool g_monitoring = true;
static bool g_frozen = false;
static bool g_busy = false;
static bool g_exiting = false;
static DWORD g_targetPid = 0;
static HWND g_targetHwnd = nullptr;
static std::vector<DWORD> g_frozenPids;
static DWORD g_awayTick = 0;
static DWORD g_treeTick = 0;
static DWORD g_targetGen = 0;   // 目标代数：BindTo / UnbindTarget 每次换目标 +1，供在途的冻结线程识别"目标已换"
static std::vector<ProcInfo> g_cachedTree;
static std::set<DWORD> g_excludedPids;   // 用户在进程树列表里手动移除的 PID（不参与冻结）
static std::set<DWORD> g_extraPids;      // 用准星拖拽手动加入进程树的 PID（不属目标树也纳入冻结）
static int g_captureCount = 0;
static bool g_capturing = false;       // 正在倒计时捕获中（暂停失焦监控，防止冻结旧目标）
static bool g_loadingUi = false;       // 初始化填充控件时跳过 EN_CHANGE 自动保存，防止覆盖配置
static HICON g_hIconBig = nullptr;     // 标题栏/任务栏大图标（LoadImage 加载，退出时 DestroyIcon）
static HICON g_hIconSm = nullptr;      // 标题栏小图标 / 托盘图标（LoadImage 加载，退出时 DestroyIcon）
static UINT g_msgTaskbarCreated = 0;   // Explorer 重启后重建托盘图标的注册窗口消息

// ---------- 设计规范（Windows 11 Fluent / 8px 网格）----------
// 依据 Microsoft Windows 11 design guidelines：
//   · 间距取 4 的整数倍；卡片内边距 20，卡片间距 12，页面左右边距 28
//   · 控件高度统一：主按钮 36 / 次按钮 32 / 输入框 24 / 复选框行 26
//   · 字号阶：页面标题 20pt SemiBold，状态值 22pt SemiBold，正文 9pt，标注 8pt
//   · 页面内容宽 644（720 − 28×2），两列布局用 16 间距均分
// 所有布局坐标必须来自这里，禁止在 BuildUi 里散落魔法数字。
static constexpr int PAD_PAGE   = 28;    // 页面左右边距
static constexpr int PAD_CARD   = 20;    // 卡片内边距
static constexpr int GAP_CARD   = 12;    // 卡片之间垂直间距
static constexpr int GAP_COL    = 16;    // 两列之间间距
static constexpr int H_BTN_MAIN = 36;    // 主按钮高
static constexpr int H_BTN      = 32;    // 次按钮高
static constexpr int H_INPUT    = 24;    // 输入框高
static constexpr int H_CHK      = 26;    // 复选框行高
static constexpr int H_LABEL    = 18;    // 字段标注高

// 圆角体系（值是 GDI RoundRect 的「椭圆直径」，实际圆角半径 = 值 / 2）
// 统一在这里定义，保证按钮 / 输入框 / 勾选框的圆角观感一致。
static constexpr int R_CTL      = 12;    // 输入框 / 消息框 / 列表：等效半径 6（配 H_INPUT=24）
static constexpr int R_CHK      = 10;    // 勾选框（18×18 方框）：等效半径 5，r/边 ≈0.28，与按钮同比例
static constexpr int R_BTN      = 14;    // 主/次按钮（高 32~38）：等效半径 7
static constexpr int B_CTL      = 1;     // 控件描边宽度（客户区按此值内缩，控件绘制碰不到描边环）

// 卡片纵向布局（设计像素）：y 起点 + 高度（卡片间统一留 GAP_CARD）
static constexpr int CARD1_Y = 96,  CARD1_H = 132;   // 状态
static constexpr int CARD2_Y = 240, CARD2_H = 252;   // 目标游戏
static constexpr int CARD3_Y = 504, CARD3_H = 112;   // 设置
static constexpr int FOOTER_Y = 628;                 // 底部按钮行

// 卡片内容区左右边界（设计像素）
static constexpr int CONTENT_L = PAD_PAGE + PAD_CARD;   // 48

// ---------- Windows 11 主题 ----------
static bool g_dark = false;
static COLORREF g_bg, g_card, g_text, g_textDim, g_border, g_input;
static COLORREF g_accent, g_accentHover, g_accentPress;
static COLORREF g_btnBg, g_btnHover, g_btnPress;
static COLORREF g_statusColor;
static HBRUSH g_brBg = nullptr, g_brCard = nullptr, g_brInput = nullptr;
static HFONT g_fontTitle = nullptr, g_fontBody = nullptr, g_fontStatus = nullptr, g_fontSmall = nullptr;

static HWND hStatus, hMsg, hProc, hPidEdit, hTitle, hList, hManual;
static HWND hHide, hResumeDelay, hDebounce, hChkLauncher, hChkTaskbar;
static HWND hBtnCapture, hBtnBind, hBtnPause, hBtnResume, hBtnExit, hBtnRemove, hBtnUnbind, hBtnPick, hTreeLabel;

struct BtnInfo { int id; bool primary; bool hot; bool pressed; bool checkable; bool checked; WNDPROC oldProc; };
static std::map<HWND, BtnInfo> g_buttons;

struct CtlInfo { WNDPROC oldProc; bool hovered; bool focused; };
static std::map<HWND, CtlInfo> g_fluentCtls;

// 滚动条「活跃窗口」（v1.12）：系统在滚轮 / 拖拽 / SetScrollInfo 这些路径上会绕过
// WM_PAINT 与 WM_NCPAINT 直接重画滚动条（浅色），而且画完不通知任何人，只能靠看门狗
// 补回去。300ms 的看门狗周期就是肉眼可见的闪色窗口（QA 实测约 220ms 的白条），
// 因此收到滚动类消息后 400ms 内把看门狗加密到 30ms，静默后自动回落——空闲时依旧
// 只做 2 次 GetPixel，不产生任何绘制。
static DWORD g_sbActiveUntil = 0;
static void MarkScrollbarActive()
{
    g_sbActiveUntil = GetTickCount() + 400;
}

// ---------- DPI 缩放（PerMonitorV2） ----------
static UINT g_dpi = 96;                          // 当前窗口 DPI（96 = 100% 缩放）
static int Scale(int v) { return MulDiv(v, (int)g_dpi, 96); }  // 96-DPI 设计坐标 → 物理像素

// 客户区宽度换算回设计像素（用于右对齐布局）
static int ClientWidthDesign(HWND hwnd) {
    RECT cr; GetClientRect(hwnd, &cr);
    return MulDiv((int)cr.right, 96, (int)(g_dpi ? g_dpi : 96));
}
static int ContentRight(HWND hwnd) { return ClientWidthDesign(hwnd) - PAD_PAGE - PAD_CARD; }

// 按指定 DPI 加载大/小两套图标（LoadImage 按最近尺寸匹配 .ico 中的档位，避免 LoadIconW 固定 32×32 高 DPI 拉伸发糊）
static void LoadAppIcons(UINT dpi)
{
    // PMv2 下用 GetSystemMetricsForDpi 取该 DPI 对应的图标像素尺寸，旧系统回退 GetSystemMetrics
    typedef int (WINAPI* PFN_GETSYSMETRICSFORDPI)(int, UINT);
    static PFN_GETSYSMETRICSFORDPI pGsmfd = nullptr;
    static bool gsmfdTried = false;
    if (!gsmfdTried) {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        if (u32) pGsmfd = (PFN_GETSYSMETRICSFORDPI)GetProcAddress(u32, "GetSystemMetricsForDpi");
        gsmfdTried = true;
    }
    int cx = 32, cy = 32, sx = 16, sy = 16;
    if (pGsmfd) {
        cx = pGsmfd(SM_CXICON, dpi);   cy = pGsmfd(SM_CYICON, dpi);
        sx = pGsmfd(SM_CXSMICON, dpi); sy = pGsmfd(SM_CYSMICON, dpi);
    } else {
        cx = GetSystemMetrics(SM_CXICON);   cy = GetSystemMetrics(SM_CYICON);
        sx = GetSystemMetrics(SM_CXSMICON); sy = GetSystemMetrics(SM_CYSMICON);
    }
    if (g_hIconBig) { DestroyIcon(g_hIconBig); g_hIconBig = nullptr; }
    if (g_hIconSm)  { DestroyIcon(g_hIconSm);  g_hIconSm  = nullptr; }
    g_hIconBig = (HICON)LoadImageW(g_hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR);
    g_hIconSm  = (HICON)LoadImageW(g_hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, sx, sy, LR_DEFAULTCOLOR);
}

// 按当前 g_dpi 重建四套字体（字号 pt 不变，像素高度随 DPI 缩放）
static void CreateFonts()
{
    for (HFONT f : { g_fontTitle, g_fontBody, g_fontStatus, g_fontSmall })
        if (f) DeleteObject(f);
    auto mk = [](const wchar_t* face, int pt, int weight) {
        int h = -MulDiv(pt, (int)g_dpi, 72);   // pt → 像素高度，随 DPI 缩放
        return CreateFontW(h, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
    };
    g_fontTitle = mk(L"Segoe UI Variable Display", 20, FW_SEMIBOLD);
    g_fontBody = mk(L"Segoe UI Variable Text", 9, FW_NORMAL);
    g_fontStatus = mk(L"Segoe UI Variable Display", 22, FW_SEMIBOLD);
    g_fontSmall = mk(L"Segoe UI Variable Text", 8, FW_NORMAL);
}

// 在子控件上记录字体类型（0=Title 1=Body 2=Status 3=Small），供 DPI 变化时重新下发
static void TagFontType(HWND h, HFONT font)
{
    int type = 1;  // 默认 Body
    if (font == g_fontTitle) type = 0;
    else if (font == g_fontStatus) type = 2;
    else if (font == g_fontSmall) type = 3;
    // 注意：SetPropW 的 hData 为 NULL 表示"删除该属性"，所以不能存 0。
    // 统一存 type+1（1..4），UpdateFontProc 取回后再减 1。
    // 旧代码把 Title(type=0) 存成 NULL → 跨屏 CreateFonts() 删掉旧 HFONT 后，
    // Title 控件拿不到新字体，退化成系统默认小字（用户报告的"标题变小"）。
    SetPropW(h, L"fonttype", (HANDLE)(ULONG_PTR)(type + 1));
}

// WM_DPICHANGED 后按 fonttype 给子控件换新字体
static BOOL CALLBACK UpdateFontProc(HWND child, LPARAM lp)
{
    HFONT* fonts = (HFONT*)lp;
    HANDLE ft = GetPropW(child, L"fonttype");
    if (ft) {
        int t = (int)(ULONG_PTR)ft - 1;      // 存的时候加了 1（避免 0 被当成删除属性）
        if (t >= 0 && t <= 3)
            SendMessageW(child, WM_SETFONT, (WPARAM)fonts[t], TRUE);
    }
    return TRUE;
}

// DPI 变化时按比例缩放子控件位置与大小
struct DpiScaleCtx { UINT oldDpi; UINT newDpi; };
static BOOL CALLBACK ScaleChildProc(HWND child, LPARAM lp)
{
    DpiScaleCtx* c = (DpiScaleCtx*)lp;
    RECT wr;
    GetWindowRect(child, &wr);
    MapWindowPoints(HWND_DESKTOP, GetParent(child), (LPPOINT)&wr, 2);
    int x = MulDiv(wr.left, (int)c->newDpi, (int)c->oldDpi);
    int y = MulDiv(wr.top, (int)c->newDpi, (int)c->oldDpi);
    int w = MulDiv(wr.right - wr.left, (int)c->newDpi, (int)c->oldDpi);
    int h = MulDiv(wr.bottom - wr.top, (int)c->newDpi, (int)c->oldDpi);
    SetWindowPos(child, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    return TRUE;
}

static COLORREF BlendColor(COLORREF a, COLORREF b, int pct)
{
    int r = GetRValue(a) + (GetRValue(b) - GetRValue(a)) * pct / 100;
    int g = GetGValue(a) + (GetGValue(b) - GetGValue(a)) * pct / 100;
    int bl = GetBValue(a) + (GetBValue(b) - GetBValue(a)) * pct / 100;
    return RGB(r, g, bl);
}

// 测试专用开关：--force-theme=dark|light 覆盖配色来源，**不读写注册表**，
// 这样后台自测切明暗时不会闪到用户的整个桌面。生产路径（自动适配系统）保持不动。
// -1 = 跟随系统（默认），0 = 强制深色，1 = 强制浅色
static void RefreshTheme();                        // 定义见主题一节
static void SetInt(const wchar_t* key, int val);   // 定义见配置一节
static int g_forceTheme = -1;
static bool g_offscreen = false;      // --offscreen：启动即移到 -32000，且永不回可见区
static bool g_noHooks = false;        // --no-hooks：不装 WH_MOUSE_LL 全局鼠标钩子
static bool g_forceHover = false;     // --force-hover=scrollbar：强制悬停配色（不依赖真实鼠标）
static bool g_themeFromCmd = false;   // 命令行给了 --force-theme → 忽略配置文件里的 ThemeMode

// 主题三态模式：0=跟随系统（默认）1=浅色 2=深色。
// 与 g_forceTheme 的映射：0→-1（auto，LoadThemeColors 读注册表）
//                          1→ 1（浅色） 2→ 0（深色）
static int g_themeMode = 0;
static HWND hThemeSeg = nullptr;      // 主题分段滑块（自绘子控件）
static int  g_segHover = -1;          // 悬停段：-1=无，0=浅色 1=深色 2=跟随系统
static int  g_segAnimX = -1;          // 滑块左边缘（客户区像素，-1=待初始化）
static int  g_segAnimW = -1;          // 滑块宽度（客户区像素）

// 段顺序 0=浅色 1=深色 2=跟随系统 ↔ g_themeMode 1/2/0
static int ThemeSegIndex(int mode) { return (mode == 1) ? 0 : (mode == 2 ? 1 : 2); }
static void StartThemeSegAnim();      // 定义见分段滑块一节

static int ThemeModeToForce(int m)
{
    switch (m) {
    case 1:  return 1;    // 浅色
    case 2:  return 0;    // 深色
    default: return -1;   // 跟随系统
    }
}
static void ApplyThemeMode() { g_forceTheme = ThemeModeToForce(g_themeMode); }

// 统一入口：设模式 → 映射 g_forceTheme → 整窗重刷 → 按钮选中态 → 持久化
static void SetThemeMode(int mode)
{
    if (mode < 0 || mode > 2) mode = 0;
    g_themeMode = mode;
    ApplyThemeMode();
    RefreshTheme();
    StartThemeSegAnim();                 // 滑块插值滑到目标段
    if (hThemeSeg) InvalidateRect(hThemeSeg, nullptr, TRUE);
    SetInt(L"ThemeMode", g_themeMode);   // 持久化（独立写，不动 SaveSettingsFromUi）
}


static void ApplyProcessColorMode();   // 定义见下方「深色滚动条」一节

// 只重读「配色」并重建画刷：不碰字体。
// 运行中切换明暗时绝不能重建字体——CreateFonts() 会 DeleteObject 旧字体，
// 而控件里还存着旧 HFONT，一旦漏掉某个控件重新下发，它就会退化成系统默认字体
// （实测：标题会突然变小）。字体只跟 DPI 走，跟明暗无关，所以这里不重建。
static void LoadThemeColors()
{
    if (g_forceTheme >= 0) {
        g_dark = (g_forceTheme == 0);          // 测试开关优先，完全不读注册表
    } else {
        DWORD light = 1, cb = sizeof(light);
        RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &cb);
        g_dark = (light == 0);
    }

    DWORD acc = 0, cb = sizeof(acc);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM",
        L"AccentColor", RRF_RT_REG_DWORD, nullptr, &acc, &cb) == ERROR_SUCCESS)
        g_accent = (COLORREF)(acc & 0x00FFFFFF);
    else
        g_accent = RGB(0, 120, 212);

    g_accentHover = BlendColor(g_accent, RGB(255, 255, 255), 12);
    g_accentPress = BlendColor(g_accent, RGB(0, 0, 0), 15);

    if (g_dark) {
        g_bg = RGB(32, 32, 32); g_card = RGB(43, 43, 43); g_input = RGB(58, 58, 58);
        g_text = RGB(255, 255, 255); g_textDim = RGB(176, 176, 176); g_border = RGB(64, 64, 64);
        g_btnBg = RGB(58, 58, 58); g_btnHover = RGB(70, 70, 70); g_btnPress = RGB(84, 84, 84);
    } else {
        g_bg = RGB(243, 243, 243); g_card = RGB(255, 255, 255); g_input = RGB(251, 251, 251);
        g_text = RGB(26, 26, 26); g_textDim = RGB(96, 96, 96); g_border = RGB(230, 230, 230);
        g_btnBg = RGB(255, 255, 255); g_btnHover = RGB(242, 242, 242); g_btnPress = RGB(228, 228, 228);
    }
    // 运行中切换明暗会再次进入这里：旧画刷必须先删，
    // 否则每次切换泄漏 3 个 GDI 对象（托盘常驻程序不能这么漏）。
    if (g_brBg) { DeleteObject(g_brBg); g_brBg = nullptr; }
    if (g_brCard) { DeleteObject(g_brCard); g_brCard = nullptr; }
    if (g_brInput) { DeleteObject(g_brInput); g_brInput = nullptr; }
    g_brBg = CreateSolidBrush(g_bg);
    g_brCard = CreateSolidBrush(g_card);
    g_brInput = CreateSolidBrush(g_input);

    // 进程级首选模式必须在控件创建之前定好，否则系统已缓存旧模式的绘制数据
    ApplyProcessColorMode();
}

static void InitTheme()
{
    LoadThemeColors();
    CreateFonts();  // 用当前 g_dpi 创建字体（替代旧 GetDeviceCaps 逻辑）
}

// ---------- 深色滚动条（v1.12） ----------
// 带 WS_VSCROLL / WS_HSCROLL 的 EDIT / LISTBOX，滚动条由系统画在非客户区，
// 颜色只跟「控件窗口主题 + 进程首选应用模式」走，不理会 WM_CTLCOLOR*。
//
// 实测结论（Win11 26100，225% DPI）：
//   · 只调 SetWindowTheme(h, L"DarkMode_Explorer") → EDIT 的滚动条变深，LISTBOX 完全无效；
//   · 再叠加 uxtheme 的未公开导出 SetPreferredAppMode(ForceDark) → LISTBOX 也变深。
// 所以两层都要做：进程级首选模式负责让系统控件按暗色绘制，窗口级主题负责滚动条部件。
enum PreferredAppMode { kAppModeDefault = 0, kAppModeAllowDark = 1, kAppModeForceDark = 2, kAppModeForceLight = 3 };
typedef PreferredAppMode(WINAPI* PFN_SetPreferredAppMode)(PreferredAppMode);
typedef BOOL(WINAPI* PFN_AllowDarkModeForWindow)(HWND, BOOL);
typedef void(WINAPI* PFN_FlushMenuThemes)(void);

// 未公开 API 一律按序号动态取，取不到就整体降级为「保持系统默认滚动条」，
// 绝不因为老系统缺导出而让程序起不来。
static PFN_SetPreferredAppMode GetSetPreferredAppMode()
{
    static PFN_SetPreferredAppMode fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (ux) fn = (PFN_SetPreferredAppMode)GetProcAddress(ux, MAKEINTRESOURCEA(135));
    }
    return fn;
}
static PFN_AllowDarkModeForWindow GetAllowDarkModeForWindow()
{
    static PFN_AllowDarkModeForWindow fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (ux) fn = (PFN_AllowDarkModeForWindow)GetProcAddress(ux, MAKEINTRESOURCEA(132));
    }
    return fn;
}
static PFN_FlushMenuThemes GetFlushMenuThemes()
{
    static PFN_FlushMenuThemes fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (ux) fn = (PFN_FlushMenuThemes)GetProcAddress(ux, MAKEINTRESOURCEA(136));
    }
    return fn;
}

// 进程级：让系统控件（尤其是 LISTBOX 的滚动条）按当前明暗绘制。
static void ApplyProcessColorMode()
{
    if (PFN_SetPreferredAppMode fn = GetSetPreferredAppMode())
        fn(g_dark ? kAppModeForceDark : kAppModeForceLight);
    if (PFN_FlushMenuThemes flush = GetFlushMenuThemes()) flush();
}

// 窗口级：换滚动条部件主题 + 强制重画非客户区。
static void ApplyScrollbarTheme(HWND h)
{
    if (!h) return;

    if (PFN_AllowDarkModeForWindow allow = GetAllowDarkModeForWindow())
        allow(h, g_dark ? TRUE : FALSE);

    // 没有滚动条样式的控件到此为止（少一次 SetWindowPos 重绘）
    if (!(GetWindowLongPtrW(h, GWL_STYLE) & (WS_VSCROLL | WS_HSCROLL))) return;

    // 浅色主题要显式设回 Explorer：主题句柄不会自己回退。
    SetWindowTheme(h, g_dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);

    // SetWindowTheme 只换主题句柄，已存在的滚动条要等下一次非客户区重算才会重画。
    // SWP_FRAMECHANGED 触发 WM_NCCALCSIZE + WM_NCPAINT，滚动条立即换成新主题色。
    SetWindowPos(h, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

static void ApplyDwmAttributes()
{
    BOOL dark = g_dark ? TRUE : FALSE;
    DwmSetWindowAttribute(g_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    int corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(g_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    int backdrop = DWMSBT_MAINWINDOW;
    DwmSetWindowAttribute(g_hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
}

static BOOL CALLBACK ApplyScrollbarThemeProc(HWND child, LPARAM)
{
    ApplyScrollbarTheme(child);
    return TRUE;
}

static void UpdateScrollbarOverlays(HWND root = nullptr);   // 定义见滚动条覆盖窗一节
static void Log(const wchar_t* fmt, ...);   // 定义见日志一节
static void DrawCtlBorder(HWND h);          // 定义见控件描边一节

// 系统明暗 / 强调色变化后的整窗重刷（v1.12）。
// 触发源：WM_SETTINGCHANGE(ImmersiveColorSet)、WM_THEMECHANGED。
// 顺序很重要：先重读主题重建画刷/字体，再下发字体、重设滚动条主题，最后整体重绘。
// g_themeBusy 防重入——SetWindowTheme 可能引发 WM_THEMECHANGED 回环。
static bool g_themeBusy = false;
static void RefreshTheme()
{
    if (g_themeBusy || !g_hwnd) return;
    g_themeBusy = true;

    COLORREF oldAccent = g_accent;
    LoadThemeColors();                            // 重读 AppsUseLightTheme / AccentColor
    if (g_statusColor == oldAccent) g_statusColor = g_accent;  // 状态字色跟随新强调色

    // 注意：这里不重建字体（字体只跟 DPI 走）。见 LoadThemeColors 的注释。

    EnumChildWindows(g_hwnd, ApplyScrollbarThemeProc, 0);       // 滚动条跟随明暗
    ApplyDwmAttributes();                                       // 标题栏 / 圆角 / 材质
    UpdateScrollbarOverlays();                                  // 明暗变了要显/隐覆盖窗

    // 子控件（静态文本 / 输入框 / 列表 / 消息框）的底色与字色都来自新画刷，
    // 必须整棵重绘（RDW_ALLCHILDREN），否则会留下半明半暗的界面。
    RedrawWindow(g_hwnd, nullptr, nullptr,
        RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);

    Log(L"系统配色已变化，界面与滚动条已切换为%s主题。", g_dark ? L"深色" : L"浅色");

    g_themeBusy = false;
}

// ---------- 白名单 ----------
static const std::set<std::wstring> kForbidden = {
    L"explorer.exe", L"dwm.exe", L"csrss.exe", L"winlogon.exe", L"services.exe",
    L"lsass.exe", L"smss.exe", L"svchost.exe", L"wininit.exe", L"fontdrvhost.exe",
    L"audiodg.exe", L"sihost.exe", L"taskhostw.exe", L"runtimebroker.exe",
    L"searchindexer.exe", L"spoolsv.exe", L"ctfmon.exe", L"applicationframehost.exe",
    L"shellexperiencehost.exe", L"startmenuexperiencehost.exe", L"lockapp.exe",
    L"logonui.exe", L"userinit.exe", L"wudfhost.exe", L"conhost.exe", L"system",
    L"registry", L"memory compression", L"discord.exe", L"discordhook.exe",
    L"obs64.exe", L"obs32.exe", L"gamebar.exe", L"gamebarft.exe", L"xboxgamebar.exe",
    L"nvspcap.exe", L"nvspcap64.exe", L"rtsshooks64.exe"
};

static std::wstring SelfName()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path);
    size_t p = s.find_last_of(L"\\/");
    if (p != std::wstring::npos) s = s.substr(p + 1);
    for (auto& c : s) c = towlower(c);
    return s;
}

static bool IsForbiddenName(const std::wstring& name)
{
    if (name.empty()) return true;
    std::wstring n(name);
    for (auto& c : n) c = towlower(c);
    return kForbidden.count(n) > 0 || n == SelfName();
}

static bool IsForbiddenPid(DWORD pid)
{
    if (pid == 0 || pid == GetCurrentProcessId()) return true;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t buf[MAX_PATH]; DWORD len = MAX_PATH;
    bool forbid = false;
    if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
        std::wstring s(buf);
        size_t p = s.find_last_of(L"\\/");
        if (p != std::wstring::npos) s = s.substr(p + 1);
        forbid = IsForbiddenName(s);
    }
    CloseHandle(h);
    return forbid;
}

// ---------- 配置 ----------
static std::wstring ConfigPath()
{
    wchar_t appdata[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"GameAutoSuspend.ini";
    std::wstring dir(appdata);
    dir += L"\\GameAutoSuspend";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\native_config.ini";
}

static int GetInt(const wchar_t* key, int def)
{
    return GetPrivateProfileIntW(L"Settings", key, def, ConfigPath().c_str());
}

static void SetInt(const wchar_t* key, int val)
{
    wchar_t buf[32];
    swprintf_s(buf, 32, L"%d", val);
    WritePrivateProfileStringW(L"Settings", key, buf, ConfigPath().c_str());
}

static int HideDelay() { return GetInt(L"HideDelayMs", 300); }
static int ResumeDelay() { return GetInt(L"ResumeDelayMs", 300); }
static int Debounce() { int v = GetInt(L"DebounceMs", 600); return v < 100 ? 600 : v; }
static bool IncludeLauncher() { return GetInt(L"IncludeLauncher", 1) != 0; }
static bool TaskbarClickResume() { return GetInt(L"TaskbarClickResume", 1) != 0; }

// ---------- 任务栏点击检测 ----------
// 冻结后目标窗口被最小化、进程已挂起，点任务栏图标时系统无法把前台切过去
// （挂起进程不响应激活），因此不能靠 GetForegroundWindow 判断"用户想切回游戏"。
// 这里用低层鼠标钩子捕获"点击任务栏"这件事本身，命中即视为想切回。
static HHOOK g_mouseHook = nullptr;
static volatile LONG g_taskbarClickTick = 0;

static bool PointOnTaskbarArea(POINT pt)
{
    HWND h = WindowFromPoint(pt);
    for (int i = 0; i < 8 && h; i++) {
        wchar_t cls[64] = { 0 };
        GetClassNameW(h, cls, 64);
        if (wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
            // 排除系统托盘 / 时钟区域（那里不是"程序图标"）
            HWND tray = FindWindowExW(h, nullptr, L"TrayNotifyWnd", nullptr);
            if (tray) {
                RECT trc;
                GetWindowRect(tray, &trc);
                if (PtInRect(&trc, pt)) return false;
            }
            return true;
        }
        h = GetParent(h);
    }
    return false;
}

static LRESULT CALLBACK MouseHookProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION && wParam == WM_LBUTTONDOWN) {
        MSLLHOOKSTRUCT* ms = (MSLLHOOKSTRUCT*)lParam;
        if (PointOnTaskbarArea(ms->pt)) {
            InterlockedExchange(&g_taskbarClickTick, (LONG)GetTickCount());
        }
    }
    return CallNextHookEx(g_mouseHook, code, wParam, lParam);
}

// 刚点过任务栏？windowMs 内的点击才算数
static bool TaskbarClickedRecently(DWORD windowMs)
{
    LONG t = InterlockedCompareExchange(&g_taskbarClickTick, 0, 0);
    if (t == 0) return false;
    DWORD now = GetTickCount();
    if (now - (DWORD)t > windowMs) return false;
    return true;
}

static void ConsumeTaskbarClick()
{
    InterlockedExchange(&g_taskbarClickTick, 0);
}

// 前台窗口是否属于任务栏 / 桌面（说明"没切到别的应用"，多半是想切回被挂起的游戏）
static bool IsTaskbarOrDesktopWindow(HWND h)
{
    if (!h) return true;
    wchar_t cls[64] = { 0 };
    GetClassNameW(h, cls, 64);
    return wcscmp(cls, L"Shell_TrayWnd") == 0 ||
           wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           wcscmp(cls, L"Progman") == 0 ||
           wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0;
}

// ---------- 日志与状态 ----------
// 日志只在 UI 线程改动消息框；工作线程通过 WM_APP_LOG 投递，避免跨线程
// GetWindowText/SetWindowText 竞争导致文字错位、截断、乱码。
static DWORD g_uiTid = 0;
static std::wstring g_logText;   // UI 线程维护的日志全文（只读编辑框不接受 EM_REPLACESEL）

static void AppendLogLine(const std::wstring& line)
{
    if (!hMsg) return;
    g_logText += line;
    // 超过约 3000 字符时整体裁掉最早的一行，避免无限增长
    if (g_logText.size() > 3000) {
        size_t cut = g_logText.find(L"\r\n");
        if (cut != std::wstring::npos) g_logText = g_logText.substr(cut + 2);
    }
    SetWindowTextW(hMsg, g_logText.c_str());
    // 滚动到底（只读编辑框允许 EM_SETSEL/EM_SCROLLCARET）
    LRESULT end = (LRESULT)g_logText.size();
    SendMessageW(hMsg, EM_SETSEL, (WPARAM)end, (LPARAM)end);
    SendMessageW(hMsg, EM_SCROLLCARET, 0, 0);
    MarkScrollbarActive();   // 整段重写 + 滚到底也会让系统直接重画滚动条
    if (g_hwnd) DrawCtlBorder(hMsg);   // 立刻盖掉系统刚画的浅色，不等看门狗
}

static void Log(const wchar_t* fmt, ...)
{
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, 1024, fmt, ap);
    va_end(ap);

    time_t t = time(nullptr);
    struct tm lt;
    localtime_s(&lt, &t);
    wchar_t stamp[32];
    swprintf_s(stamp, 32, L"[%02d:%02d:%02d] ", lt.tm_hour, lt.tm_min, lt.tm_sec);
    std::wstring line(stamp);
    line += buf;
    line += L"\r\n";

    // 非 UI 线程：打包投递到 UI 线程处理
    if (g_uiTid != 0 && GetCurrentThreadId() != g_uiTid) {
        PostMessageW(g_hwnd, WM_APP_LOG, 0, (LPARAM)new std::wstring(line));
        return;
    }
    AppendLogLine(line);
}

static void SetState(const wchar_t* text, COLORREF color)
{
    g_statusColor = color;
    SetWindowTextW(hStatus, text);
    InvalidateRect(hStatus, nullptr, TRUE);
}

static void SetCtrlText(HWND h, const std::wstring& s) { SetWindowTextW(h, s.c_str()); }

static std::wstring WindowTitle(HWND h)
{
    wchar_t buf[1024] = { 0 };
    int n = GetWindowTextW(h, buf, 1024);
    return n > 0 ? std::wstring(buf) : L"(无标题窗口)";
}

// ---------- 进程树 ----------
static std::vector<ProcInfo> Snapshot()
{
    std::vector<ProcInfo> list;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return list;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            ProcInfo p;
            p.pid = pe.th32ProcessID;
            p.parent = pe.th32ParentProcessID;
            p.name = pe.szExeFile;
            list.push_back(p);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return list;
}

// 父子关系校验：th32ParentProcessID 只是进程创建时记下的一个数字，父进程退出后该 PID
// 可能被无关进程复用。仅凭 PID 会把新进程误认成"启动器/父进程"——默认还会连带冻结它的
// 全部子进程。真正的父进程，创建时间必然不晚于子进程。
// 查不到创建时间（无权限打开任一方）时保持原行为，视为成立，避免误删真实的子进程。
static bool IsPlausibleParent(DWORD childPid, DWORD parentPid)
{
    if (parentPid == 0 || parentPid == childPid) return false;
    HANDLE hc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, childPid);
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parentPid);
    if (!hc || !hp) { if (hc) CloseHandle(hc); if (hp) CloseHandle(hp); return true; }
    FILETIME childCreate = {}, parentCreate = {}, ft = {};
    bool ok = GetProcessTimes(hc, &childCreate, &ft, &ft, &ft, &ft) &&
              GetProcessTimes(hp, &parentCreate, &ft, &ft, &ft, &ft);
    CloseHandle(hc);
    CloseHandle(hp);
    if (!ok) return true;
    return CompareFileTime(&parentCreate, &childCreate) <= 0;
}

static std::vector<ProcInfo> BuildTree(DWORD target, bool applyExclusion = true)
{
    std::vector<ProcInfo> result;
    std::vector<ProcInfo> all = Snapshot();
    std::map<DWORD, ProcInfo> byPid;
    for (const auto& p : all) byPid[p.pid] = p;
    if (!byPid.count(target)) {
        // 目标进程已退出时不再构建树；但手工用准星添加的 PID 仍保留在列表中
        for (DWORD pid : g_extraPids) {
            auto it = byPid.find(pid);
            if (it != byPid.end() && !IsForbiddenName(it->second.name)) result.push_back(it->second);
        }
        return result;
    }

    std::map<DWORD, ProcInfo> chosen;
    std::vector<DWORD> q;
    q.push_back(target);
    std::set<DWORD> visited;
    while (!q.empty()) {
        DWORD cur = q.back(); q.pop_back();
        if (!visited.insert(cur).second) continue;
        auto it = byPid.find(cur);
        if (it != byPid.end()) chosen[cur] = it->second;
        for (const auto& p : all)
            if (p.parent == cur && IsPlausibleParent(p.pid, cur)) q.push_back(p.pid);
    }

    DWORD walk = target;
    std::set<DWORD> seenParent;
    while (true) {
        auto it = byPid.find(walk);
        if (it == byPid.end()) break;
        DWORD par = it->second.parent;
        if (par == 0 || par == walk || !seenParent.insert(par).second) break;
        auto pit = byPid.find(par);
        if (pit != byPid.end() && !IsForbiddenName(pit->second.name) && IsPlausibleParent(walk, par)) {
            chosen[par] = pit->second;
            if (IncludeLauncher()) {
                for (const auto& p : all)
                    if (p.parent == par && !IsForbiddenName(p.name)) chosen[p.pid] = p;
            }
        }
        walk = par;
    }

    for (const auto& kv : chosen)
        if (!IsForbiddenName(kv.second.name) &&
            (!applyExclusion || !g_excludedPids.count(kv.second.pid)))
            result.push_back(kv.second);

    // 准星拖拽手动加入的进程：不属于目标树也纳入（不随 excluded 过滤，用户显式移除才出去）
    for (DWORD pid : g_extraPids) {
        auto it = byPid.find(pid);
        if (it == byPid.end()) continue;
        if (IsForbiddenName(it->second.name)) continue;
        bool dup = false;
        for (const auto& r : result) if (r.pid == pid) { dup = true; break; }
        if (!dup) result.push_back(it->second);
    }
    return result;
}

static bool IsInTree(DWORD pid)
{
    DWORD now = GetTickCount();
    if (now - g_treeTick > 800) {
        // 焦点判定用完整树（含被手动移除的进程）：切到它们的窗口不应触发冻结
        g_cachedTree = g_captured ? BuildTree(g_targetPid, false) : std::vector<ProcInfo>();
        g_treeTick = now;
    }
    for (const auto& p : g_cachedTree) if (p.pid == pid) return true;
    return false;
}

static void RefreshTreeUi()
{
    SendMessageW(hList, LB_RESETCONTENT, 0, 0);
    std::vector<ProcInfo> tree = BuildTree(g_targetPid);
    for (const auto& p : tree) {
        wchar_t line[512];
        if (p.pid == g_targetPid)
            swprintf_s(line, 512, L"%lu  %s  <- 主进程", p.pid, p.name.c_str());
        else
            swprintf_s(line, 512, L"%lu  %s", p.pid, p.name.c_str());
        LRESULT idx = SendMessageW(hList, LB_ADDSTRING, 0, (LPARAM)line);
        if (idx != LB_ERR) SendMessageW(hList, LB_SETITEMDATA, (WPARAM)idx, (LPARAM)p.pid);
    }
    wchar_t txt[160];
    swprintf_s(txt, 160, L"进程树 · %zu 个进程", tree.size());
    SetWindowTextW(hTreeLabel, txt);
}

// 从进程树中移除所选进程：本次绑定期间不再冻结它（主进程不可移除）
static void RemoveSelectedFromTree()
{
    LRESULT idx = SendMessageW(hList, LB_GETCURSEL, 0, 0);
    if (idx == LB_ERR) { Log(L"请先在进程树列表里选中一个进程，再点「移除所选」。"); return; }
    DWORD pid = (DWORD)SendMessageW(hList, LB_GETITEMDATA, (WPARAM)idx, 0);
    if (pid == 0 || pid == (DWORD)LB_ERR) return;
    if (pid == g_targetPid) {
        Log(L"主进程是监控与恢复的锚点，不能单独移除；若要整个放弃这个目标，请点「解除绑定」。");
        return;
    }

    wchar_t line[512] = { 0 };
    SendMessageW(hList, LB_GETTEXT, (WPARAM)idx, (LPARAM)line);
    bool wasExtra = g_extraPids.erase(pid) > 0;   // 准星加入的：从追加名单里摘掉
    if (!wasExtra) g_excludedPids.insert(pid);    // 目标树自带的：加入排除名单

    // 若该进程当前正被冻结，立即解冻，避免"已移除却仍被挂起"
    EnterCriticalSection(&g_cs);
    bool wasFrozen = false;
    for (size_t i = 0; i < g_frozenPids.size(); i++) {
        if (g_frozenPids[i] == pid) {
            g_frozenPids.erase(g_frozenPids.begin() + i);
            wasFrozen = true;
            break;
        }
    }
    if (g_frozenPids.empty()) g_frozen = false;
    LeaveCriticalSection(&g_cs);
    if (wasFrozen) {
        HANDLE h = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, pid);
        if (h) { if (pNtResume) pNtResume(h); CloseHandle(h); }
    }

    RefreshTreeUi();
    Log(L"已从进程树移除 %s，本次绑定期间不再冻结它。", line);
}

// 解除绑定：先恢复所有冻结进程，再清空目标与进程树，回到"未捕获"状态
static void ResumeAllImmediate();   // 定义在下方（挂起/恢复一节）
static bool WaitForWorkersIdle(DWORD maxWaitMs = 2000);

static void UnbindTarget()
{
    if (!g_captured) { Log(L"当前没有绑定任何目标。"); return; }
    // 先作废在途的冻结线程并等它收尾，再解冻，避免"解除绑定后它才把游戏挂起"
    EnterCriticalSection(&g_cs);
    ++g_targetGen;
    LeaveCriticalSection(&g_cs);
    WaitForWorkersIdle();
    // 解冻所有仍挂起的进程，避免"解除绑定后进程还冻着"
    ResumeAllImmediate();
    g_captured = false;
    g_targetPid = 0;
    g_targetHwnd = nullptr;
    g_frozen = false;
    g_excludedPids.clear();
    g_extraPids.clear();
    g_awayTick = 0;
    g_cachedTree.clear();
    g_treeTick = 0;
    SendMessageW(hList, LB_RESETCONTENT, 0, 0);
    SetCtrlText(hProc, L"");
    SetCtrlText(hPidEdit, L"");
    SetCtrlText(hTitle, L"");
    SetWindowTextW(hTreeLabel, L"进程树 · 0 个进程");
    SetState(L"未捕获", g_accent);
    Log(L"已解除绑定并恢复所有冻结进程。可重新「捕获当前窗口」或手动绑定新目标。");
}

// ---------- 挂起 / 恢复 ----------
static void BindTo(DWORD pid, HWND hwnd)
{
    // 【竞态修复】换目标前先做三件事：①作废在途的冻结线程（它在 50ms 内退出，并把刚挂起的进程
    // 自行恢复）②等工作线程收尾 ③恢复仍被冻结的旧目标。
    // 旧代码只有「捕获」按钮在点击那一刻检查 g_frozen；若冻结线程当时还在等待/挂起中，
    // 3 秒后这里直接清空 g_frozenPids——旧游戏已挂起却没有任何记录，应急热键也救不回来。
    // 手动绑定、准星拖拽同样走这里，一并覆盖。
    EnterCriticalSection(&g_cs);
    ++g_targetGen;
    LeaveCriticalSection(&g_cs);
    WaitForWorkersIdle();
    ResumeAllImmediate();

    g_targetPid = pid;
    g_targetHwnd = hwnd;
    g_captured = true;
    g_frozen = false;
    g_frozenPids.clear();
    g_excludedPids.clear();   // 换目标时清空"已移除"名单，避免误伤新目标的同名 PID
    g_extraPids.clear();      // 换目标时清空"准星手动加入"名单
    g_awayTick = 0;
    std::wstring name;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        wchar_t buf[MAX_PATH]; DWORD len = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
            name = buf;
            size_t p = name.find_last_of(L"\\/");
            if (p != std::wstring::npos) name = name.substr(p + 1);
        }
        CloseHandle(h);
    }
    if (name.empty()) name = L"(未知)";
    SetCtrlText(hProc, name);
    wchar_t pidbuf[32]; swprintf_s(pidbuf, 32, L"%lu", pid);
    SetCtrlText(hPidEdit, pidbuf);
    SetCtrlText(hTitle, WindowTitle(hwnd));
    RefreshTreeUi();
    SetState(L"已捕获", g_accent);
    Log(L"已捕获 PID %lu，开始监控窗口焦点。", pid);
}

static void ResumeAllImmediate()
{
    EnterCriticalSection(&g_cs);
    std::vector<DWORD> pids = g_frozenPids;
    g_frozenPids.clear();
    g_frozen = false;
    LeaveCriticalSection(&g_cs);
    for (DWORD pid : pids) {
        HANDLE h = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, pid);
        if (h) { if (pNtResume) pNtResume(h); CloseHandle(h); }
    }
}

// 本次冻结是否已作废：程序正在退出，或目标在冻结期间被更换/解除绑定
static bool FreezeCancelled(DWORD gen)
{
    EnterCriticalSection(&g_cs);
    bool cancelled = g_exiting || g_targetGen != gen;
    LeaveCriticalSection(&g_cs);
    return cancelled;
}

// 等待在途的冻结/恢复工作线程收尾（UI 线程调用，最多 maxWaitMs）。
// 返回 true = 已空闲；false = 超时（调用方仍应照常执行恢复兜底）。
static bool WaitForWorkersIdle(DWORD maxWaitMs)
{
    DWORD deadline = GetTickCount() + maxWaitMs;
    for (;;) {
        EnterCriticalSection(&g_cs);
        bool busy = g_busy;
        LeaveCriticalSection(&g_cs);
        if (!busy) return true;
        if ((int)(GetTickCount() - deadline) >= 0) return false;
        Sleep(10);
    }
}

struct WorkParam { bool restore; };

static DWORD WINAPI FreezeWorker(LPVOID)
{
    EnterCriticalSection(&g_cs);
    if (!g_captured || g_frozen || g_busy || g_exiting) { LeaveCriticalSection(&g_cs); return 0; }
    g_busy = true;
    DWORD gen = g_targetGen;   // 记下本次冻结对应的目标代数
    LeaveCriticalSection(&g_cs);
    PostMessageW(g_hwnd, WM_APP_FREEZE_BEGIN, 0, 0);

    if (g_targetHwnd && IsWindow(g_targetHwnd)) ShowWindow(g_targetHwnd, SW_MINIMIZE);
    // 【竞态修复】等待期改为 50ms 分片：期间程序退出或目标被更换，立刻放弃本次冻结。
    // 旧代码 Sleep 期间不检查任何状态——此时退出程序，线程仍会把游戏挂起，
    // 而程序已经不在，游戏永久挂起（与 README"退出自动恢复"的承诺相悖）。
    {
        DWORD deadline = GetTickCount() + (DWORD)HideDelay();
        while (!FreezeCancelled(gen) && (int)(GetTickCount() - deadline) < 0) Sleep(50);
    }
    if (FreezeCancelled(gen)) {
        Log(L"冻结已取消：程序正在退出或目标已更换。");
        EnterCriticalSection(&g_cs);
        g_busy = false;
        g_awayTick = 0;
        LeaveCriticalSection(&g_cs);
        PostMessageW(g_hwnd, WM_APP_FREEZE_DONE, 0, 0);
        return 0;
    }

    std::vector<ProcInfo> tree = BuildTree(g_targetPid);
    std::vector<DWORD> ok;
    for (const auto& p : tree) {
        if (IsForbiddenName(p.name)) continue;
        HANDLE h = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, p.pid);
        if (!h) {
            Log(L"挂起 %s(PID %lu) 失败：OpenProcess 错误 %lu", p.name.c_str(), p.pid, GetLastError());
            continue;
        }
        LONG st = pNtSuspend ? pNtSuspend(h) : -1;
        CloseHandle(h);
        if (st != 0)
            Log(L"挂起 %s(PID %lu) 失败：NTSTATUS 0x%08X", p.name.c_str(), p.pid, (unsigned int)st);
        else
            ok.push_back(p.pid);
    }

    // 【竞态修复】提交前再查一次：状态已变就把刚挂起的进程原样恢复，不留悬空
    bool cancelled = FreezeCancelled(gen);
    if (cancelled) {
        for (DWORD pid : ok) {
            HANDLE h = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, pid);
            if (h) { if (pNtResume) pNtResume(h); CloseHandle(h); }
        }
        Log(L"冻结已取消（程序正在退出或目标已更换），已挂起的 %u 个进程已恢复。", (unsigned int)ok.size());
        ok.clear();
    }

    EnterCriticalSection(&g_cs);
    if (ok.empty()) {
        if (!cancelled) Log(L"冻结失败：没有任何进程被成功挂起（权限不足或进程受保护）。");
        PostMessageW(g_hwnd, WM_APP_FREEZE_DONE, 0, 0);
    } else {
        g_frozenPids = ok;
        g_frozen = true;
        g_awayTick = 0;
        PostMessageW(g_hwnd, WM_APP_FREEZE_DONE, (WPARAM)ok.size(), 0);
    }
    g_busy = false;
    LeaveCriticalSection(&g_cs);
    return 0;
}

static DWORD WINAPI ResumeWorker(LPVOID param)
{
    WorkParam* wp = (WorkParam*)param;
    bool restore = wp ? wp->restore : true;
    delete wp;

    EnterCriticalSection(&g_cs);
    if (g_busy || g_exiting) { LeaveCriticalSection(&g_cs); return 0; }
    if (!g_frozen && g_frozenPids.empty()) { LeaveCriticalSection(&g_cs); return 0; }
    g_busy = true;
    std::vector<DWORD> pids = g_frozenPids;
    LeaveCriticalSection(&g_cs);
    PostMessageW(g_hwnd, WM_APP_RESUME_BEGIN, 0, 0);

    for (DWORD pid : pids) {
        HANDLE h = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, pid);
        if (!h) {
            Log(L"恢复 PID %lu 失败：OpenProcess 错误 %lu", pid, GetLastError());
            continue;
        }
        LONG st = pNtResume ? pNtResume(h) : -1;
        CloseHandle(h);
        if (st != 0) Log(L"恢复 PID %lu 失败：NTSTATUS 0x%08X", pid, (unsigned int)st);
    }

    Sleep(ResumeDelay());
    if (restore && g_targetHwnd && IsWindow(g_targetHwnd)) {
        ShowWindow(g_targetHwnd, SW_RESTORE);
        SetForegroundWindow(g_targetHwnd);
    }

    EnterCriticalSection(&g_cs);
    g_frozenPids.clear();
    g_frozen = false;
    g_awayTick = 0;
    g_busy = false;
    LeaveCriticalSection(&g_cs);
    PostMessageW(g_hwnd, WM_APP_RESUME_DONE, restore ? 1 : 0, 0);
    return 0;
}

static void StartFreeze()
{
    HANDLE h = CreateThread(nullptr, 0, FreezeWorker, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
    else Log(L"创建冻结工作线程失败，错误 %lu。", GetLastError());
}

static void StartResume(bool restore)
{
    WorkParam* wp = new WorkParam{ restore };
    HANDLE h = CreateThread(nullptr, 0, ResumeWorker, wp, 0, nullptr);
    if (h) CloseHandle(h);
    else { delete wp; Log(L"创建恢复工作线程失败，错误 %lu。", GetLastError()); }
}

static void ToggleMonitoring()
{
    g_monitoring = !g_monitoring;
    SetWindowTextW(hBtnPause, g_monitoring ? L"暂停监控" : L"继续监控");
    Log(g_monitoring ? L"监控已继续。" : L"监控已暂停；已冻结的进程保持冻结，请手动恢复。");
}

static HWND FindMainWindowForPid(DWORD pid)
{
    struct Ctx { DWORD pid; HWND hwnd; };
    Ctx c{ pid, nullptr };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        Ctx* c = (Ctx*)lp;
        DWORD p = 0;
        GetWindowThreadProcessId(h, &p);
        if (p == c->pid && IsWindowVisible(h) && GetWindowTextLengthW(h) > 0) {
            c->hwnd = h;
            return FALSE;
        }
        return TRUE;
    }, (LPARAM)&c);
    return c.hwnd;
}

static void OnCaptureDone()
{
    KillTimer(g_hwnd, IDT_CAPTURE);
    g_capturing = false;
    // 【关键修复】先取前台窗口（此时应为游戏窗口），再显示工具自身窗口。
    // 旧代码先 ShowWindow/SetForegroundWindow 再 GetForegroundWindow，
    // 导致 fg == g_hwnd，永远"捕获失败"。
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg && fg != g_hwnd)
        GetWindowThreadProcessId(fg, &pid);

    if (fg && fg != g_hwnd && pid != 0 && !IsForbiddenPid(pid)) {
        BindTo(pid, fg);
    } else if (!fg || fg == g_hwnd) {
        Log(L"捕获失败：3 秒后前台窗口无效，或未成功切到游戏窗口。请重试。");
    } else if (pid == 0) {
        Log(L"捕获失败：无法取得窗口所属进程。");
    } else {
        Log(L"捕获失败：该进程在保护名单中，拒绝绑定。");
    }
    // 无论成败，恢复工具窗口显示
    if (g_offscreen)   // 必须早于任何可见显示，用户永远看不到这个窗口
        SetWindowPos(g_hwnd, nullptr, -32000, -32000, 0, 0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    ShowWindow(g_hwnd, g_offscreen ? SW_SHOWNOACTIVATE : SW_SHOW);
    if (!g_offscreen) SetForegroundWindow(g_hwnd);   // 后台验证绝不抢用户焦点
}

static void OnManualBind()
{
    wchar_t name[260] = { 0 };
    GetWindowTextW(hManual, name, 260);
    std::wstring n(name);
    if (n.empty()) { Log(L"请先填写进程名，例如 game.exe。"); return; }
    if (n.find(L".exe") == std::wstring::npos) n += L".exe";
    std::vector<ProcInfo> all = Snapshot();
    DWORD pid = 0;
    for (const auto& p : all) {
        std::wstring a = p.name, b = n;
        for (auto& c : a) c = towlower(c);
        for (auto& c : b) c = towlower(c);
        if (a == b) { pid = p.pid; break; }
    }
    if (!pid) { Log(L"未找到进程：%s", n.c_str()); return; }
    if (IsForbiddenPid(pid)) { Log(L"该进程在保护名单中，拒绝绑定。"); return; }
    HWND hwnd = FindMainWindowForPid(pid);
    if (!hwnd) { Log(L"绑定失败：该进程没有主窗口，无法按“窗口失焦”监控。请用“捕获当前窗口”方式。"); return; }
    BindTo(pid, hwnd);
}

// ---------- Fluent 绘制 ----------
static void FillRoundRect(HDC hdc, const RECT& rc, int radius, COLORREF fill, COLORREF border)
{
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ ob = SelectObject(hdc, br), op = SelectObject(hdc, pen);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(br);
    DeleteObject(pen);
}

// 准星拖拽取窗口：按下按钮后进入"取窗口"模式，松开鼠标时取光标下的进程
// - 尚未绑定主目标时：直接把它设为主目标（等价于"拖一下就锁定这个程序"）
// - 已绑定主目标时：把它的进程追加进当前进程树，一起冻结
static bool g_picking = false;
static bool g_pickBusy = false;             // 正在收尾，忽略自身引起的捕获变化通知
static POINT g_pickStart = { 0, 0 };        // 按下时的光标位置（用来区分"单击"和"拖拽"）
static HWND  g_pickTopWnd = nullptr;        // 拖拽期间被处理的主窗口
static LONG_PTR g_pickOrigEx = 0;           // 主窗口原始扩展样式

// 拖拽期间让主窗口半透明：目标窗口被本工具挡住时也能看到并瞄准
// 注意：这里不改 WS_EX_TRANSPARENT，命中判定由 WindowUnderPointSkippingSelf 自己跳过本进程窗口，
// 避免改样式打断已建立的鼠标捕获。
static void BeginPickVisual(HWND btn)
{
    HWND top = GetAncestor(btn, GA_ROOT);
    if (!top) return;
    g_pickTopWnd = top;
    LONG_PTR ex = GetWindowLongPtrW(top, GWL_EXSTYLE);
    g_pickOrigEx = ex;
    if (!(ex & WS_EX_LAYERED)) SetWindowLongPtrW(top, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    SetLayeredWindowAttributes(top, 0, 70, LWA_ALPHA);   // 约 27% 不透明
}

static void EndPickVisual()
{
    if (!g_pickTopWnd) return;
    SetLayeredWindowAttributes(g_pickTopWnd, 0, 255, LWA_ALPHA);
    if (!(g_pickOrigEx & WS_EX_LAYERED))
        SetWindowLongPtrW(g_pickTopWnd, GWL_EXSTYLE, g_pickOrigEx);   // 原本不是分层窗口就清除样式
    SetWindowPos(g_pickTopWnd, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    g_pickTopWnd = nullptr;
}

// 取光标下的窗口，跳过属于本工具进程的窗口（本工具可能正好盖住目标）
static HWND WindowUnderPointSkippingSelf(POINT pt)
{
    HWND w = WindowFromPoint(pt);
    while (w) {
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid != GetCurrentProcessId()) return w;
        // 本进程窗口：沿 Z 序往下找第一个覆盖该点且可见的外部窗口
        HWND next = GetWindow(w, GW_HWNDNEXT);
        while (next) {
            if (IsWindowVisible(next)) {
                RECT r; GetWindowRect(next, &r);
                if (PtInRect(&r, pt)) break;
            }
            next = GetWindow(next, GW_HWNDNEXT);
        }
        w = next;
    }
    return nullptr;
}

static void PickWindowAtCursor()
{
    POINT pt;
    GetCursorPos(&pt);
    HWND hit = WindowUnderPointSkippingSelf(pt);
    if (!hit) { Log(L"准星未命中任何窗口。"); return; }
    // 归到顶层窗口（点到子控件也认它的顶层）
    HWND root = GetAncestor(hit, GA_ROOT);
    if (!root) root = hit;
    DWORD pid = 0;
    GetWindowThreadProcessId(root, &pid);
    if (!pid) { Log(L"准星未取到进程。"); return; }
    if (pid == GetCurrentProcessId()) { Log(L"准星指到了本工具自己，已忽略。"); return; }
    if (IsForbiddenPid(pid)) { Log(L"该进程在保护名单中（系统进程/本工具），不能作为目标或加入进程树。"); return; }

    std::wstring name = L"(未知)";
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        wchar_t buf[MAX_PATH]; DWORD len = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
            name = buf;
            size_t p = name.find_last_of(L"\\/");
            if (p != std::wstring::npos) name = name.substr(p + 1);
        }
        CloseHandle(h);
    }

    // 还没有主目标：准星直接把抓到的程序设为主目标
    if (!g_captured) {
        BindTo(pid, root);
        Log(L"已用准星绑定主目标 %s(PID %lu)，切到别的窗口即会自动冻结。", name.c_str(), pid);
        return;
    }

    if (pid == g_targetPid) { Log(L"%s(PID %lu) 就是当前主目标，无需重复添加。", name.c_str(), pid); return; }

    bool already = false;
    for (const auto& t : BuildTree(g_targetPid, false))
        if (t.pid == pid) { already = true; break; }
    if (already) { Log(L"%s(PID %lu) 已在进程树中，无需重复添加。", name.c_str(), pid); return; }

    g_extraPids.insert(pid);
    g_excludedPids.erase(pid);
    RefreshTreeUi();
    Log(L"已用准星把 %s(PID %lu) 加入进程树，切走后会一起冻结。", name.c_str(), pid);
}

static LRESULT CALLBACK BtnProc(HWND h, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto it = g_buttons.find(h);
    if (it == g_buttons.end()) return DefWindowProcW(h, msg, wParam, lParam);
    BtnInfo& b = it->second;
    switch (msg) {
    case WM_MOUSEMOVE:
        if (g_picking && b.id == IDC_BTN_PICK) SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        if (!b.hot) {
            b.hot = true;
            TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
            TrackMouseEvent(&t);
            InvalidateRect(h, nullptr, FALSE);
        }
        break;
    case WM_MOUSELEAVE:
        b.hot = false; InvalidateRect(h, nullptr, FALSE);
        break;
    case WM_SETCURSOR:
        if (b.id == IDC_BTN_PICK) {
            SetCursor(LoadCursorW(nullptr, g_picking ? IDC_CROSS : IDC_HAND));
            return TRUE;
        }
        break;
    // 准星按钮：按下进入"取窗口"模式，拖到目标程序上松手即取窗口
    case WM_LBUTTONDOWN:
        if (b.id == IDC_BTN_PICK) {
            b.pressed = true;
            GetCursorPos(&g_pickStart);
            BeginPickVisual(h);      // 先改外观，再取捕获（改样式可能打断捕获，必须在其后取）
            SetCapture(h);
            g_picking = true;
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            InvalidateRect(h, nullptr, FALSE);
            Log(g_captured
                ? L"准星已激活：按住拖到要加入进程树的程序窗口上，松手即可。"
                : L"准星已激活：按住拖到要锁定的程序窗口上，松手即设为主目标。");
            return 0;
        }
        b.pressed = true; InvalidateRect(h, nullptr, FALSE);
        break;
    case WM_LBUTTONUP:
        if (b.id == IDC_BTN_PICK) {
            b.pressed = false;
            if (g_picking) {
                g_pickBusy = true;
                g_picking = false;
                if (GetCapture() == h) ReleaseCapture();
                POINT up; GetCursorPos(&up);
                int dx = up.x - g_pickStart.x, dy = up.y - g_pickStart.y;
                bool dragged = (dx * dx + dy * dy) > 64;   // 位移 ≥ 8px 才算拖拽
                if (!dragged) {
                    EndPickVisual();
                    Log(L"准星已取消：请按住准星拖到目标程序窗口上再松手。");
                } else {
                    PickWindowAtCursor();   // 先取窗口（此时主窗口仍是半透明）
                    EndPickVisual();        // 再恢复窗口外观
                }
                g_pickBusy = false;
                InvalidateRect(h, nullptr, FALSE);
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return 0;
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        b.pressed = false; InvalidateRect(h, nullptr, FALSE);
        break;
    case WM_CAPTURECHANGED:
        // 捕获被系统过程释放（如拖出按钮后松手）时，复位按下态并恢复窗口外观
        if (b.id == IDC_BTN_PICK && g_picking && !g_pickBusy) { g_picking = false; EndPickVisual(); }
        if (b.pressed) { b.pressed = false; InvalidateRect(h, nullptr, FALSE); }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_NCDESTROY: {
        WNDPROC old = b.oldProc;
        g_buttons.erase(it);
        return CallWindowProc(old, h, msg, wParam, lParam);
    }
    }
    return CallWindowProc(b.oldProc, h, msg, wParam, lParam);
}

static HWND MakeButton(HWND parent, const wchar_t* text, int x, int y, int w, int h, int id, bool primary, bool checkable = false, bool checked = false)
{
    x = Scale(x); y = Scale(y); w = Scale(w); h = Scale(h);  // 设计坐标 → DPI 物理像素
    HWND b = CreateWindowExW(0, L"BUTTON", text,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
        x, y, w, h, parent, (HMENU)(INT_PTR)id, g_hInst, nullptr);
    SendMessageW(b, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
    TagFontType(b, g_fontBody);
    BtnInfo info;
    info.id = id; info.primary = primary; info.hot = false; info.pressed = false;
    info.checkable = checkable;
    info.checked = checkable && checked;
    info.oldProc = (WNDPROC)SetWindowLongPtrW(b, GWLP_WNDPROC, (LONG_PTR)BtnProc);
    g_buttons[b] = info;
    return b;
}

static void DrawButton(const DRAWITEMSTRUCT* d)
{
    auto it = g_buttons.find(d->hwndItem);
    bool primary = it != g_buttons.end() && it->second.primary;
    bool hot = it != g_buttons.end() && it->second.hot;
    bool pressed = it != g_buttons.end() && it->second.pressed;

    // Win11 圆角勾选框
    if (it != g_buttons.end() && it->second.checkable) {
        bool checked = it->second.checked;
        bool focused = (d->itemState & ODS_FOCUS) != 0;
        RECT rc = d->rcItem;
        HDC hdc = d->hDC;
        // 背景（卡片色）
        HBRUSH bg = CreateSolidBrush(g_card);
        FillRect(hdc, &rc, bg);
        DeleteObject(bg);
        // 方框（尺寸与圆角随 DPI 缩放；FillRoundRect 的 radius 是椭圆直径，R_CHK=10 → 等效半径 5）
        int box = Scale(18);
        int by = rc.top + ((rc.bottom - rc.top) - box) / 2;
        RECT boxrc = { rc.left + Scale(2), by, rc.left + Scale(2) + box, by + box };
        COLORREF fill = checked ? g_accent : (hot ? g_btnHover : g_card);
        COLORREF line = checked ? g_accent : (hot ? g_textDim : g_border);
        FillRoundRect(hdc, boxrc, Scale(R_CHK), fill, line);
        // 勾（笔宽与折线坐标随 DPI 缩放；R_CHK=10 时直边较长，折线可回到原坐标，居中不贴边）
        if (checked) {
            HPEN pen = CreatePen(PS_SOLID, Scale(2), RGB(255, 255, 255));
            HGDIOBJ op = SelectObject(hdc, pen);
            POINT pts[3] = {
                { boxrc.left + Scale(4), boxrc.top + Scale(9) },
                { boxrc.left + Scale(8), boxrc.top + Scale(13) },
                { boxrc.left + Scale(14), boxrc.top + Scale(5) }
            };
            Polyline(hdc, pts, 3);
            SelectObject(hdc, op);
            DeleteObject(pen);
        }
        // 文本
        RECT trc = rc;
        trc.left = boxrc.right + Scale(10);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, g_text);
        wchar_t text[128];
        GetWindowTextW(d->hwndItem, text, 128);
        HFONT f = (HFONT)SendMessageW(d->hwndItem, WM_GETFONT, 0, 0);
        HGDIOBJ of = f ? SelectObject(hdc, f) : nullptr;
        DrawTextW(hdc, text, -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (of) SelectObject(hdc, of);
        return;
    }

    // 准星按钮：画一个"瞄准器"图标（圆 + 十字刻度），按下时高亮
    if (it != g_buttons.end() && it->second.id == IDC_BTN_PICK) {
        RECT rc = d->rcItem;
        bool pkP = it->second.pressed;
        bool pkH = it->second.hot;
        COLORREF bg = pkP ? g_btnPress : (pkH ? g_btnHover : g_btnBg);
        FillRoundRect(d->hDC, rc, Scale(R_BTN), bg, g_border);

        HDC hdc = d->hDC;
        int cx = (rc.left + rc.right) / 2;
        int cy = (rc.top + rc.bottom) / 2;
        int r = Scale(8);
        COLORREF ic = pkP ? g_accent : g_text;
        HPEN pen = CreatePen(PS_SOLID, Scale(2), ic);
        HGDIOBJ op = SelectObject(hdc, pen);
        HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Ellipse(hdc, cx - r, cy - r, cx + r, cy + r);
        MoveToEx(hdc, cx, cy - r - Scale(4), nullptr); LineTo(hdc, cx, cy - r + Scale(2));
        MoveToEx(hdc, cx, cy + r - Scale(2), nullptr); LineTo(hdc, cx, cy + r + Scale(4));
        MoveToEx(hdc, cx - r - Scale(4), cy, nullptr); LineTo(hdc, cx - r + Scale(2), cy);
        MoveToEx(hdc, cx + r - Scale(2), cy, nullptr); LineTo(hdc, cx + r + Scale(4), cy);
        SelectObject(hdc, op);
        SelectObject(hdc, ob);
        DeleteObject(pen);
        return;
    }

    COLORREF bg, fg, border;
    if (primary) {
        bg = pressed ? g_accentPress : (hot ? g_accentHover : g_accent);
        fg = RGB(255, 255, 255);
        border = bg;
    } else {
        bg = pressed ? g_btnPress : (hot ? g_btnHover : g_btnBg);
        fg = g_text;
        border = g_border;
    }

    RECT rc = d->rcItem;
    FillRoundRect(d->hDC, rc, Scale(R_BTN), bg, border);

    SetBkMode(d->hDC, TRANSPARENT);
    SetTextColor(d->hDC, fg);
    wchar_t text[128];
    GetWindowTextW(d->hwndItem, text, 128);
    HFONT f = (HFONT)SendMessageW(d->hwndItem, WM_GETFONT, 0, 0);
    HGDIOBJ of = f ? SelectObject(d->hDC, f) : nullptr;
    DrawTextW(d->hDC, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (of) SelectObject(d->hDC, of);
}

// ---------- Fluent 输入框 / 列表框：圆角裁剪 + 悬停/聚焦描边 ----------
// 用「差集遮角」代替 SetWindowRgn：region 会把 RoundRect 描边自身也裁掉，
// 留下方角实色块；这里改为在绘制阶段只把四个角的楔形小块涂成父表面色。
// 参数 radius 与 FillRoundRect 一致，都是 GDI 的椭圆直径。
static void MaskCtlCorners(HDC hdc, int w, int ht, int radius, COLORREF surf)
{
    if (!hdc || w <= 0 || ht <= 0) return;
    HRGN full = CreateRectRgn(0, 0, w, ht);
    HRGN round = CreateRoundRectRgn(0, 0, w + 1, ht + 1, radius, radius);
    HRGN corners = CreateRectRgn(0, 0, 0, 0);
    if (full && round && corners && CombineRgn(corners, full, round, RGN_DIFF) != ERROR) {
        HBRUSH br = CreateSolidBrush(surf);
        if (br) {
            FillRgn(hdc, corners, br);
            DeleteObject(br);
        }
    }
    if (corners) DeleteObject(corners);
    if (round) DeleteObject(round);
    if (full) DeleteObject(full);
}

// 控件所在表面色：控件矩形纵向落在某张卡片内 → 卡片色 g_card，否则 → 页面底色 g_bg。
// 目前 9 个 Fluent 控件都在卡片上，但遮角/描边外圈必须跟着父表面走，
// 否则将来有控件落在页面底色上时，四角会露出一圈浅色污渍。
static COLORREF SurfaceColorForCtl(HWND h)
{
    RECT wr;
    if (!GetWindowRect(h, &wr)) return g_card;
    HWND parent = GetParent(h);
    if (parent) MapWindowPoints(HWND_DESKTOP, parent, (LPPOINT)&wr, 2);
    UINT dpi = g_dpi ? g_dpi : 96;
    int x = MulDiv((int)wr.left, 96, (int)dpi);   // 物理像素 → 设计像素
    int y = MulDiv((int)wr.top, 96, (int)dpi);
    int cx = MulDiv((int)(wr.right - wr.left), 96, (int)dpi);
    const int cardY[3] = { CARD1_Y, CARD2_Y, CARD3_Y };
    const int cardH[3] = { CARD1_H, CARD2_H, CARD3_H };
    for (int i = 0; i < 3; ++i) {
        bool insideY = (y >= cardY[i] && y <= cardY[i] + cardH[i]);
        bool insideX = (x >= PAD_PAGE) && (x + cx <= (parent ? ClientWidthDesign(parent) : 0) - PAD_PAGE + 1);
        if (insideY && insideX) return g_card;
    }
    return g_bg;
}

// 自绘深色滚动条（v1.12）
// ---------------------------------------------------------------------------
// 实测：LISTBOX 的滚动条完全不认 DarkMode_Explorer 主题类（哪怕再叠加
// uxtheme SetPreferredAppMode(ForceDark)），系统照样画浅色经典滚动条；
// EDIT 认主题类，但两个控件并排时样式必须一致（一个有箭头一个没有会很难看）。
//
// 因此改为「系统照常画 + 我们整条覆盖」：
//   · 交互（拖滑块 / 点槽 / 箭头区 / 滚轮 / 键盘 / LB_SETTOPINDEX）仍由系统
//     滚动条处理，一个字节的输入逻辑都不重写，没有回归风险；
//   · 我们只接管滚动条那一条像素：深灰槽 + 圆角滑块 + 两端 V 形箭头。
//
// 滑块几何必须取「系统的真实布局」而不是自己反算（DEF-v112-01）：
// 系统滚动条两端各留一跳箭头按钮（本机 225% DPI 下 38px），自己按整条高度
// 反算会漏掉这两段，画出来的滑块在顶端高出 38px、底端低出 38px，而鼠标命中
// 仍由系统按「箭头区 / 轨道 / 真滑块」判定 → 看到的位置和能拖的位置错位，
// 表现为「按看得见的滑块拖，列表纹丝不动」。
// 现在直接读 GetScrollBarInfo(h, OBJID_VSCROLL) 的 xyThumbTop / xyThumbBottom
// （系统给的就是滑块矩形），drawing 与 hit-test 天然逐像素一致。
// 浅色主题直接不画，保持系统样式（浅色下滚动条不该变黑）。
// ---- 深色滚动条状态（v1.16：单一来源，修"悬停/拖动时两色来回跳"）----
// 覆盖窗每拍由 UpdateScrollbarOverlays 算好 hover/pressed 存入 g_sbOverlayPrev，
// 绘制函数只读它，不再各自 GetCursorPos/GetKeyState。否则"判定是否重绘"与
// "实际取色"是两次独立读取：光标在条带边缘或拖动时会取到不同结果，闪跳两色。
// 定义上移到这里，是因为 PaintScrollbarOverride / ScrollbarThumbColor 都要读它。
static HWND g_sbOverlay[2] = { nullptr, nullptr };      // [0]=hList, [1]=hMsg
static HWND g_sbOverlayTarget[2] = { nullptr, nullptr };
static bool g_sbOverlayBroken = false;
struct SbOverlayState { RECT rect; int pos; int maxv; int page; bool hover; bool pressed; bool visible; };
static SbOverlayState g_sbOverlayPrev[2] = {};   // 每拍末尾已写为当前帧状态，绘制直接读
static COLORREF ScrollbarThumbColor(HWND ctl);   // 定义见下方（三态取色）

static void DrawScrollbarArrow(HDC hdc, const RECT& btn, bool up, COLORREF color)
{
    int cx = (btn.left + btn.right) / 2;
    int cy = (btn.top + btn.bottom) / 2;
    int hw = Scale(4); if (hw < 2) hw = 2;
    int hh = Scale(3); if (hh < 2) hh = 2;
    POINT p[3];
    if (up) {
        p[0].x = cx - hw; p[0].y = cy + hh;
        p[1].x = cx;      p[1].y = cy - hh;
        p[2].x = cx + hw; p[2].y = cy + hh;
    } else {
        p[0].x = cx - hw; p[0].y = cy - hh;
        p[1].x = cx;      p[1].y = cy + hh;
        p[2].x = cx + hw; p[2].y = cy - hh;
    }
    HBRUSH br = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_NULL, 0, color);
    if (br && pen) {
        HGDIOBJ ob = SelectObject(hdc, br);
        HGDIOBJ op = SelectObject(hdc, pen);
        Polygon(hdc, p, 3);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
    }
    if (br) DeleteObject(br);
    if (pen) DeleteObject(pen);
}

// 滚动条条带的物理宽度必须恒定取系统度量，不能用「窗口宽 − 客户区宽」。
// LISTBOX/EDIT 的滚动条随内容量、鼠标悬停在「占位 / overlay 不占位」间切换，
// 客户区右边界随之在 633↔667 跳（实测），差值会让覆盖窗时粗时细、时隐时现。
static int ScrollbarStripWidth(HWND ctl)
{
    typedef int (WINAPI* PFN_GSMFD)(int, UINT);
    typedef UINT(WINAPI* PFN_GDFW)(HWND);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    PFN_GSMFD pGsmfd = u32 ? (PFN_GSMFD)GetProcAddress(u32, "GetSystemMetricsForDpi") : nullptr;
    PFN_GDFW pGdfw = u32 ? (PFN_GDFW)GetProcAddress(u32, "GetDpiForWindow") : nullptr;
    UINT dpi = pGdfw ? pGdfw(ctl) : g_dpi;
    int sw = pGsmfd ? pGsmfd(SM_CXVSCROLL, dpi) : Scale(17);
    if (sw < 4) sw = Scale(17);
    return sw;
}

// 全局统一细滚动条（v1.17）：交互仍全走系统滚动条（覆盖窗 WM_NCHITTEST→HTTRANSPARENT
// 穿透），视觉上先用卡片底色盖掉系统经典粗条（带箭头的宽槽），再只画一条细槽 + 细圆角
// 滑块。深色 / 浅色 / 跟随系统三套主题共用这套绘制，杜绝"深色细条 + 浅色粗条"混用。
static void PaintScrollbarOverride(HDC hdc, HWND h, int w, int ht)
{
    if (!hdc) return;
    if (w <= 4 || ht <= 4) return;
    if (!(GetWindowLongPtrW(h, GWL_STYLE) & WS_VSCROLL)) return;

    // 宽度锚点用恒定的系统滚动条宽度，不用会跳变的 cr.right——否则占位切换
    // 的过渡帧取到中间宽度，覆盖窗/绘制就忽粗忽细。
    int sw = ScrollbarStripWidth(h);
    int sbLeft = w - sw;
    if (sbLeft < 0) sbLeft = 0;
    if (w - sbLeft < 4) return;

    // 但"画不画"必须看系统滚动条此刻是否真占位：内容不足时 LISTBOX 收起滚动条，
    // 客户区扩展到窗口右缘（cr.right 逼近 w）。此时降级路径（覆盖窗隐藏）若照画
    // 37px 槽，会盖住本应完整显示的客户区文本。占位时 w-cr.right≈sw，收起时≈0。
    RECT cr;
    if (!GetClientRect(h, &cr)) return;
    if (w - cr.right < sw - 4) return;   // 滚动条未占位 → 不画，露出完整客户区

    // 上下左右各缩进 1px：那是 DrawCtlBorder 的描边环，别盖掉它。
    // 先用控件**自身的客户区底色**(g_input)把整条系统粗条盖住（否则带箭头的经典条
    // 会从细条两侧露出），再在这条"干净底"上只画细槽 + 细滑块。
    // 必须用 g_input 而非 SurfaceColorForCtl(卡片色)：客户区底色是 g_input，
    // 填卡片色会让条带与文本区之间出现一条色差带，视觉上就是"右侧空白/白框"。
    RECT band = { sbLeft, 1, w - 1, ht - 1 };
    if (band.right - band.left < 3 || band.bottom - band.top < 8) return;
    HBRUSH surface = CreateSolidBrush(g_input);
    if (surface) { FillRect(hdc, &band, surface); DeleteObject(surface); }

    // ---- 能不能滚 ----
    SCROLLINFO si = { sizeof(si) };
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    bool haveSi = GetScrollInfo(h, SB_VERT, &si) != 0;
    int range = haveSi ? (si.nMax - si.nMin + 1) : 0;
    int page = haveSi ? (int)si.nPage : 0;
    bool scrollable = haveSi && si.nMax > si.nMin && page < range;

    // ---- 细条几何：宽 6px@100%DPI（贴右），高贯穿整条，无箭头 ----
    // 图2的细条是一条窄轨道 + 细滑块、没有上下三角。宽度锚点仍取系统度量换算，
    // 但这个值是常量，与占位/客户区边界无关，所以三主题、各交互下都恒定。
    // 必须贴条带右缘（紧贴控件右边框）：贴左会在细条与右边框之间留出约 23px 的
    // 纯底色空白带，看起来像滚动条右边多了一条空白框。
    int fineW = Scale(6);
    if (fineW < 2) fineW = 2;
    int fineRight = band.right;                 // 贴右：右缘紧贴控件边框，无右侧空白
    int fineLeft = fineRight - fineW;
    if (fineLeft < band.left) fineLeft = band.left;

    int trackTop = band.top, trackBot = band.bottom;
    int trackLen = trackBot - trackTop;
    if (trackLen <= 0 || fineRight - fineLeft < 2) return;

    // 细槽：比客户区底色略深一点点，几乎不可见，只勾出轨道轮廓（图2是暗色细线）。
    // 可滚 / 不可滚都画这条贯穿细槽，保证是一条完整的细条而不是悬空的滑块色块。
    COLORREF grooveColor = BlendColor(g_input, g_text, g_dark ? 8 : 6);
    RECT grooveRect = { fineLeft, trackTop, fineRight, trackBot };
    HBRUSH groove = CreateSolidBrush(grooveColor);
    if (groove) { FillRect(hdc, &grooveRect, groove); DeleteObject(groove); }
    if (!scrollable) return;   // 不可滚：只有细槽，不画滑块

    // 滑块：细圆角胶囊，长度按页比例、下限保证可见；三态取色沿用统一状态源
    if (range < 1) range = 1;
    if (page < 1) page = 1;
    int thumbLen = (int)(((long long)trackLen * page) / range);
    int minThumb = Scale(14);                    // 细条也要看得见、拖得住
    if (minThumb < 8) minThumb = 8;
    if (thumbLen < minThumb) thumbLen = minThumb;
    if (thumbLen > trackLen) thumbLen = trackLen;
    int span = range - page;
    int ofs = 0;
    if (span > 0)
        ofs = (int)(((long long)(si.nPos - si.nMin) * (trackLen - thumbLen)) / span);
    if (ofs < 0) ofs = 0;
    if (ofs > trackLen - thumbLen) ofs = trackLen - thumbLen;

    RECT th = { fineLeft, trackTop + ofs, fineRight, trackTop + ofs + thumbLen };
    if (th.bottom <= th.top) return;

    // 圆角胶囊直径取滑块宽度，保证是细长胶囊而非圆点
    int dia = th.right - th.left;
    HRGN rgn = CreateRoundRectRgn(th.left, th.top, th.right + 1, th.bottom + 1, dia, dia);
    HBRUSH thumb = CreateSolidBrush(ScrollbarThumbColor(h));
    if (rgn && thumb) FillRgn(hdc, rgn, thumb);
    if (thumb) DeleteObject(thumb);
    if (rgn) DeleteObject(rgn);
}

// 看门狗：系统有好几条路径会**绕过 WM_PAINT / WM_NCPAINT** 直接重画滚动条
// （LB_SETTOPINDEX、滚动条拖拽的模态追踪循环、主题刷新…），画完也不会通知我们，
// 于是会出现「界面明明深色，滚动条忽然变回浅色，直到下一次有消息进来」。
// 这里每 300ms 采一个像素：只要条带中线既不是槽色也不是滑块色，就说明被覆盖了，
// 立刻补绘。正常状态下只花 2 次 GetPixel，几乎无开销；GetPixel 若不可用会一直
// 判定为「被覆盖」，退化成无条件补绘，语义仍然正确。
// 光标是否落在某控件矩形内（用于看门狗的快拍判定）
static bool CursorInsideCtl(HWND h, POINT screenPt)
{
    RECT r;
    if (!h || !GetWindowRect(h, &r)) return false;
    return PtInRect(&r, screenPt) != 0;
}

// 滚动条滑块/箭头的三态取色（v1.16）。
// 覆盖窗把系统滚动条盖住后，系统的悬停高亮/按下变深也看不见了，必须自己补：
// 静止 85 / 悬停 106 / 按住或拖拽 55（都以 g_card 为底混合 g_text 得到）。
// 状态由 UpdateScrollbarOverlays 每拍统一算好存入 g_sbOverlayPrev，本函数只读，
// 不再现场读光标/按键——否则"判定是否重绘"与"实际取色"是两次独立读取，
// 光标在条带边缘或拖动时会取到不同结果，在悬停/静止两色之间来回闪跳。
static COLORREF ScrollbarThumbColor(HWND ctl)
{
    COLORREF idle = BlendColor(g_card, g_text, 20);      // (85,85,85)
    // 降级路径（覆盖窗创建失败）没有心跳驱动，仍现场读光标，行为保持原样
    if (g_sbOverlayBroken) {
        RECT wr, cr;
        if (!ctl || !GetWindowRect(ctl, &wr) || !GetClientRect(ctl, &cr)) return idle;
        RECT bar = { wr.right - ((wr.right - wr.left) - cr.right), wr.top,
                     wr.right, wr.bottom };
        POINT pt;
        bool over = GetCursorPos(&pt) && PtInRect(&bar, pt);
        if (g_forceHover) over = true;
        if (!over) return idle;
        if (GetKeyState(VK_LBUTTON) < 0) return BlendColor(g_card, g_text, 6);
        return BlendColor(g_card, g_text, 30);
    }
    // 正常路径：只读每拍算好的状态，与 InvalidateRect 的判定同源，保证一帧一致
    int idx = (ctl == g_sbOverlayTarget[1]) ? 1 : 0;
    if (!g_sbOverlayPrev[idx].hover) return idle;
    if (g_sbOverlayPrev[idx].pressed) return BlendColor(g_card, g_text, 6);   // (55,55,55)
    return BlendColor(g_card, g_text, 30);                                     // (106,106,106)
}

static void EnsureScrollbarPainted(HWND h)
{
    if (!h) return;   // 三主题统一细条：浅色降级路径也要补绘
    if (!(GetWindowLongPtrW(h, GWL_STYLE) & WS_VSCROLL)) return;
    RECT wr;
    if (!GetWindowRect(h, &wr)) return;
    int w = wr.right - wr.left, ht = wr.bottom - wr.top;
    if (w <= 8 || ht <= 8) return;
    RECT cr;
    if (!GetClientRect(h, &cr)) return;
    if (w - cr.right < 4) return;

    HDC hdc = GetWindowDC(h);
    if (!hdc) return;
    COLORREF track = g_card, thumb = BlendColor(g_card, g_text, 20);
    COLORREF now = GetPixel(hdc, cr.right + (w - cr.right) / 2, ht / 2);
    if (now != track && now != thumb)
        PaintScrollbarOverride(hdc, h, w, ht);
    ReleaseDC(h, hdc);
}

// ---------- 主题分段滑块（v1.15） ----------
// 一个自绘子控件：圆角容器 + 三段（浅色 / 深色 / 跟随系统）+ 强调色胶囊滑块。
// 滑块用 WM_TIMER 插值动画滑到目标段；点击段直接 SetThemeMode。
// 选中态由"滑块位置"表达，不再使用三个 BUTTON 子控件的 selected 属性。
static void ThemeSegRects(HWND h, RECT segs[3])
{
    RECT rc; GetClientRect(h, &rc);
    int w = rc.right - rc.left, hh = rc.bottom - rc.top;
    if (w <= 0 || hh <= 0) {
        segs[0] = segs[1] = segs[2] = { 0, 0, 0, 0 };
        return;
    }
    // 按 64:64:108 分配（跟随系统段取"剩余宽度"= 236-64-64 = 108）。
    // 注意：设计文档里的 92 是旧值，实际 w2 = w - w0 - w1 = 108/236，
    // 别按 92 反推段中心（会差 17.5px）。
    int w0 = MulDiv(w, 64, 236), w1 = MulDiv(w, 64, 236);
    int w2 = w - w0 - w1;
    segs[0] = { 0, 0, w0, hh };
    segs[1] = { w0, 0, w0 + w1, hh };
    segs[2] = { w0 + w1, 0, w0 + w1 + w2, hh };
}

void StartThemeSegAnim()
{
    if (hThemeSeg) SetTimer(hThemeSeg, 1, 16, nullptr);   // 推进到目标即停
}

static void PaintThemeSeg(HDC hdc, HWND h)
{
    RECT rc; GetClientRect(h, &rc);
    int w = rc.right - rc.left, hh = rc.bottom - rc.top;
    if (!hdc || w <= 2 || hh <= 2) return;
    RECT segs[3]; ThemeSegRects(h, segs);
    int toIdx = ThemeSegIndex(g_themeMode);

    // 容器：卡片底 + 1px 控件描边，圆角与按钮一致
    FillRoundRect(hdc, rc, Scale(R_BTN), g_card, g_border);

    int pad = Scale(3); if (pad < 1) pad = 1;

    // 悬停段提亮（仅未选中段；GDI 无 alpha，用混合色等效约 12% 叠加）。
    // 必须画成**与滑块胶囊同款的圆角胶囊**（同 pad 内缩、同 Scale(R_BTN) 圆角）：
    // 早先用 FillRect 整段填充，悬停高亮成了直角色块，与圆角容器/圆角滑块
    // 风格冲突（用户反馈"跟随鼠标的阴影是直角的"）。内缩后也不会顶到容器边缘，
    // 段与段的接缝处同样不会露出直角。
    if (g_segHover >= 0 && g_segHover < 3 && g_segHover != toIdx) {
        RECT hrc = { segs[g_segHover].left + pad, pad, segs[g_segHover].right - pad, hh - pad };
        COLORREF hoverColor = BlendColor(g_card, g_textDim, 12);
        if (hrc.right > hrc.left && hrc.bottom > hrc.top)
            FillRoundRect(hdc, hrc, Scale(R_BTN), hoverColor, hoverColor);
    }

    // 滑块（动画推进由 WM_TIMER 改 g_segAnimX/g_segAnimW）
    RECT target = segs[toIdx];
    if (g_segAnimX < 0 || g_segAnimX > w) {
        g_segAnimX = target.left;
        g_segAnimW = target.right - target.left;
    }
    RECT thumb = { g_segAnimX + pad, pad, g_segAnimX + g_segAnimW - pad, hh - pad };
    if (thumb.right > thumb.left && thumb.bottom > thumb.top)
        FillRoundRect(hdc, thumb, Scale(R_BTN), g_accent, g_accent);

    // 三段文字：滑块当前覆盖的段用白字，其余用 g_textDim（深浅两套配色都成立）
    int thumbMid = g_segAnimX + g_segAnimW / 2;
    SetBkMode(hdc, TRANSPARENT);
    HFONT f = g_fontSmall;
    HGDIOBJ of = f ? SelectObject(hdc, f) : nullptr;
    const wchar_t* labels[3] = { L"浅色", L"深色", L"跟随系统" };
    for (int i = 0; i < 3; ++i) {
        bool under = (thumbMid >= segs[i].left && thumbMid < segs[i].right);
        SetTextColor(hdc, under ? RGB(255, 255, 255) : g_textDim);
        DrawTextW(hdc, labels[i], -1, &segs[i], DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    if (of) SelectObject(hdc, of);
}

static LRESULT CALLBACK ThemeSegProc(HWND h, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        // DEF-SEG-01：尺寸变化（DPI 缩放 / 布局变化）时胶囊缓存必须重算。
        // g_segAnimX/g_segAnimW 是客户区像素，模块窗口被 ScaleChildProc 放大后
        // 缓存仍是旧像素 → 胶囊停在旧坐标、视觉落到隔壁段（高度走 rect 推导所以正常）。
        // 直接重定位到当前 ThemeSegIndex 对应段（跳过动画，终点精确对齐段中心），
        // 任何尺寸来源（WM_SIZE 必经）都被覆盖，且统一走 ThemeSegRects 同一套公式。
        {
            RECT segs[3]; ThemeSegRects(h, segs);
            RECT target = segs[ThemeSegIndex(g_themeMode)];
            g_segAnimX = target.left;
            g_segAnimW = target.right - target.left;
            KillTimer(h, 1);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(h, &ps);
        PaintThemeSeg(hdc, h);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_PRINT:
    case WM_PRINTCLIENT: {
        // 后台取证（PrintWindow）：画最终状态
        HDC hdc = (HDC)wParam;
        if (hdc) PaintThemeSeg(hdc, h);
        return 0;
    }
    case WM_MOUSEMOVE: {
        // 只有真实鼠标在窗口内时才注册 LEAVE 追踪。
        // 消息驱动（测试用 WM_MOUSEMOVE 坐标消息）时真实鼠标并不在窗口上，
        // 若照常 TrackMouseEvent(TME_LEAVE)，系统会立刻补一发 WM_MOUSELEAVE
        // 把刚设置的悬停态清掉（悬停高亮永远画不出来）。
        POINT cpt;
        RECT wrc;
        if (GetCursorPos(&cpt) && GetWindowRect(h, &wrc) && PtInRect(&wrc, cpt)) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, h, 0 };
            TrackMouseEvent(&tme);
        }
        int x = (int)(short)LOWORD(lParam);
        RECT segs[3]; ThemeSegRects(h, segs);
        int idx = -1;
        for (int i = 0; i < 3; ++i)
            if (x >= segs[i].left && x < segs[i].right) { idx = i; break; }
        if (idx != g_segHover) {
            g_segHover = idx;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE: {
        // 真实鼠标已离开才清悬停（防御：消息驱动场景若被误发 LEAVE 也不清）
        POINT cpt;
        RECT wrc;
        if (GetCursorPos(&cpt) && GetWindowRect(h, &wrc) && PtInRect(&wrc, cpt))
            return 0;
        if (g_segHover != -1) {
            g_segHover = -1;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        int x = (int)(short)LOWORD(lParam);
        RECT segs[3]; ThemeSegRects(h, segs);
        static const int kMode[3] = { 1, 2, 0 };   // 段 0=浅色 1=深色 2=跟随系统 → 主题模式
        for (int i = 0; i < 3; ++i) {
            if (x >= segs[i].left && x < segs[i].right) {
                SetThemeMode(kMode[i]);
                return 0;
            }
        }
        return 0;
    }
    case WM_TIMER:
        if (wParam == 1) {
            RECT segs[3]; ThemeSegRects(h, segs);
            RECT target = segs[ThemeSegIndex(g_themeMode)];
            if (g_segAnimX < 0 || g_segAnimX > (segs[2].right)) {
                g_segAnimX = target.left;
                g_segAnimW = target.right - target.left;
            }
            int dx = target.left - g_segAnimX;
            int dw = (target.right - target.left) - g_segAnimW;
            int adx = dx < 0 ? -dx : dx;
            int adw = dw < 0 ? -dw : dw;
            if (adx <= 2 && adw <= 2) {
                g_segAnimX = target.left;
                g_segAnimW = target.right - target.left;
                KillTimer(h, 1);                      // 到位即停，空闲零绘制
            } else {
                // 16ms/帧、步进 1/4 剩余距离 → 约 100-180ms 到位
                int stepX = dx / 4, stepW = dw / 4;
                if (stepX == 0 && dx != 0) stepX = (dx > 0 ? 1 : -1);
                if (stepW == 0 && dw != 0) stepW = (dw > 0 ? 1 : -1);
                g_segAnimX += stepX;
                g_segAnimW += stepW;
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        break;
    }
    return DefWindowProcW(h, msg, wParam, lParam);
}

// ---------- 覆盖子窗口（v1.13 方案 A） ----------
// 背景：系统滚动时是**增量绘制**——只重画「轨道+滑块」那块矩形，直接写滚动条 DC，
// 既不产生 WM_PAINT 也不产生 WM_NCPAINT，所以任何"事后补绘"都只能把浅色窗口从
// 818ms 压到 30~120ms，压不到 0（QA 逐帧取证 + 我的 4x 放大图都证实：
// 补绘后箭头是深色、中间轨道又被系统画回浅色）。
//
// 方案：在滚动条条带上盖一个**同线程兄弟子窗口**（父窗口＝主窗口，因为子窗口会被
// 父控件裁剪到客户区，盖不住非客户区的滚动条），由我们自己画槽/滑块/箭头。
// 系统在它底下怎么画都不可见，结构上不可能再闪。
//   · 鼠标：WM_NCHITTEST 返回 HTTRANSPARENT → 命中继续落到下面的系统滚动条，
//     拖动/箭头/点槽/滚轮/焦点全部保持系统原生行为，我们一个字节都不接管；
//   · 视觉：滑块与箭头三态（静止/悬停/按住）由我们自己画；
//   · 降级：创建失败 → 覆盖窗为空 → 仍然走原来的逐像素补绘路径。
// 覆盖窗句柄与状态定义已上移到 PaintScrollbarOverride 之前（见上方滚动条一节），
// 使绘制函数能读 g_sbOverlayPrev 作为 hover/pressed 的单一来源。

// 该控件的滚动条条带在屏幕坐标下的矩形（宽 = 恒定系统滚动条宽度）
static bool ScrollbarStripRect(HWND ctl, RECT* out)
{
    if (!ctl || !out) return false;
    RECT wr;
    if (!GetWindowRect(ctl, &wr)) return false;
    int sbw = ScrollbarStripWidth(ctl);
    if (sbw < 4) return false;
    out->left = wr.right - sbw;
    out->right = wr.right;
    out->top = wr.top;
    out->bottom = wr.bottom;
    return true;
}

// 覆盖窗上一次绘制时的主题明暗。主题切换后几何与滚动位置都没变，geoChanged 与状态比较
// 都会判"无需重绘"，覆盖窗就留着上一套主题的像素；启动首次（-1）也靠它保证一定画出来。
static int g_sbOverlayLastDark = -1;

static void UpdateScrollbarOverlays(HWND root)
{
    if (!root) root = g_hwnd;
    if (g_sbOverlayBroken || !root) return;

    bool rootUsable = IsWindowVisible(root) && !IsIconic(root);

    for (int i = 0; i < 2; ++i) {
        HWND ov = g_sbOverlay[i], ctl = g_sbOverlayTarget[i];
        if (!ov) continue;

        bool show = false;
        int x = 0, y = 0, w = 0, hh = 0;
        // 三主题统一细条：浅色也要显示覆盖窗，不再限定 g_dark。
        if (rootUsable && ctl && IsWindow(ctl) && IsWindowVisible(ctl) &&
            IsWindowEnabled(ctl) && (GetWindowLongPtrW(ctl, GWL_STYLE) & WS_VSCROLL)) {
            RECT wr, cr;
            if (GetClientRect(ctl, &cr) && GetWindowRect(ctl, &wr)) {
                int sbw = (wr.right - wr.left) - cr.right;
                // sbw 只用来判断系统滚动条此刻是否占位（内容不足时它会掉到 4）。
                // 几何宽度/锚点一律用恒定的 sw：拿 sbw 当宽度会在占位切换的过渡帧
                // 取到 4~38 之间的中间值，覆盖窗就忽粗忽细。
                int sw = ScrollbarStripWidth(ctl);
                if (sbw > 6) {
                    // 顶层 popup：直接用屏幕坐标
                    x = wr.right - sw;       // 锚点固定在窗口右缘 − 恒定条宽
                    y = wr.top + 1;          // 顶部 1px 留给描边环
                    w = sw - 1;              // 宽度恒定，右侧 1px 留给描边环
                    hh = cr.bottom - 1;      // 底部 1px 同上
                    if (w > 2 && hh > 2) show = true;
                }
            }
        }

        SbOverlayState now = {};
        now.visible = show;
        if (!show) {
            if (IsWindowVisible(ov)) ShowWindow(ov, SW_HIDE);
            g_sbOverlayPrev[i] = now;
            continue;
        }

        now.rect = { x, y, x + w, y + hh };
        RECT cur;
        GetWindowRect(ov, &cur);             // popup 的 GetWindowRect 就是屏幕坐标
        bool geoChanged = !IsWindowVisible(ov) || !EqualRect(&cur, &now.rect);

        SCROLLINFO si = { sizeof(si) };
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        if (GetScrollInfo(ctl, SB_VERT, &si)) {
            now.pos = si.nPos; now.maxv = si.nMax; now.page = (int)si.nPage;
        }
        RECT strip;
        POINT pt;
        if (ScrollbarStripRect(ctl, &strip) && GetCursorPos(&pt) && PtInRect(&strip, pt)) {
            now.hover = true;
            now.pressed = (GetKeyState(VK_LBUTTON) < 0);
        }
        if (g_forceHover) now.hover = true;   // 测试用：不移动鼠标也能验悬停态

        bool themeChanged = (g_sbOverlayLastDark != (g_dark ? 1 : 0));
        bool forceRepaint = false;

        if (geoChanged) {
            // 顶层 popup：插到 owner（主窗口）之后，保证始终压在它上面，
            // 但不会压到别的应用窗口前面（不是 TOPMOST）。
            SetWindowPos(ov, root, x, y, w, hh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            int dia = Scale(R_CTL);
            if (dia > w) dia = w;
            if (dia > hh) dia = hh;
            if (dia > 0) SetWindowRgn(ov, CreateRoundRectRgn(0, 0, w + 1, hh + 1, dia, dia), TRUE);
            forceRepaint = true;
        } else {
            SbOverlayState& prev = g_sbOverlayPrev[i];
            if (prev.pos != now.pos || prev.maxv != now.maxv || prev.page != now.page ||
                prev.hover != now.hover || prev.pressed != now.pressed)
                forceRepaint = true;
        }
        if (themeChanged) forceRepaint = true;

        if (forceRepaint) {
            InvalidateRect(ov, nullptr, FALSE);
            // 关键：只 InvalidateRect 是**异步**的——覆盖窗已经显示但首次 WM_PAINT 还没跑，
            // 这段时间用户看到的是底下带箭头的系统粗滚动条（"首次打开样式不同"的真因）。
            // 主题切换同理：几何没变时 geoChanged=false，若不强制重画就留着旧主题像素。
            // UpdateWindow 立刻派发 WM_PAINT，保证覆盖窗在被看到之前就已经画好细条。
            UpdateWindow(ov);
        }
        g_sbOverlayPrev[i] = now;
    }
    g_sbOverlayLastDark = g_dark ? 1 : 0;
}

static LRESULT CALLBACK SbOverlayProc(HWND h, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_NCHITTEST:
        // 关键：命中穿透，鼠标落到下面（同线程兄弟窗口）的系统滚动条上。
        // WS_EX_TRANSPARENT 只影响绘制顺序，不解决命中，两者都要有。
        return HTTRANSPARENT;
    case WM_ERASEBKGND:
        return 1;                       // 不自擦，避免闪烁与无谓绘制
    case WM_PRINT:
    case WM_PRINTCLIENT: {
        HDC hdc = (HDC)wParam;
        int idx = (h == g_sbOverlay[0]) ? 0 : 1;
        HWND t = g_sbOverlayTarget[idx];
        RECT orc, tr;
        if (hdc && t && GetWindowRect(h, &orc) && GetWindowRect(t, &tr)) {
            int w = orc.right - orc.left, hh = orc.bottom - orc.top;
            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, w > 0 ? w : 1, hh > 0 ? hh : 1);
            if (mem && bmp) {
                HGDIOBJ oldb = SelectObject(mem, bmp);
                RECT all = { 0, 0, w, hh };
                FillRect(mem, &all, g_brCard);
                // 与 WM_PAINT 一致：把视口原点挪到目标控件坐标系再画
                SetViewportOrgEx(mem, tr.left - orc.left, tr.top - orc.top, nullptr);
                PaintScrollbarOverride(mem, t, tr.right - tr.left, tr.bottom - tr.top);
                SetViewportOrgEx(mem, 0, 0, nullptr);
                BitBlt(hdc, 0, 0, w, hh, mem, 0, 0, SRCCOPY);
                SelectObject(mem, oldb);
            }
            if (bmp) DeleteObject(bmp);
            if (mem) DeleteDC(mem);
        }
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(h, &ps);
        int idx = (h == g_sbOverlay[0]) ? 0 : 1;
        HWND t = g_sbOverlayTarget[idx];
        RECT tr, orc;
        if (t && GetWindowRect(t, &tr) && GetWindowRect(h, &orc)) {
            // 用视口原点平移，直接复用控件坐标系下的整套滚动条绘制
            SetViewportOrgEx(hdc, tr.left - orc.left, tr.top - orc.top, nullptr);
            PaintScrollbarOverride(hdc, t, tr.right - tr.left, tr.bottom - tr.top);
            SetViewportOrgEx(hdc, 0, 0, nullptr);
        }
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wParam, lParam);
}

static void CreateScrollbarOverlays(HWND parent)
{
    if (g_sbOverlayBroken) return;
    g_sbOverlayTarget[0] = hList;
    g_sbOverlayTarget[1] = hMsg;
    for (int i = 0; i < 2; ++i) {
        // 顶层 popup：owner = 主窗口。应用内的任何重绘都盖不到它（DWM 合成在上层），
        // 这是子窗口方案失败（悬停/滚轮被系统 NC 重绘盖住）后的定稿做法。
        // 不用 WS_EX_LAYERED：layered 窗口的 PrintWindow 不可靠。
        g_sbOverlay[i] = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            L"GASScrollOverlay", L"", WS_POPUP | WS_VISIBLE,
            0, 0, 0, 0, parent, nullptr, g_hInst, nullptr);
        if (!g_sbOverlay[i]) { g_sbOverlayBroken = true; return; }   // 静默回退到逐像素补绘
    }
    UpdateScrollbarOverlays();
}

// v1.13：拆成「画进指定 HDC」的版本，WM_PAINT / WM_NCPAINT / DrawCtlBorder 只是取 DC 的调用点，
// 这样才能让 WM_PRINT 在后台把描边环与滚动条一起打印出来（不依赖真实屏幕）。
static void DrawCtlBorderTo(HDC hdc, HWND h)
{
    RECT wr;
    GetWindowRect(h, &wr);
    int w = wr.right - wr.left, ht = wr.bottom - wr.top;
    if (w <= 0 || ht <= 0 || !hdc) return;
    auto it = g_fluentCtls.find(h);
    bool focused = it != g_fluentCtls.end() && it->second.focused;
    bool hovered = it != g_fluentCtls.end() && it->second.hovered;
    // 滚动条在控件非客户区，鼠标移进去会触发 WM_MOUSELEAVE 把 hovered 清掉，
    // 描边色就在"客户区高亮 / 滚动条不高亮"之间来回翻。深色下用同一份滚动条
    // 状态补回：鼠标在滚动条上时描边保持高亮。浅色不启用，行为完全不变。
    if (g_dark && !g_sbOverlayBroken && !hovered) {
        for (int i = 0; i < 2; ++i)
            if (g_sbOverlayTarget[i] == h && g_sbOverlayPrev[i].hover) { hovered = true; break; }
    }
    COLORREF line = focused ? g_accent : (hovered ? BlendColor(g_border, g_text, 25) : g_border);

    // 描边几何：外圆角矩形（整个窗口）与内圆角矩形（客户区）之间的 1px 环带。
    // 内圆角半径减掉两倍笔宽，保证内外两段圆弧同心。
    int b = Scale(B_CTL);
    if (b < 1) b = 1;
    int rOut = Scale(R_CTL);
    int rIn = rOut - 2 * b;
    if (rIn < 0) rIn = 0;

    // 0) 深色滚动条覆盖。放在遮角/描边之前，保证描边环永远压在滚动条之上；
    //    DrawCtlBorder 会在 WM_PAINT / WM_SIZE / 每条消息派发后各调用一次，
    //    所以无论系统在什么时机用浅色重画了滚动条，这里都会把像素改回深色。
    // v1.13：覆盖窗可见时那条像素由它负责，这里不重复画（省 CPU）
    bool overlayOn = false;
    for (int i = 0; i < 2; ++i)
        if (g_sbOverlayTarget[i] == h && g_sbOverlay[i] && IsWindowVisible(g_sbOverlay[i]))
            overlayOn = true;
    if (!overlayOn) PaintScrollbarOverride(hdc, h, w, ht);

    // 1) 先用所在表面色（卡片 / 页面底）遮掉窗口矩形四角的楔形（外圆角之外的部分）
    MaskCtlCorners(hdc, w, ht, rOut, SurfaceColorForCtl(h));

    // 2) 整条环带一次填成描边色。环带的内边界就是内缩后的客户区圆弧，
    //    因此客户区四角的直角楔形也被一并盖成描边色——四边天然闭合，
    //    不会再出现“上/左/右断边、只剩底边”的残影。
    //    （EDIT 会在处理消息时绕过 WM_PAINT 直接 GetDC 重绘客户区，这一步之后
    //     仍可能被啃掉角部，故主消息循环里对命中控件再补一次描边。）
    HRGN outer = CreateRoundRectRgn(0, 0, w + 1, ht + 1, rOut, rOut);
    HRGN inner = CreateRoundRectRgn(b, b, w + 1 - b, ht + 1 - b, rIn, rIn);
    HRGN ring = CreateRectRgn(0, 0, 0, 0);
    if (outer && inner && ring && CombineRgn(ring, outer, inner, RGN_DIFF) != ERROR) {
        HBRUSH br = CreateSolidBrush(line);
        if (br) {
            FillRgn(hdc, ring, br);
            DeleteObject(br);
        }
    }
    if (ring) DeleteObject(ring);
    if (inner) DeleteObject(inner);
    if (outer) DeleteObject(outer);

    // v1.18：滚动条覆盖窗可见时，右描边环会压在细条右缘，形成一条把客户区和
    // 滚动条劈开的竖线（深色黑框 / 浅色白框）。把右侧竖线段抹成所在表面色，
    // 让它与细条融为一体；上下圆角段(0..rOut / ht-rOut..ht)保留，其余三边不动，
    // 控件边框因此不会出现缺口。
    // v1.19：抹除色必须与 PaintScrollbarOverride 的 band 底色同源（g_input）。
    // 覆盖窗右缘只到控件右缘 -1，最外 1px 归这条抹除段；填卡片色会在细条右侧
    // 留一条 1px 色差竖线，正是"细条右侧空白"的残留。
    if (overlayOn) {
        HBRUSH sb = CreateSolidBrush(g_input);
        if (sb) {
            RECT rseg = { w - b, rOut, w, ht - rOut };
            FillRect(hdc, &rseg, sb);
            DeleteObject(sb);
        }
    }
}

static void DrawCtlBorder(HWND h)
{
    RECT wr;
    GetWindowRect(h, &wr);
    if (wr.right <= wr.left || wr.bottom <= wr.top) return;
    HDC hdc = GetWindowDC(h);
    if (!hdc) return;
    DrawCtlBorderTo(hdc, h);
    ReleaseDC(h, hdc);
}

static LRESULT CALLBACK FluentCtlProc(HWND h, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto it = g_fluentCtls.find(h);
    WNDPROC old = it != g_fluentCtls.end() ? it->second.oldProc : DefWindowProcW;

    switch (msg) {
    case WM_NCCALCSIZE:
        // 带滚动条的控件（多行消息框 / 列表框）交回系统计算客户区（含滚动条）。
        // 其余控件把客户区向内缩 B_CTL：描边环从此属于非客户区，
        // 控件自身的绘制（聚焦背景、选区、光标）永远碰不到描边，杜绝“断边”。
        if (GetWindowLongPtrW(h, GWL_STYLE) & (WS_VSCROLL | WS_HSCROLL))
            break;
        {
            int b = Scale(B_CTL);
            if (b < 1) b = 1;
            if (wParam) {
                NCCALCSIZE_PARAMS* p = (NCCALCSIZE_PARAMS*)lParam;
                InflateRect(&p->rgrc[0], -b, -b);
            } else {
                InflateRect((RECT*)lParam, -b, -b);
            }
            return 0;
        }
    case WM_ERASEBKGND: {
        // 客户区已内缩（带滚动条者由系统算），这里只需铺满客户区的输入底色；
        // 描边环与四角由 DrawCtlBorder 在绘制阶段统一处理。
        HDC hdc = (HDC)wParam;
        RECT rc;
        GetClientRect(h, &rc);
        FillRect(hdc, &rc, g_brInput);
        return 1;
    }
    case WM_PAINT: {
        LRESULT r = CallWindowProcW(old, h, msg, wParam, lParam);
        DrawCtlBorder(h);
        return r;
    }
    case WM_PRINT:
    case WM_PRINTCLIENT: {
        // 后台打印：先把控件自身内容画进传入的 DC，再补描边环与深色滚动条。
        // 这样 PrintWindow 抓到的画面与真实屏幕一致，视觉验证不必把窗口摆到前台。
        LRESULT r = CallWindowProcW(old, h, msg, wParam, lParam);
        HDC hdc = (HDC)wParam;
        if (hdc) DrawCtlBorderTo(hdc, h);   // PrintWindow(...,0) 会带 flags=0，不能按位过滤
        return r;
    }
    case WM_NCPAINT: {
        // 系统刚把滚动条按浅色画完 → 立刻覆盖成深色，避免一帧浅色闪动
        LRESULT r = CallWindowProcW(old, h, msg, wParam, lParam);
        // 覆盖窗可见时那条像素由它独占；这里再画一遍是冗余，还可能从圆角缺口
        // 露出与覆盖窗不同步的颜色。与 DrawCtlBorderTo 的 overlayOn 判定保持一致。
        bool overlayOn = false;
        for (int i = 0; i < 2; ++i)
            if (g_sbOverlayTarget[i] == h && g_sbOverlay[i] && IsWindowVisible(g_sbOverlay[i]))
                overlayOn = true;
        if (!overlayOn) {
            RECT wr;
            if (GetWindowRect(h, &wr)) {
                HDC hdc = GetWindowDC(h);
                if (hdc) {
                    PaintScrollbarOverride(hdc, h, wr.right - wr.left, wr.bottom - wr.top);
                    ReleaseDC(h, hdc);
                }
            }
        }
        return r;
    }
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK: {
        // 拖滑块 / 点箭头时，系统滚动条在 DefWindowProc 内部进入**模态追踪循环**，
        // 并在其中用浅色直接重画滚动条：既不走 WM_PAINT，也不回主消息循环，
        // 于是「松手后界面停在浅色滚动条，直到下一次有消息进来」。
        // 对策：按下期间开一个 40ms 的补绘定时器（追踪循环里照样派发 WM_TIMER），
        // 松手后定时器自行注销，最后再补一次，锁死最终画面。
        if (wParam == HTVSCROLL) SetTimer(h, IDT_SBTRACK, 40, nullptr);
        LRESULT r = CallWindowProcW(old, h, msg, wParam, lParam);
        if (wParam == HTVSCROLL) DrawCtlBorder(h);
        return r;
    }
    case WM_NCLBUTTONUP: {
        LRESULT r = CallWindowProcW(old, h, msg, wParam, lParam);
        if (wParam == HTVSCROLL) {
            KillTimer(h, IDT_SBTRACK);
            DrawCtlBorder(h);
        }
        return r;
    }
    case WM_VSCROLL:
    case WM_MOUSEWHEEL: {
        // 系统在滚动时**绕过 WM_PAINT / WM_NCPAINT**，用浅色直接把滚动条画回去，
        // 而且（关键）滚轮消息是顶层窗口收到后"直接调用"控件过程转发的，
        // 主消息循环里 msg.hwnd 是主窗口 → 那条"派发后补绘"根本看不到它。
        // 所以必须在这里、在 old 过程把位置更新完之后，立刻补绘一次。
        MarkScrollbarActive();                     // 尾巴交给 30ms 看门狗
        LRESULT r = CallWindowProcW(old, h, msg, wParam, lParam);
        DrawCtlBorder(h);                          // 同一帧内盖掉浅色
        return r;
    }
    case WM_KEYDOWN:
        MarkScrollbarActive();                     // 键盘翻页同理，但等 WM_VSCROLL 补绘
        break;
    case WM_TIMER:
        if (wParam == IDT_SBTRACK) {
            DrawCtlBorder(h);                     // 拖拽期间保持深色
            if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) KillTimer(h, IDT_SBTRACK);
            return 0;
        }
        break;
    case WM_MOUSEMOVE:
        if (it != g_fluentCtls.end() && !it->second.hovered) {
            it->second.hovered = true;
            TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
            TrackMouseEvent(&t);
            DrawCtlBorder(h);
        }
        break;
    case WM_MOUSELEAVE:
        if (it != g_fluentCtls.end()) { it->second.hovered = false; DrawCtlBorder(h); }
        break;
    case WM_SETFOCUS:
        if (it != g_fluentCtls.end()) { it->second.focused = true; DrawCtlBorder(h); }
        break;
    case WM_KILLFOCUS:
        if (it != g_fluentCtls.end()) { it->second.focused = false; DrawCtlBorder(h); }
        break;
    case WM_SIZE:
        // 不再用 SetWindowRgn 裁窗口外形：region 会把圆角描边自身也裁出硬锯齿，且
        // WM_SIZE 到达时机不可靠。圆角完全交给绘制阶段（遮角 + 圆角描边）。
        if (it != g_fluentCtls.end()) {
            InvalidateRect(h, nullptr, TRUE);
            DrawCtlBorder(h);
        }
        break;
    case WM_NCDESTROY:
        if (it != g_fluentCtls.end()) {
            WNDPROC o = it->second.oldProc;
            g_fluentCtls.erase(it);
            SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)o);
            return CallWindowProcW(o, h, msg, wParam, lParam);
        }
        break;
    }
    return CallWindowProcW(old, h, msg, wParam, lParam);
}

static void MakeFluentCtl(HWND h)
{
    LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    ex &= ~WS_EX_CLIENTEDGE;
    SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
    LONG_PTR st = GetWindowLongPtrW(h, GWL_STYLE);
    st &= ~WS_BORDER;
    SetWindowLongPtrW(h, GWL_STYLE, st);

    // 清掉可能残留的窗口 region（旧实现用 region 做圆角，会把描边裁成硬锯齿）
    SetWindowRgn(h, nullptr, TRUE);

    CtlInfo ci;
    ci.hovered = false;
    ci.focused = false;
    ci.oldProc = (WNDPROC)SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)FluentCtlProc);
    g_fluentCtls[h] = ci;

    // 装上子类过程后必须强制重算一次非客户区：
    // WM_NCCALCSIZE 只在「窗口框架变化」时下发，而上面 SetWindowRgn 触发的那一次
    // 早于子类安装（走的是原窗口过程），所以客户区内缩不会自动生效。
    // 不补这一次，控件仍把整窗当客户区，聚焦重绘时会把描边环盖掉。
    SetWindowPos(h, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

// 把界面背景（页面底 + 三张卡片 + 卡片标题）画进任意 HDC。
// v1.13：抽成 HDC 版本，才能支持 WM_PRINT（后台截图，不打扰用户的屏幕）。
static void DrawBackgroundTo(HDC hdc, HWND hwnd)
{
    RECT rc;
    GetClientRect(hwnd, &rc);
    FillRect(hdc, &rc, g_brBg);

    // 三张卡片：左/右边界统一取页面边距，纵向由设计规范常量驱动
    RECT card1 = { Scale(PAD_PAGE), Scale(CARD1_Y), rc.right - Scale(PAD_PAGE), Scale(CARD1_Y + CARD1_H) };
    RECT card2 = { Scale(PAD_PAGE), Scale(CARD2_Y), rc.right - Scale(PAD_PAGE), Scale(CARD2_Y + CARD2_H) };
    RECT card3 = { Scale(PAD_PAGE), Scale(CARD3_Y), rc.right - Scale(PAD_PAGE), Scale(CARD3_Y + CARD3_H) };
    FillRoundRect(hdc, card1, Scale(8), g_card, g_border);
    FillRoundRect(hdc, card2, Scale(8), g_card, g_border);
    FillRoundRect(hdc, card3, Scale(8), g_card, g_border);

    // 卡片标题：与卡内左上角保持 20×12 的内边距
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, g_textDim);
    HFONT old = (HFONT)SelectObject(hdc, g_fontSmall);
    const int titleGap = 12;
    RECT t1 = { Scale(CONTENT_L), Scale(CARD1_Y + titleGap), rc.right - Scale(CONTENT_L), Scale(CARD1_Y + titleGap + H_LABEL) };
    DrawTextW(hdc, L"状态", -1, &t1, DT_LEFT | DT_SINGLELINE);
    RECT t2 = { Scale(CONTENT_L), Scale(CARD2_Y + titleGap), rc.right - Scale(CONTENT_L), Scale(CARD2_Y + titleGap + H_LABEL) };
    DrawTextW(hdc, L"目标游戏", -1, &t2, DT_LEFT | DT_SINGLELINE);
    RECT t3 = { Scale(CONTENT_L), Scale(CARD3_Y + titleGap), rc.right - Scale(CONTENT_L), Scale(CARD3_Y + titleGap + H_LABEL) };
    DrawTextW(hdc, L"设置（毫秒）", -1, &t3, DT_LEFT | DT_SINGLELINE);
    SelectObject(hdc, old);
}

static void PaintBackground(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    DrawBackgroundTo(hdc, hwnd);
    EndPaint(hwnd, &ps);
}

// ---------- 控件创建 ----------
static HWND MakeEdit(HWND parent, const wchar_t* text, int x, int y, int w, int h, int id, bool readOnly)
{
    x = Scale(x); y = Scale(y); w = Scale(w); h = Scale(h);  // 设计坐标 → DPI 物理像素
    DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL;
    if (readOnly) style |= ES_READONLY;
    HWND e = CreateWindowExW(0, L"EDIT", text, style,
        x, y, w, h, parent, (HMENU)(INT_PTR)id, g_hInst, nullptr);
    SendMessageW(e, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
    TagFontType(e, g_fontBody);
    MakeFluentCtl(e);
    return e;
}

static HWND MakeStatic(HWND parent, const wchar_t* text, int x, int y, int w, int h, HFONT font, bool dim)
{
    // 先用设计坐标判断所在表面（卡片内 / 窗口背景），再缩放
    bool onCard = (y >= 96 && y <= 556);
    x = Scale(x); y = Scale(y); w = Scale(w); h = Scale(h);
    HWND s = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFT,
        x, y, w, h, parent, nullptr, g_hInst, nullptr);
    SendMessageW(s, WM_SETFONT, (WPARAM)font, TRUE);
    TagFontType(s, font);
    SetPropW(s, L"dim", (HANDLE)(ULONG_PTR)(dim ? 1 : 0));
    // 标记所在表面：卡片内用白色刷，窗口背景上用灰色刷——避免字后面出现灰框
    SetPropW(s, L"surf", (HANDLE)(ULONG_PTR)(onCard ? 1 : 0));
    return s;
}

static void BuildUi(HWND hwnd)
{
    const int R = ContentRight(hwnd);            // 内容区右边界
    const int L = CONTENT_L;                     // 内容区左边界
    const int W = R - L;                         // 内容区宽
    const int colW = (W - GAP_COL) / 2;          // 两列各宽
    const int col2L = L + colW + GAP_COL;        // 右列左边界

    // ---------- 页头 ----------
    // 右上角主题分段滑块（浅色 / 深色 / 跟随系统，一个整体模块），标题 static 收窄避免重叠
    const int segW = 236, segH = 32;
    hThemeSeg = CreateWindowExW(0, L"GASThemeSeg", L"",
        WS_CHILD | WS_VISIBLE, Scale(R - segW), Scale(22), Scale(segW), Scale(segH),
        hwnd, (HMENU)(INT_PTR)IDC_THEME_SEG, g_hInst, nullptr);
    MakeStatic(hwnd, L"游影小憩", L, 22, W - segW - 16, 34, g_fontTitle, false);
    MakeStatic(hwnd, L"进程级冻结 · 失焦自动挂起 · Ctrl+Alt+U 紧急解冻",
        L, 58, W, H_LABEL, g_fontSmall, true);

    // ---------- 卡片 1：状态 ----------
    int rowY = CARD1_Y + 12 + H_LABEL + 4;       // 卡片标题之下
    hStatus = MakeStatic(hwnd, L"未捕获", L, rowY, W, 44, g_fontStatus, false);
    SetPropW(hStatus, L"status", (HANDLE)1);

    int fldY = CARD1_Y + CARD1_H - PAD_CARD - H_INPUT;   // 字段行与卡底对齐
    int lblY = fldY + (H_INPUT - H_LABEL) / 2;           // 标注与输入框垂直居中对齐
    MakeStatic(hwnd, L"进程", L, lblY, 36, H_LABEL, g_fontSmall, true);
    hProc = MakeEdit(hwnd, L"", L + 40, fldY, 200, H_INPUT, IDC_PROC, true);
    MakeStatic(hwnd, L"PID", L + 252, lblY, 30, H_LABEL, g_fontSmall, true);
    hPidEdit = MakeEdit(hwnd, L"", L + 286, fldY, 104, H_INPUT, IDC_PID, true);
    MakeStatic(hwnd, L"窗口", L + 402, lblY, 34, H_LABEL, g_fontSmall, true);
    hTitle = MakeEdit(hwnd, L"", L + 440, fldY, R - (L + 440), H_INPUT, IDC_TITLE, true);

    // ---------- 卡片 2：目标游戏 ----------
    // 行为 1：主操作（捕获 + 准星）左对齐，解除绑定右对齐
    int actY = CARD2_Y + 12 + H_LABEL + 8;
    hBtnCapture = MakeButton(hwnd, L"捕获当前窗口（3 秒后）", L, actY, 170, H_BTN_MAIN, IDC_BTN_CAPTURE, true);
    hBtnPick = MakeButton(hwnd, L"", L + 178, actY, 34, H_BTN_MAIN, IDC_BTN_PICK, false);
    hBtnUnbind = MakeButton(hwnd, L"解除绑定", R - 100, actY + 2, 100, H_BTN, IDC_BTN_UNBIND, false);

    // 行为 2：手动绑定（标注 + 输入框 + 按钮 三段式，按钮右对齐）
    int mY = actY + H_BTN_MAIN + GAP_CARD;
    int mlblY = mY + (H_INPUT - H_LABEL) / 2;
    MakeStatic(hwnd, L"手动绑定进程名", L, mlblY, 108, H_LABEL, g_fontSmall, true);
    hBtnBind = MakeButton(hwnd, L"绑定", R - 76, mY - 4, 76, H_BTN, IDC_BTN_BIND, false);
    hManual = MakeEdit(hwnd, L"", L + 116, mY, (R - 76 - GAP_CARD) - (L + 116), H_INPUT, IDC_MANUAL, false);

    // 行为 3：进程树 / 消息 两列
    int lblRowY = mY + H_INPUT + GAP_CARD + 2;
    int boxY = lblRowY + H_LABEL + 6;
    int boxH = (CARD2_Y + CARD2_H) - PAD_CARD - boxY;

    hTreeLabel = MakeStatic(hwnd, L"进程树", L, lblRowY, colW - 104, H_LABEL, g_fontSmall, true);
    hBtnRemove = MakeButton(hwnd, L"移除所选", L + colW - 100, lblRowY - 2, 100, 22, IDC_BTN_REMOVE, false);
    hList = CreateWindowExW(0, L"LISTBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_TABSTOP,
        Scale(L), Scale(boxY), Scale(colW), Scale(boxH), hwnd, (HMENU)(INT_PTR)IDC_TREE, g_hInst, nullptr);

    MakeStatic(hwnd, L"消息", col2L, lblRowY, colW, H_LABEL, g_fontSmall, true);
    hMsg = CreateWindowExW(0, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
        Scale(col2L), Scale(boxY), Scale(colW), Scale(boxH), hwnd, (HMENU)(INT_PTR)IDC_MSG, g_hInst, nullptr);

    // ---------- 卡片 3：设置 ----------
    int slblY = CARD3_Y + 12 + H_LABEL + 10;
    int sY = slblY + H_LABEL + 4;
    const int fw = 100, fgap = 12;
    MakeStatic(hwnd, L"冻结前最小化等待", L, slblY, fw, H_LABEL, g_fontSmall, true);
    hHide = MakeEdit(hwnd, L"", L, sY, fw, H_INPUT, IDC_HIDE, false);
    MakeStatic(hwnd, L"解冻后还原等待", L + fw + fgap, slblY, fw, H_LABEL, g_fontSmall, true);
    hResumeDelay = MakeEdit(hwnd, L"", L + fw + fgap, sY, fw, H_INPUT, IDC_RESUMEDELAY, false);
    MakeStatic(hwnd, L"失焦判定等待", L + (fw + fgap) * 2, slblY, fw, H_LABEL, g_fontSmall, true);
    hDebounce = MakeEdit(hwnd, L"", L + (fw + fgap) * 2, sY, fw, H_INPUT, IDC_DEBOUNCE, false);

    // 复选框组：与输入框区左对齐起点错开，两个选项等宽堆叠在右侧
    const int chkL = L + (fw + fgap) * 3;        // 左侧三个输入框之后
    const int chkW = R - chkL;
    hChkLauncher = MakeButton(hwnd, L"连同启动器 / 同父进程一起冻结",
        chkL, slblY - 2, chkW, H_CHK, IDC_LAUNCHER, false, true, IncludeLauncher());
    hChkTaskbar = MakeButton(hwnd, L"点击任务栏图标时自动恢复",
        chkL, slblY + H_CHK + 4, chkW, H_CHK, IDC_CHK_TASKBAR, false, true, TaskbarClickResume());

    // ---------- 底部操作行：三段等间距，末段右对齐贴内容区边界 ----------
    const int fW1 = 150, fW2 = 250;
    const int fX3 = L + fW1 + GAP_CARD + fW2 + GAP_CARD;
    const int fW3 = R - fX3;
    hBtnPause = MakeButton(hwnd, L"暂停监控", L, FOOTER_Y, fW1, H_BTN_MAIN + 2, IDC_BTN_PAUSE, false);
    hBtnResume = MakeButton(hwnd, L"立即恢复 / 紧急解冻", L + fW1 + GAP_CARD, FOOTER_Y, fW2, H_BTN_MAIN + 2, IDC_BTN_RESUME, true);
    hBtnExit = MakeButton(hwnd, L"退出并恢复所有进程", fX3, FOOTER_Y, fW3, H_BTN_MAIN + 2, IDC_BTN_EXIT, false);

    MakeStatic(hwnd, L"白名单：系统进程 / 本工具 / Discord / OBS 等绝不冻结 · 配置保存于 %APPDATA%\\GameAutoSuspend",
        L, FOOTER_Y + H_BTN_MAIN + 14, W, H_LABEL, g_fontSmall, true);

    // 字体与 Fluent 外观（列表/消息框在创建处未单独设置，统一在这里处理）
    for (HWND c : { hProc, hPidEdit, hTitle, hManual, hHide, hResumeDelay, hDebounce })
        SendMessageW(c, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
    SendMessageW(hList, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
    TagFontType(hList, g_fontBody);
    MakeFluentCtl(hList);
    SendMessageW(hMsg, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
    TagFontType(hMsg, g_fontBody);
    MakeFluentCtl(hMsg);
    // 覆盖子窗口：必须在 MakeFluentCtl / 布局都完成之后再建，位置依赖最终控件矩形
    StartThemeSegAnim();  // 滑块按当前模式定位（首次即到位）
    CreateScrollbarOverlays(hwnd);

    // 两个带滚动条的控件在装好子类过程之后再挂滚动条主题：
    // 放在 MakeFluentCtl 之前会被它内部的 SWP_FRAMECHANGED 把非客户区重算一次，
    // 虽不至于失效，但顺序上「先定样式、再定主题、最后强制重画」最不容易出岔子。
    ApplyScrollbarTheme(hList);
    ApplyScrollbarTheme(hMsg);

    // 填充延时输入框；g_loadingUi 抑制 EN_CHANGE 触发的自动保存，避免初始化时把其他字段写成 0
    wchar_t buf[32];
    g_loadingUi = true;
    swprintf_s(buf, 32, L"%d", HideDelay()); SetWindowTextW(hHide, buf);
    swprintf_s(buf, 32, L"%d", ResumeDelay()); SetWindowTextW(hResumeDelay, buf);
    swprintf_s(buf, 32, L"%d", Debounce()); SetWindowTextW(hDebounce, buf);
    g_loadingUi = false;
}

static bool IsLauncherChecked()
{
    auto it = g_buttons.find(hChkLauncher);
    return it != g_buttons.end() && it->second.checked;
}

static void SaveSettingsFromUi();   // 定义见下方

static bool IsTaskbarResumeChecked()
{
    auto it = g_buttons.find(hChkTaskbar);
    return it != g_buttons.end() && it->second.checked;
}

// 复选框点击：翻转自绘勾选状态并存盘
static void OnCheckboxClick(HWND box)
{
    auto it = g_buttons.find(box);
    if (it != g_buttons.end()) {
        it->second.checked = !it->second.checked;
        InvalidateRect(box, nullptr, TRUE);
    }
    SaveSettingsFromUi();
}

static bool IsValidDelay(const wchar_t* s)
{
    if (!s || !*s) return false;
    for (const wchar_t* p = s; *p; ++p)
        if (*p < L'0' || *p > L'9') return false;
    return true;
}

static void SaveSettingsFromUi()
{
    wchar_t buf[32];
    // 仅当输入框文本为纯数字时才写入，防止清空或瞬时空态把配置清零
    GetWindowTextW(hHide, buf, 32);
    if (IsValidDelay(buf)) SetInt(L"HideDelayMs", _wtoi(buf));
    GetWindowTextW(hResumeDelay, buf, 32);
    if (IsValidDelay(buf)) SetInt(L"ResumeDelayMs", _wtoi(buf));
    GetWindowTextW(hDebounce, buf, 32);
    if (IsValidDelay(buf)) SetInt(L"DebounceMs", _wtoi(buf));
    SetInt(L"IncludeLauncher", IsLauncherChecked() ? 1 : 0);
    SetInt(L"TaskbarClickResume", IsTaskbarResumeChecked() ? 1 : 0);
}

static void ShowTrayMenu()
{
    POINT p;
    GetCursorPos(&p);
    if (!g_offscreen) SetForegroundWindow(g_hwnd);   // 后台验证绝不抢用户焦点
    TrackPopupMenuEx(g_trayMenu, TPM_RIGHTBUTTON, p.x, p.y, g_hwnd, nullptr);
}

// ---------- 窗口过程 ----------
// 跨屏 / 缩放变化时的统一 DPI 应用函数（WM_DPICHANGED 与测试消息 WM_APP+101 共用）。
// 测试接口用纯 wParam 传 DPI，避免跨进程 PostMessage 传 RECT 指针。
static void ApplyDpiChange(UINT newDpi, const RECT* suggest)
{
    if (!newDpi) newDpi = 96;
    UINT oldDpi = g_dpi ? g_dpi : 96;
    g_dpi = newDpi;
    CreateFonts();                                  // 新 DPI 下重建字体（会被下发到全部控件）

    RECT rcFallback;
    if (!suggest) {                                 // 测试消息没带建议矩形 → 用当前窗口矩形
        if (!g_hwnd || !GetWindowRect(g_hwnd, &rcFallback)) return;
        suggest = &rcFallback;
    }
    int nx = g_offscreen ? -32000 : suggest->left;  // offscreen 绝不允许移回可见区
    int ny = g_offscreen ? -32000 : suggest->top;
    SetWindowPos(g_hwnd, nullptr, nx, ny,
        suggest->right - suggest->left, suggest->bottom - suggest->top,
        SWP_NOZORDER | SWP_NOACTIVATE);

    DpiScaleCtx ctx{ oldDpi, newDpi };
    EnumChildWindows(g_hwnd, ScaleChildProc, (LPARAM)&ctx);   // 子控件位置/尺寸按新 DPI 缩放
    HFONT fontSet[4] = { g_fontTitle, g_fontBody, g_fontStatus, g_fontSmall };
    EnumChildWindows(g_hwnd, UpdateFontProc, (LPARAM)fontSet); // 关键：按 fonttype 下发新字体
    InvalidateRect(g_hwnd, nullptr, TRUE);
    UpdateScrollbarOverlays();

    LoadAppIcons(newDpi);
    SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_hIconBig);
    SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_hIconSm);
    g_nid.hIcon = g_hIconSm;
    g_nid.uFlags = NIF_ICON;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    // --offscreen 硬保护：任何后续布局/居中/DPI 重排都不许把窗口移回可见区。
    // 这是防止自动化验证打扰用户的最后一道闸门，必须放在所有消息分支之前。
    if (g_offscreen && hwnd == g_hwnd && msg == WM_WINDOWPOSCHANGING) {
        WINDOWPOS* wp = (WINDOWPOS*)lParam;
        if (wp && !(wp->flags & SWP_NOMOVE)) { wp->x = -32000; wp->y = -32000; }
    }
    // Explorer 重启后托盘图标会丢失，收到 TaskbarCreated 广播后重新添加
    if (g_msgTaskbarCreated != 0 && msg == g_msgTaskbarCreated) {
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        return 0;
    }
    switch (msg) {
    case WM_CREATE:
        BuildUi(hwnd);
        g_nid.cbSize = sizeof(g_nid);
        g_nid.hWnd = hwnd;
        g_nid.uID = 1;
        g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        g_nid.uCallbackMessage = WM_APP_TRAY;
        g_nid.hIcon = g_hIconSm;
        wcscpy_s(g_nid.szTip, L"游影小憩");
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        g_trayMenu = CreatePopupMenu();
        AppendMenuW(g_trayMenu, MF_STRING, IDM_SHOW, L"显示 / 隐藏窗口");
        AppendMenuW(g_trayMenu, MF_STRING, IDM_RESUME, L"立即恢复 / 紧急解冻 (Ctrl+Alt+U)");
        AppendMenuW(g_trayMenu, MF_STRING, IDM_PAUSE, L"暂停监控");
        AppendMenuW(g_trayMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(g_trayMenu, MF_STRING, IDM_EXIT, L"退出并恢复所有进程");
        RegisterHotKey(hwnd, ID_HOTKEY, MOD_CONTROL | MOD_ALT, 'U');
        SetTimer(hwnd, IDT_POLL, 200, nullptr);
        // 滚动条看门狗：系统有些路径会绕过 WM_PAINT 直接画浅色滚动条
        SetTimer(hwnd, IDT_SBCHECK, 30, nullptr);
        // 低层鼠标钩子：用于识别"点击任务栏图标"（挂起进程收不到激活，只能靠点击事件判断）
        if (!g_noHooks)
            g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, MouseHookProc, g_hInst, 0);
        if (!g_mouseHook) Log(L"任务栏点击检测初始化失败（错误 %lu），该功能不可用。", GetLastError());
        Log(L"就绪。点「捕获当前窗口」后 3 秒切到游戏窗口即可绑定；也可按住准星拖到游戏窗口上松手直接绑定。");
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_MOUSEWHEEL:
        // 鼠标悬停在非活动控件上滚动时（Win10+ 的"滚动非活动窗口"），滚轮由系统
        // 直接转发给控件滚动，控件那条 WM_MOUSEWHEEL 分支不一定跑得到，
        // 于是系统用浅色重画的滚动条没人盖。这里在主窗口补一发排队重绘。
        MarkScrollbarActive();
        PostMessageW(hwnd, WM_APP_SBPAINT, 0, 0);
        break;

    case WM_APP_SBPAINT:
        DrawCtlBorder(hList);
        DrawCtlBorder(hMsg);
        return 0;

    case WM_APP + 100: {          // 测试用：wParam 0=浅色 / 1=深色 / 2=跟随系统，不读写注册表
        SetThemeMode((wParam == 0) ? 1 : (wParam == 1 ? 2 : 0));
        return 0;
    }

    case WM_APP + 101:            // 测试用：wParam = 新 DPI，无指针，后台可安全驱动
        ApplyDpiChange((UINT)wParam, nullptr);
        return 0;

    case WM_DPICHANGED:
        ApplyDpiChange(HIWORD(wParam), (const RECT*)lParam);
        return 0;

    case WM_PAINT:
        PaintBackground(hwnd);
        return 0;

    case WM_PRINT:
    case WM_PRINTCLIENT: {
        // 背景 + 逐个打印子窗口（控件、覆盖窗）。供 PrintWindow 后台截图使用。
        HDC hdc = (HDC)wParam;
        if (!hdc) return 0;
        DrawBackgroundTo(hdc, hwnd);
        for (HWND c = GetWindow(hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
            if (!IsWindowVisible(c)) continue;
            RECT rc;
            if (!GetWindowRect(c, &rc)) continue;
            POINT pt = { rc.left, rc.top };
            ScreenToClient(hwnd, &pt);
            int cw = rc.right - rc.left, chh = rc.bottom - rc.top;
            if (cw <= 0 || chh <= 0) continue;
            SaveDC(hdc);
            SetViewportOrgEx(hdc, pt.x, pt.y, nullptr);
            IntersectClipRect(hdc, 0, 0, cw, chh);
            // 控件内容（owner-draw 按钮会经 WM_DRAWITEM 回到父窗口画进同一 DC）
            SendMessageW(c, WM_PRINTCLIENT, (WPARAM)hdc, PRF_CLIENT);
            // Fluent 控件补描边环（静态文本没有环）
            if (g_fluentCtls.count(c)) DrawCtlBorderTo(hdc, c);
            RestoreDC(hdc, -1);
        }
        return 0;
    }

    case WM_SIZE:
        UpdateScrollbarOverlays();          // 控件尺寸变了，覆盖窗要跟着走，不能留缝
        return 0;

    // 覆盖窗是顶层 popup，位置按屏幕坐标算。窗口显示/移动/还原时必须立刻跟一次，
    // 否则要等心跳慢拍才补上——用户看到的就是"移动窗口后滚动条样式变了"。
    case WM_SHOWWINDOW:
    case WM_WINDOWPOSCHANGED:
    case WM_EXITSIZEMOVE:
        if (hwnd == g_hwnd) UpdateScrollbarOverlays();
        break;

    case WM_SETTINGCHANGE:
        if (wParam == 0 && lParam &&
            _wcsicmp((const wchar_t*)lParam, L"ImmersiveColorSet") == 0)
            RefreshTheme();
        return 0;

    case WM_THEMECHANGED:
        RefreshTheme();
        return 0;


    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC hdc = (HDC)wParam;
        HWND ctl = (HWND)lParam;
        if (ctl == hStatus) {
            SetTextColor(hdc, g_statusColor);
            SetBkMode(hdc, TRANSPARENT);
            return (LRESULT)(GetPropW(ctl, L"surf") ? g_brCard : g_brBg);
        }
        bool dim = (GetPropW(ctl, L"dim") != nullptr);
        bool onCard = (GetPropW(ctl, L"surf") != nullptr);
        SetTextColor(hdc, dim ? g_textDim : g_text);
        if (msg == WM_CTLCOLORSTATIC) {
            // 只读 EDIT（消息框/进程名/PID/窗口标题）必须用不透明底色：
            // 若用 TRANSPARENT，控件滚动或重绘时不会擦除旧行，会叠字、残影。
            wchar_t cls[16] = { 0 };
            GetClassNameW(ctl, cls, 16);
            if (_wcsicmp(cls, L"Edit") == 0) {
                SetBkMode(hdc, OPAQUE);
                SetBkColor(hdc, g_input);
                return (LRESULT)g_brInput;
            }
            SetBkMode(hdc, TRANSPARENT);
            return (LRESULT)(onCard ? g_brCard : g_brBg);
        }
        SetBkMode(hdc, OPAQUE);
        SetBkColor(hdc, g_input);
        return (LRESULT)g_brInput;
    }

    case WM_DRAWITEM: {
        DRAWITEMSTRUCT* d = (DRAWITEMSTRUCT*)lParam;
        if (d->CtlType == ODT_BUTTON) { DrawButton(d); return TRUE; }
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_BTN_CAPTURE:
            // 旧目标若仍被冻结，由 OnCaptureDone → BindTo 统一恢复（含冻结线程在途的情况）
            g_capturing = true;
            ShowWindow(hwnd, SW_HIDE);
            g_captureCount = 3;
            SetTimer(hwnd, IDT_CAPTURE, 1000, nullptr);
            g_nid.uFlags = NIF_INFO;
            wcscpy_s(g_nid.szInfo, L"3 秒后捕获当前窗口，请立即切到游戏窗口。");
            wcscpy_s(g_nid.szInfoTitle, L"GameAutoSuspend");
            g_nid.dwInfoFlags = NIIF_INFO;
            Shell_NotifyIconW(NIM_MODIFY, &g_nid);
            g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
            return 0;
        case IDC_BTN_BIND: OnManualBind(); return 0;
        case IDC_BTN_REMOVE: RemoveSelectedFromTree(); return 0;
        case IDC_BTN_UNBIND: UnbindTarget(); return 0;
        case IDC_BTN_PAUSE: ToggleMonitoring(); return 0;
        case IDC_BTN_RESUME: StartResume(true); return 0;
        case IDC_BTN_EXIT: PostMessageW(hwnd, WM_CLOSE, 0, 0); return 0;
        case IDM_SHOW:
            ShowWindow(hwnd, IsWindowVisible(hwnd) ? SW_HIDE : SW_SHOW);
            if (IsWindowVisible(hwnd)) SetForegroundWindow(hwnd);
            return 0;
        case IDM_RESUME: StartResume(true); return 0;
        case IDM_PAUSE: ToggleMonitoring(); return 0;
        case IDM_EXIT: PostMessageW(hwnd, WM_CLOSE, 0, 0); return 0;
        }
        if (HIWORD(wParam) == EN_CHANGE && !g_loadingUi) SaveSettingsFromUi();
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == IDC_LAUNCHER) {
            OnCheckboxClick(hChkLauncher);
        }
        if (HIWORD(wParam) == BN_CLICKED && LOWORD(wParam) == IDC_CHK_TASKBAR) {
            OnCheckboxClick(hChkTaskbar);
        }
        return 0;

    case WM_APP_TRAY:
        if (lParam == WM_RBUTTONUP || lParam == WM_LBUTTONDOWN) ShowTrayMenu();
        if (lParam == WM_LBUTTONDBLCLK) { ShowWindow(hwnd, SW_SHOW); SetForegroundWindow(hwnd); }
        return 0;

    case WM_HOTKEY:
        if (wParam == ID_HOTKEY) { Log(L"紧急热键 Ctrl+Alt+U 触发。"); StartResume(true); }
        return 0;

    case WM_TIMER:
        if (wParam == IDT_SBCHECK) {
            // 30ms 心跳：活跃窗口内每拍都检查，静默时每 10 拍（≈300ms）检查一次。
            // 检查本身只是 2 次 GetPixel，只有发现被覆盖才真的补绘。
            static int tick = 0;
            ++tick;
            bool active = (int)(g_sbActiveUntil - GetTickCount()) > 0;
            if (!active) {
                // 鼠标停在这两个控件上时也走快拍：悬停滚轮（非活动窗口滚动）不产生
                // 我们能看到的滚动消息，只能靠加密检查兜住。
                POINT pt;
                if (GetCursorPos(&pt))
                    active = CursorInsideCtl(hList, pt) || CursorInsideCtl(hMsg, pt);
            }
            if (active || (tick % 10) == 0) {
                if (!g_sbOverlayBroken) {
                    UpdateScrollbarOverlays();      // 跟随尺寸/显隐/位置，必要时才重画
                } else {
                    EnsureScrollbarPainted(hList);  // 降级：原来的逐像素补绘
                    EnsureScrollbarPainted(hMsg);
                }
            }
            return 0;
        }
        if (wParam == IDT_CAPTURE) {
            g_captureCount--;
            if (g_captureCount <= 0) OnCaptureDone();
            return 0;
        }
        if (wParam == IDT_POLL) {
            if (!g_captured || !g_monitoring || g_busy || g_exiting || g_capturing) return 0;

            // 【任务栏点击恢复】冻结后游戏窗口被最小化且进程已挂起，
            // 点任务栏图标时 Windows 无法把前台切过去（挂起进程不响应），
            // 所以不能只靠前台窗口判断。这里检测"点击任务栏"事件，
            // 且要求点击后前台没有切到别的应用（即没切到目标树外的普通窗口），
            // 才认定为"用户想切回游戏"，立即解冻。
            if (g_frozen && g_targetHwnd && IsWindow(g_targetHwnd) && TaskbarClickResume()) {
                if (TaskbarClickedRecently(1500)) {
                    HWND nowFg = GetForegroundWindow();
                    DWORD nowFgPid = 0;
                    if (nowFg) GetWindowThreadProcessId(nowFg, &nowFgPid);
                    bool switchedToOtherApp = nowFg && !IsTaskbarOrDesktopWindow(nowFg) &&
                        nowFgPid != g_targetPid && !IsInTree(nowFgPid) &&
                        nowFgPid != GetCurrentProcessId();
                    ConsumeTaskbarClick();
                    if (!switchedToOtherApp) {
                        Log(L"检测到点击任务栏中的程序图标，自动恢复。");
                        StartResume(true);
                        return 0;
                    }
                }
            }

            HWND fg = GetForegroundWindow();
            if (!fg) return 0;
            DWORD fgPid = 0;
            GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid == 0) return 0;
            if (fgPid == GetCurrentProcessId()) { g_awayTick = 0; return 0; }
            DWORD now = GetTickCount();
            if (IsInTree(fgPid)) {
                g_awayTick = 0;
                EnterCriticalSection(&g_cs);
                bool isFrozen = g_frozen;
                LeaveCriticalSection(&g_cs);
                if (isFrozen) StartResume(true);
            } else {
                EnterCriticalSection(&g_cs);
                bool isFrozen = g_frozen;
                LeaveCriticalSection(&g_cs);
                if (isFrozen) return 0;
                if (g_awayTick == 0) g_awayTick = now;
                if (now - g_awayTick >= (DWORD)Debounce()) StartFreeze();
            }
            return 0;
        }
        return 0;

    case WM_APP_FREEZE_BEGIN:
        SetState(L"冻结中…", RGB(196, 120, 20));
        return 0;

    case WM_APP_FREEZE_DONE:
        if (wParam > 0) {
            SetState(L"已冻结", RGB(196, 60, 52));
            Log(L"游戏已冻结：%u 个进程。", (unsigned int)wParam);
        } else {
            SetState(g_captured ? L"运行中" : L"未捕获", g_accent);
        }
        return 0;

    case WM_APP_RESUME_BEGIN:
        SetState(L"恢复中…", RGB(196, 120, 20));
        return 0;

    case WM_APP_RESUME_DONE:
        SetState(L"已恢复", RGB(30, 130, 90));
        Log(wParam ? L"已恢复并还原窗口。" : L"已恢复（未还原窗口）。");
        return 0;

    // 工作线程投递的日志：在 UI 线程串行写入消息框
    case WM_APP_LOG: {
        std::wstring* p = (std::wstring*)lParam;
        if (p) { AppendLogLine(*p); delete p; }
        return 0;
    }

    case WM_QUERYENDSESSION:
        ResumeAllImmediate();
        return TRUE;

    case WM_ENDSESSION:
        if (wParam) {
            // 先让在途的冻结线程作废并收尾（它会自行恢复刚挂起的进程），再兜底恢复全部
            g_exiting = true;
            WaitForWorkersIdle();
            ResumeAllImmediate();
        }
        return 0;

    case WM_CLOSE:
        // 【竞态修复】旧代码在冻结线程还在等待/挂起时直接退出：冻结列表此时是空的，
        // ResumeAllImmediate 无事可做，线程随后挂起游戏而程序已经不在 → 游戏永久挂起。
        g_exiting = true;
        WaitForWorkersIdle();
        ResumeAllImmediate();
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        g_exiting = true;
        ResumeAllImmediate();
        KillTimer(hwnd, IDT_POLL);
        KillTimer(hwnd, IDT_CAPTURE);
        KillTimer(hwnd, IDT_SBCHECK);
        UnregisterHotKey(hwnd, ID_HOTKEY);
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        if (g_trayMenu) DestroyMenu(g_trayMenu);
        if (g_brBg) DeleteObject(g_brBg);
        if (g_brCard) DeleteObject(g_brCard);
        if (g_brInput) DeleteObject(g_brInput);
        for (HFONT f : { g_fontTitle, g_fontBody, g_fontStatus, g_fontSmall })
            if (f) DeleteObject(f);
        if (g_hIconBig) { DestroyIcon(g_hIconBig); g_hIconBig = nullptr; }
        if (g_hIconSm)  { DestroyIcon(g_hIconSm);  g_hIconSm  = nullptr; }
        if (g_mouseHook) { UnhookWindowsHookEx(g_mouseHook); g_mouseHook = nullptr; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR lpCmdLine, int)
{
    g_hInst = hInst;
    g_uiTid = GetCurrentThreadId();   // 记录 UI 线程，供 Log 判断是否需要投递

    // 测试专用：--force-theme=dark|light（覆盖配色来源，不读写注册表、不闪用户桌面）
    if (lpCmdLine) {
        if (wcsstr(lpCmdLine, L"--force-theme=dark")) g_forceTheme = 0;
        else if (wcsstr(lpCmdLine, L"--force-theme=light")) g_forceTheme = 1;
        if (wcsstr(lpCmdLine, L"--offscreen")) g_offscreen = true;     // 自动化验证：窗口永不进可见区
        if (wcsstr(lpCmdLine, L"--no-hooks")) g_noHooks = true;        // 不装全局鼠标钩子
        if (wcsstr(lpCmdLine, L"--force-hover=scrollbar")) g_forceHover = true;
        g_themeFromCmd = (wcsstr(lpCmdLine, L"--force-theme") != nullptr);
    }

    // 【单实例保护】双开会注册两个托盘图标、各挂起一次（挂起计数叠加），
    // 先退出的实例只恢复一次，游戏仍处于挂起状态。发现已有实例时直接退出。
    HANDLE hSingleInstance = CreateMutexW(nullptr, TRUE, L"Local\\GameAutoSuspendNative.SingleInstance");
    bool alreadyRunning = !hSingleInstance || GetLastError() == ERROR_ALREADY_EXISTS;
    if (alreadyRunning) {
        if (!g_offscreen)   // 自动化验证模式绝不弹窗
            MessageBoxW(nullptr, L"游影小憩已经在运行，请勿重复打开。主窗口在任务栏右下角的托盘图标处。",
                L"GameAutoSuspend", MB_ICONINFORMATION | MB_OK);
        if (hSingleInstance) CloseHandle(hSingleInstance);
        return 2;
    }

    // 主题模式：命令行 --force-theme 优先；否则读配置 ThemeMode（0 跟随 / 1 浅色 / 2 深色）
    if (g_themeFromCmd) {
        g_themeMode = (g_forceTheme == 0) ? 2 : (g_forceTheme == 1 ? 1 : 0);
    } else {
        int m = GetInt(L"ThemeMode", 0);
        if (m < 0 || m > 2) m = 0;
        g_themeMode = m;
    }
    ApplyThemeMode();

    // 取系统 DPI（PMv2 下为主显示器 DPI），供 InitTheme / CreateFonts 使用
    HDC hdcScreen = GetDC(nullptr);
    g_dpi = (UINT)GetDeviceCaps(hdcScreen, LOGPIXELSY);
    ReleaseDC(nullptr, hdcScreen);
    if (g_dpi == 0) g_dpi = 96;

    InitializeCriticalSection(&g_cs);
    InitTheme();

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    pNtSuspend = (PFN_NT_PROCESS)GetProcAddress(ntdll, "NtSuspendProcess");
    pNtResume = (PFN_NT_PROCESS)GetProcAddress(ntdll, "NtResumeProcess");
    if (!pNtSuspend || !pNtResume) {
        MessageBoxW(nullptr, L"无法从 ntdll.dll 取得 NtSuspendProcess / NtResumeProcess，程序无法运行。",
            L"GameAutoSuspend", MB_ICONERROR);
        return 1;
    }

    WNDCLASSEXW wcSeg = {};
    wcSeg.cbSize = sizeof(wcSeg);
    wcSeg.lpfnWndProc = ThemeSegProc;
    wcSeg.hInstance = hInst;
    wcSeg.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcSeg.lpszClassName = L"GASThemeSeg";
    RegisterClassExW(&wcSeg);

    WNDCLASSEXW wcOverlay = {};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.lpfnWndProc = SbOverlayProc;
    wcOverlay.hInstance = hInst;
    wcOverlay.lpszClassName = L"GASScrollOverlay";
    RegisterClassExW(&wcOverlay);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"GameAutoSuspendNative";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    LoadAppIcons(g_dpi);                              // 按系统 DPI 加载合适尺寸图标，避免高 DPI 发糊
    wc.hIcon = g_hIconBig;                            // 标题栏/任务栏大图标
    wc.hIconSm = g_hIconSm;                           // 标题栏小图标
    if (!RegisterClassExW(&wc)) return 1;

    g_hwnd = CreateWindowExW(0, L"GameAutoSuspendNative",
        L"游影小憩 · GameAutoSuspend",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, Scale(720), Scale(752), nullptr, nullptr, hInst, nullptr);
    if (!g_hwnd) return 1;

    // --offscreen：这是自动化验证的红线。创建后立刻移到屏幕外，早于任何 ShowWindow，
    // 保证测试期间用户永远看不到被测窗口。后续所有布局/居中都必须服从这个位置。
    if (g_offscreen)
        SetWindowPos(g_hwnd, nullptr, -32000, -32000, 0, 0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);

    // 注册 Explorer 重启广播消息（TaskbarCreated），用于恢复托盘图标
    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    // 创建后校正实际窗口 DPI（可能与系统 DPI 不同，如窗口在副显示器上）
    {
        // 动态加载 GetDpiForWindow（Win10 1607+），兼容旧系统
        typedef UINT(WINAPI* PFN_GETDPIFORWINDOW)(HWND);
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        PFN_GETDPIFORWINDOW pGdfw = u32
            ? (PFN_GETDPIFORWINDOW)GetProcAddress(u32, "GetDpiForWindow") : nullptr;
        UINT wndDpi = pGdfw ? pGdfw(g_hwnd) : 0;
        if (wndDpi > 0 && wndDpi != g_dpi) {
            // 记录校正前的系统 DPI：GetWindowRect 返回的物理像素是按 oldDpi 缩放的，
            // 后续须以 oldDpi 为基数换算到 wndDpi，避免二次缩放
            UINT oldDpi = g_dpi;
            g_dpi = wndDpi;
            CreateFonts();
            // 按新 DPI 调整窗口大小（物理尺寸 × wndDpi / oldDpi）
            RECT rcW;
            GetWindowRect(g_hwnd, &rcW);
            int wW = MulDiv(rcW.right - rcW.left, (int)wndDpi, (int)oldDpi);
            int hW = MulDiv(rcW.bottom - rcW.top, (int)wndDpi, (int)oldDpi);
            SetWindowPos(g_hwnd, nullptr, 0, 0, wW, hW, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            // 重排子控件
            DpiScaleCtx ctx{ oldDpi, wndDpi };
            EnumChildWindows(g_hwnd, ScaleChildProc, (LPARAM)&ctx);
            HFONT fontSet[4] = { g_fontTitle, g_fontBody, g_fontStatus, g_fontSmall };
            EnumChildWindows(g_hwnd, UpdateFontProc, (LPARAM)fontSet);
            // 按窗口 DPI 重新加载图标（修正初始用系统 DPI 与窗口 DPI 不一致的情况）
            LoadAppIcons(wndDpi);
            SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_hIconBig);
            SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_hIconSm);
            g_nid.hIcon = g_hIconSm;
            g_nid.uFlags = NIF_ICON;
            Shell_NotifyIconW(NIM_MODIFY, &g_nid);
            g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        }
    }

    ApplyDwmAttributes();
    ShowWindow(g_hwnd, g_offscreen ? SW_SHOWNOACTIVATE : SW_SHOW);
    UpdateWindow(g_hwnd);
    // 启动补一次覆盖窗同步：CreateScrollbarOverlays 在 WM_CREATE 里跑，那时主窗口
    // 还没 ShowWindow，UpdateScrollbarOverlays 判 rootUsable=false 把覆盖窗藏了；
    // 若不在这里补，窗口可见后要等心跳慢拍才显示，启动瞬间露出的是系统粗滚动条。
    UpdateScrollbarOverlays();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        // EDIT / LISTBOX 在处理消息时会绕过 WM_PAINT 直接 GetDC 铺底色（最典型的是获得
        // 焦点后整片重绘客户区），这种绘制发生在我们的 WM_PAINT 收尾之后，会把四角的
        // 圆角描边啃掉。这里在每条消息派发结束后给命中控件补一次描边，保证描边永远是
        // 最后一道绘制，四边恒定闭合。
        // 唯独 WM_PAINT 不用补：FluentCtlProc 的 WM_PAINT 分支本身就在 CallWindowProc
        // 之后画了描边，再补一次纯属重复绘制（省掉它可把连续输入时的描边绘制次数减半）。
        if (msg.message != WM_PAINT &&
            msg.hwnd && g_fluentCtls.find(msg.hwnd) != g_fluentCtls.end())
            DrawCtlBorder(msg.hwnd);
    }
    DeleteCriticalSection(&g_cs);
    if (hSingleInstance) { ReleaseMutex(hSingleInstance); CloseHandle(hSingleInstance); }
    return 0;
}
