#include "gui.h"
#include "details.h"
#include "utils.h"
#include <commctrl.h>
#include <shellapi.h>
#include <sstream>
#include <iomanip>

#pragma comment(lib, "comctl32.lib")
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace diskcleaner {

static HMENU MakeMenuID(int id) {
    return reinterpret_cast<HMENU>(static_cast<INT_PTR>(id));
}

// 将窗口激活到前台。提权切换后新进程（SYSTEM/TrustedInstaller）的窗口
// 可能因系统前台锁留在后台，这里用 AttachThreadInput + 置顶切换做兜底。
static void BringWindowToForeground(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    if (GetForegroundWindow() == hwnd) return;

    HWND fg = GetForegroundWindow();
    DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD thisThread = GetCurrentThreadId();
    bool attached = false;
    if (fgThread && fgThread != thisThread) {
        attached = AttachThreadInput(thisThread, fgThread, TRUE) != FALSE;
    }
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    if (attached) AttachThreadInput(thisThread, fgThread, FALSE);
    if (GetForegroundWindow() == hwnd) return;

    // 兜底：短暂置顶再取消置顶，强制把窗口提到最上层。
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd);
}

// 列表列宽（96 DPI 基准），实际使用时按当前 DPI 缩放
static const int kColumnWidths[] = {180, 60, 280, 100, 80};

// 丢弃已入队但未处理的进度消息，避免取消后旧进度覆盖状态文本
static void DrainProgressMessages(HWND hwnd, UINT msgId) {
    MSG msg;
    while (PeekMessageW(&msg, hwnd, msgId, msgId, PM_REMOVE)) {}
}

// 不产生文件大小但确实执行系统操作的类别（大小可能为 0 仍允许清理）
static bool IsCommandCleanup(CleanupCategory category) {
    switch (category) {
        case CleanupCategory::HibernationFile:
        case CleanupCategory::EventLogsWEvtUtil:
        case CleanupCategory::FlushDNS:
        case CleanupCategory::CrashDumpSettings:
            return true;
        default:
            return false;
    }
}

// 智能模式设置持久化（HKCU\Software\JCleaner）
static const wchar_t kSettingsKey[] = L"Software\\JCleaner";
static const int kAgeHours[] = {24, 72, 168, 720, 0};

static DWORD LoadSettingDword(const wchar_t* name, DWORD fallback) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return fallback;
    }
    DWORD value = 0;
    DWORD size = sizeof(value);
    DWORD type = 0;
    LONG rc = RegQueryValueExW(key, name, nullptr, &type,
        reinterpret_cast<LPBYTE>(&value), &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_DWORD) return fallback;
    return value;
}

static void SaveSettingDword(const wchar_t* name, DWORD value) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0,
            KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    RegSetValueExW(key, name, 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
}

MainWindow::MainWindow() {
    scanner_ = std::make_unique<Scanner>();
    cleaner_ = std::make_unique<Cleaner>();
}

MainWindow::~MainWindow() {
    scanner_->StopScan();
    cleaner_->StopCleanup();
    if (hFont_) DeleteObject(hFont_);
    if (hFontBold_) DeleteObject(hFontBold_);
}

bool MainWindow::Create(HINSTANCE hInstance, int nCmdShow,
                        const RECT* initialRect, bool maximized) {
    hInstance_ = hInstance;

    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc = {sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = MAIN_WINDOW_CLASS;

    if (!RegisterClassExW(&wc)) return false;

    // 按系统 DPI 缩放初始窗口尺寸，避免高 DPI 下界面过小
    UINT sysDpi = GetDpiForSystem();
    if (sysDpi == 0) sysDpi = 96;

    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    // 顶部新增 Smart mode 工具条，初始尺寸相应加宽，且不低于最小跟踪尺寸
    int width = MulDiv(900, static_cast<int>(sysDpi), 96);
    int height = MulDiv(640, static_cast<int>(sysDpi), 96);

    // 提权后的新实例沿用原窗口的位置与大小
    const bool hasPlacement = initialRect &&
        initialRect->right > initialRect->left &&
        initialRect->bottom > initialRect->top;
    if (hasPlacement) {
        x = initialRect->left;
        y = initialRect->top;
        width = initialRect->right - initialRect->left;
        height = initialRect->bottom - initialRect->top;
    } else {
        // 首次打开时居中显示在鼠标所在显示器的工作区
        POINT cursor = { 0, 0 };
        GetCursorPos(&cursor);
        HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(monitor, &mi)) {
            const RECT& work = mi.rcWork;
            const int workWidth = work.right - work.left;
            const int workHeight = work.bottom - work.top;
            x = work.left + (workWidth - width) / 2;
            y = work.top + (workHeight - height) / 2;
            if (x < work.left) x = work.left;
            if (y < work.top) y = work.top;
        }
    }

    hWnd_ = CreateWindowExW(
        WS_EX_APPWINDOW,
        MAIN_WINDOW_CLASS,
        L"Disk Cleaner - Windows 11",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        x, y, width, height,
        nullptr, nullptr,
        hInstance, this
    );

    if (!hWnd_) return false;

    if (maximized) {
        ShowWindow(hWnd_, SW_SHOWMAXIMIZED);
    } else if (hasPlacement) {
        // 明确指定位置时按普通窗口显示，避免受启动参数影响
        ShowWindow(hWnd_, SW_SHOWNORMAL);
    } else {
        ShowWindow(hWnd_, nCmdShow);
    }
    UpdateWindow(hWnd_);
    BringWindowToForeground(hWnd_);
    return true;
}

int MainWindow::Run() {
    MSG msg = {};
    BOOL ret = 0;
    // GetMessage 返回 -1 表示出错；若当作继续循环会陷入忙转。
    while ((ret = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return ret < 0 ? 1 : static_cast<int>(msg.wParam);
}

LRESULT CALLBACK MainWindow::WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_CREATE) {
        auto pCreate = reinterpret_cast<CREATESTRUCTW*>(lParam);
        auto pWindow = reinterpret_cast<MainWindow*>(pCreate->lpCreateParams);
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pWindow));
        return pWindow->HandleMessage(hWnd, msg, wParam, lParam);
    }
    // WM_GETMINMAXINFO 在 WM_CREATE 之前、GWLP_USERDATA 尚未设置时到达，
    // 这里直接约束最小尺寸，保证工具条不与提权选择框重叠。
    if (msg == WM_GETMINMAXINFO) {
        UINT dpi = GetDpiForWindow(hWnd);
        if (dpi == 0) dpi = GetDpiForSystem();
        if (dpi == 0) dpi = 96;
        auto mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = MulDiv(860, static_cast<int>(dpi), 96);
        mmi->ptMinTrackSize.y = MulDiv(560, static_cast<int>(dpi), 96);
        return 0;
    }

    auto pWindow = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
    if (pWindow) {
        return pWindow->HandleMessage(hWnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

LRESULT MainWindow::HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            if (!OnCreate(hWnd)) return -1;
            return 0;
        case WM_DESTROY:
            OnDestroy();
            PostQuitMessage(0);
            return 0;
        case WM_SIZE:
            OnSize(LOWORD(lParam), HIWORD(lParam));
            return 0;
        case WM_COMMAND:
            OnCommand(LOWORD(wParam), HIWORD(wParam));
            return 0;
        case WM_NOTIFY:
            OnNotify(reinterpret_cast<NMHDR*>(lParam));
            return 0;
        case WM_DPICHANGED:
            OnDpiChanged(HIWORD(wParam), reinterpret_cast<RECT*>(lParam));
            return 0;
        case WM_GETMINMAXINFO: {
            // 保证顶部工具条（Smart mode / 阈值 / Details）与右侧提权选择框不重叠
            auto mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = Scale(860);
            mmi->ptMinTrackSize.y = Scale(560);
            return 0;
        }

        // Thread-safe UI updates from scanner/cleaner threads
        case WM_SCAN_PROGRESS: {
            // wParam = category index, lParam = unused
            int catIdx = static_cast<int>(wParam);
            int total = static_cast<int>(CleanupCategory::Count);
            std::wstring status = L"Scanning: " + Scanner::GetCategoryName(static_cast<CleanupCategory>(catIdx));
            UpdateStatusText(status);
            int progress = total > 0 ? catIdx * 100 / total : 0;
            if (progress > 100) progress = 100;
            if (progress < 0) progress = 0;
            SendMessageW(hProgressBar_, PBM_SETPOS, progress, 0);
            return 0;
        }
        case WM_SCAN_COMPLETE: {
            scanActive_ = false;
            UpdateActionButtons();
            UpdateListView();
            SendMessageW(hProgressBar_, PBM_SETPOS, 100, 0);
            int64_t totalSize = scanner_->GetTotalSize();
            std::wstring status = L"Scan complete - " + FormatBytes(totalSize) + L" recoverable";
            int busy = 0;
            for (const auto& item : scanner_->GetResults()) {
                if (item.appRunning && item.enabled) ++busy;
            }
            if (busy > 0) {
                status += L" (" + std::to_wstring(busy) + L" categories in use, will be skipped)";
            }
            UpdateStatusText(status);
            UpdateActionButtons();
            return 0;
        }
        case WM_CLEAN_PROGRESS: {
            int64_t bytesFreed = static_cast<int64_t>(wParam);
            // 使用清理开始时缓存的总量，避免每个进度消息都遍历/加锁全部扫描结果
            if (cleanTotalSize_ > 0) {
                int progress = static_cast<int>(bytesFreed * 100 / cleanTotalSize_);
                if (progress > 100) progress = 100;
                if (progress < 0) progress = 0;
                SendMessageW(hProgressBar_, PBM_SETPOS, progress, 0);
            }
            std::wstring sizeText = L"Freed: " + FormatBytes(bytesFreed);
            SetWindowTextW(hSizeText_, sizeText.c_str());
            return 0;
        }
        case WM_CLEAN_COMPLETE: {
            cleanActive_ = false;
            int64_t bytesFreed = static_cast<int64_t>(wParam);
            int64_t filesDeleted = static_cast<int64_t>(lParam);
            int64_t filesFailed = cleaner_->GetFilesFailed();
            SendMessageW(hProgressBar_, PBM_SETPOS, 100, 0);
            std::wstring status = L"Done - Freed " + FormatBytes(bytesFreed) +
                L", deleted " + std::to_wstring(filesDeleted) + L" files";
            if (filesFailed > 0) {
                status += L", skipped " + std::to_wstring(filesFailed) + L" (in use)";
            }
            const int64_t keptNewer = cleaner_->GetSkippedNewerFiles();
            if (keptNewer > 0) {
                status += L", kept " + std::to_wstring(keptNewer) + L" recent files";
            }
            const int64_t protectedFiles = cleaner_->GetSkippedProtectedFiles();
            if (protectedFiles > 0) {
                status += L", protected " + std::to_wstring(protectedFiles) + L" files";
            }
            const int skippedApps = cleaner_->GetSkippedRunningApps();
            if (skippedApps > 0) {
                status += L", " + std::to_wstring(skippedApps) + L" categories skipped (app running)";
            }
            // 修改完成，提交还原点（BEGIN 之后必须配对 END，否则还原点不会生效）。
            if (restorePointId_ != 0) {
                if (EndSystemRestorePoint(restorePointId_)) {
                    status += L" (restore point created)";
                } else {
                    status += L" (restore point NOT committed - check System Restore)";
                }
                restorePointId_ = 0;
            }
            UpdateStatusText(status);
            MessageBoxW(hWnd_, status.c_str(), L"Cleanup Complete", MB_OK | MB_ICONINFORMATION);
            // 重新扫描（复用 OnScanClick 以正确更新按钮状态）
            OnScanClick();
            return 0;
        }
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

bool MainWindow::OnCreate(HWND hWnd) {
    hWnd_ = hWnd;
    UINT dpi = GetDpiForWindow(hWnd);
    dpi_ = dpi != 0 ? static_cast<int>(dpi) : 96;
    CreateFonts();
    CreateControls();
    LoadSmartSettings();
    return true;
}

void MainWindow::OnDestroy() {
    scanner_->StopScan();
    cleaner_->StopCleanup();
}

void MainWindow::OnSize(int width, int height) {
    if (width <= 0 || height <= 0) return;  // 最小化时避免出现负尺寸
    UpdateLayout(width, height);
}

void MainWindow::OnCommand(int id, int notifyCode) {
    switch (id) {
        case IDC_SCAN_BUTTON:   OnScanClick(); break;
        case IDC_CLEAN_BUTTON:  OnCleanClick(); break;
        case IDC_SELECT_ALL:    OnSelectAllClick(); break;
        case IDC_RESTORE_BUTTON: OnRestoreClick(); break;
        case IDC_DETAILS_BUTTON: OnDetailsClick(); break;
        case IDC_SMART_CHECK:
            if (notifyCode == BN_CLICKED) ApplySmartOptions();
            break;
        case IDC_AGE_COMBO:
            if (notifyCode == CBN_SELCHANGE) ApplySmartOptions();
            break;
        case IDC_ELEVATE_COMBO:
            if (notifyCode == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(hElevateCombo_, CB_GETCURSEL, 0, 0));
                if (sel != 1 && sel != 2) {
                    // 无法降权回 Admin；若当前是 SYSTEM/TI，恢复下拉框到实际级别，
                    // 避免显示“Admin (Current)”却仍以高权限运行的误导状态。
                    std::wstring current = Elevator::GetCurrentLevel();
                    int selIdx = 0;
                    if (current == L"SYSTEM") selIdx = 1;
                    else if (current == L"TrustedInstaller") selIdx = 2;
                    SendMessageW(hElevateCombo_, CB_SETCURSEL, selIdx, 0);
                    break;
                }

                ElevateLevel level = (sel == 1) ? ElevateLevel::System
                                                : ElevateLevel::TrustedInstaller;
                bool already = (sel == 1) ? Elevator::IsRunAsSystem()
                                          : Elevator::IsRunAsTrustedInstaller();

                if (!already) {
                    EnableWindow(hElevateCombo_, FALSE);
                    UpdateStatusText(L"Requesting elevated privileges...");

                    // 记录当前窗口位置/大小与最大化状态，让提权后的新实例原地显示
                    WINDOWPLACEMENT wp = { sizeof(wp) };
                    bool maximized = false;
                    bool minimized = false;
                    RECT rc = {};
                    if (GetWindowPlacement(hWnd_, &wp)) {
                        maximized = (wp.showCmd == SW_SHOWMAXIMIZED);
                        minimized = (wp.showCmd == SW_SHOWMINIMIZED);
                    }
                    if (maximized || minimized) {
                        // 最大化时使用普通状态下的窗口矩形，避免把最大化边界当作恢复尺寸
                        rc = wp.rcNormalPosition;
                    } else if (!GetWindowRect(hWnd_, &rc)) {
                        rc = {};
                    }

                    std::wstring placement;
                    if (rc.right > rc.left && rc.bottom > rc.top) {
                        placement = L"--pos " + std::to_wstring(rc.left) + L" "
                                  + std::to_wstring(rc.top) + L" "
                                  + std::to_wstring(rc.right - rc.left) + L" "
                                  + std::to_wstring(rc.bottom - rc.top);
                        if (maximized) placement += L" --max";
                    }

                    std::wstring err;
                    if (Elevator::ElevateTo(level, &err, placement)) {
                        // 新实例已启动，退出当前进程避免出现两个窗口
                        ExitProcess(0);
                    }
                    EnableWindow(hElevateCombo_, TRUE);
                    std::wstring msg = L"Failed to elevate privileges.";
                    if (!err.empty()) msg += L"\n\n" + err;
                    MessageBoxW(hWnd_, msg.c_str(), L"Elevation Failed",
                                MB_OK | MB_ICONERROR);
                }

                // 恢复到当前实际权限级别
                std::wstring current = Elevator::GetCurrentLevel();
                int selIdx = 0;
                if (current == L"SYSTEM") selIdx = 1;
                else if (current == L"TrustedInstaller") selIdx = 2;
                SendMessageW(hElevateCombo_, CB_SETCURSEL, selIdx, 0);
                UpdateStatusText(L"Ready");
            }
            break;
    }
}

void MainWindow::OnNotify(NMHDR* pNMHDR) {
    if (pNMHDR->idFrom != IDC_LISTVIEW || pNMHDR->code != LVN_ITEMCHANGED) return;
    // 列表重建/批量勾选期间由代码主动同步，忽略控件回传的通知，避免覆盖扫描结果
    if (updatingList_) return;

    auto pNMListView = reinterpret_cast<NMLISTVIEW*>(pNMHDR);
    if ((pNMListView->uChanged & LVIF_STATE) == 0) return;
    // 只关心勾选状态变化，忽略选中/焦点变化
    if (((pNMListView->uOldState ^ pNMListView->uNewState) & LVIS_STATEIMAGEMASK) == 0) {
        return;
    }

    const int index = pNMListView->iItem;
    if (index < 0 || index >= static_cast<int>(CleanupCategory::Count)) return;

    bool checked = ListView_GetCheckState(hListView_, index) != 0;
    scanner_->SetItemEnabled(static_cast<CleanupCategory>(index), checked);
    UpdateSizeText(scanner_->GetTotalSize());
    UpdateSelectAllState();
}

void MainWindow::OnDpiChanged(int dpi, RECT* pRect) {
    dpi_ = dpi;

    // Recreate fonts for new DPI
    if (hFont_) DeleteObject(hFont_);
    if (hFontBold_) DeleteObject(hFontBold_);
    CreateFonts();

    // Apply new fonts
    if (hFont_) {
        SendMessageW(hListView_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hScanButton_, WM_SETFONT, WPARAM(hFontBold_), TRUE);
        SendMessageW(hCleanButton_, WM_SETFONT, WPARAM(hFontBold_), TRUE);
        SendMessageW(hSelectAllCheck_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hStatusText_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hSizeText_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hElevateLabel_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hElevateCombo_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hRestoreButton_, WM_SETFONT, WPARAM(hFontBold_), TRUE);
        SendMessageW(hSmartCheck_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hAgeCombo_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hDetailsButton_, WM_SETFONT, WPARAM(hFont_), TRUE);
    }

    // 列宽随 DPI 重新缩放
    for (int i = 0; i < static_cast<int>(_countof(kColumnWidths)); i++) {
        ListView_SetColumnWidth(hListView_, i, Scale(kColumnWidths[i]));
    }

    SetWindowPos(hWnd_, nullptr, pRect->left, pRect->top,
        pRect->right - pRect->left, pRect->bottom - pRect->top,
        SWP_NOZORDER | SWP_NOACTIVATE);
}

void MainWindow::CreateFonts() {
    // Create clear font for all controls
    LOGFONTW lf = {};
    lf.lfHeight = -MulDiv(12, dpi_, 72);  // 12pt at current DPI
    lf.lfWeight = FW_NORMAL;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfPitchAndFamily = VARIABLE_PITCH | FF_SWISS;
    wcscpy_s(lf.lfFaceName, L"Segoe UI Variable");  // Windows 11 best font

    hFont_ = CreateFontIndirectW(&lf);

    // 按钮字体：14pt 加粗，更醒目、更易读
    lf.lfHeight = -MulDiv(14, dpi_, 72);
    lf.lfWeight = FW_BOLD;
    hFontBold_ = CreateFontIndirectW(&lf);
}

void MainWindow::CreateControls() {
    CreateListView();
    CreateButtons();
    CreateProgressBar();
    CreateStatusBar();
    CreateElevationCombo();
    CreateSmartControls();

    // Apply font to all controls
    if (hFont_) {
        SendMessageW(hListView_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hScanButton_, WM_SETFONT, WPARAM(hFontBold_), TRUE);
        SendMessageW(hCleanButton_, WM_SETFONT, WPARAM(hFontBold_), TRUE);
        SendMessageW(hSelectAllCheck_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hStatusText_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hSizeText_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hElevateLabel_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hElevateCombo_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hRestoreButton_, WM_SETFONT, WPARAM(hFontBold_), TRUE);
        SendMessageW(hSmartCheck_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hAgeCombo_, WM_SETFONT, WPARAM(hFont_), TRUE);
        SendMessageW(hDetailsButton_, WM_SETFONT, WPARAM(hFont_), TRUE);
    }

    RECT rc;
    GetClientRect(hWnd_, &rc);
    UpdateLayout(rc.right, rc.bottom);
}

void MainWindow::CreateListView() {
    hListView_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SHOWSELALWAYS | LVS_SINGLESEL,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_LISTVIEW),
        hInstance_, nullptr
    );

    ListView_SetExtendedListViewStyle(hListView_,
        LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

    LVCOLUMNW col = {};
    col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;

    col.pszText = const_cast<LPWSTR>(L"Category");
    col.cx = Scale(kColumnWidths[0]);
    col.fmt = LVCFMT_LEFT;
    ListView_InsertColumn(hListView_, 0, &col);

    col.pszText = const_cast<LPWSTR>(L"Risk");
    col.cx = Scale(kColumnWidths[1]);
    col.fmt = LVCFMT_CENTER;
    ListView_InsertColumn(hListView_, 1, &col);

    col.pszText = const_cast<LPWSTR>(L"Description");
    col.cx = Scale(kColumnWidths[2]);
    col.fmt = LVCFMT_LEFT;
    ListView_InsertColumn(hListView_, 2, &col);

    col.pszText = const_cast<LPWSTR>(L"Size");
    col.cx = Scale(kColumnWidths[3]);
    col.fmt = LVCFMT_RIGHT;
    ListView_InsertColumn(hListView_, 3, &col);

    col.pszText = const_cast<LPWSTR>(L"Files");
    col.cx = Scale(kColumnWidths[4]);
    col.fmt = LVCFMT_RIGHT;
    ListView_InsertColumn(hListView_, 4, &col);
}

void MainWindow::CreateButtons() {
    hScanButton_ = CreateWindowExW(
        0, WC_BUTTONW, L"Scan",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_SCAN_BUTTON),
        hInstance_, nullptr
    );

    hCleanButton_ = CreateWindowExW(
        0, WC_BUTTONW, L"Clean",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_CLEAN_BUTTON),
        hInstance_, nullptr
    );
    EnableWindow(hCleanButton_, FALSE);

    hSelectAllCheck_ = CreateWindowExW(
        0, WC_BUTTONW, L"Select All",
        WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_SELECT_ALL),
        hInstance_, nullptr
    );
    SendMessageW(hSelectAllCheck_, BM_SETCHECK, BST_CHECKED, 0);

    // 系统还原按钮（一键回滚保护）
    hRestoreButton_ = CreateWindowExW(
        0, WC_BUTTONW, L"System Restore",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_RESTORE_BUTTON),
        hInstance_, nullptr
    );
}

void MainWindow::CreateProgressBar() {
    hProgressBar_ = CreateWindowExW(
        0, PROGRESS_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_PROGRESS),
        hInstance_, nullptr
    );
    SendMessageW(hProgressBar_, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    SendMessageW(hProgressBar_, PBM_SETPOS, 0, 0);
}

void MainWindow::CreateStatusBar() {
    hStatusText_ = CreateWindowExW(
        0, WC_STATICW, L"Ready - Click Scan to find junk files",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_STATUS_TEXT),
        hInstance_, nullptr
    );

    hSizeText_ = CreateWindowExW(
        0, WC_STATICW, L"",
        WS_CHILD | WS_VISIBLE | SS_RIGHT | SS_CENTERIMAGE,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_SIZE_TEXT),
        hInstance_, nullptr
    );
}

void MainWindow::CreateElevationCombo() {
    // Label
    hElevateLabel_ = CreateWindowExW(
        0, WC_STATICW, L"Elevation:",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
        0, 0, 70, 20,
        hWnd_, MakeMenuID(IDC_ELEVATE_LABEL),
        hInstance_, nullptr
    );

    // Combo box
    hElevateCombo_ = CreateWindowExW(
        0, WC_COMBOBOXW, L"",
        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | CBS_HASSTRINGS,
        0, 0, 180, 100,
        hWnd_, MakeMenuID(IDC_ELEVATE_COMBO),
        hInstance_, nullptr
    );

    // Add items
    SendMessageW(hElevateCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Admin (Current)"));
    SendMessageW(hElevateCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"SYSTEM"));
    SendMessageW(hElevateCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"TrustedInstaller"));

    // Set current level
    std::wstring level = Elevator::GetCurrentLevel();
    int selIdx = 0;
    if (level == L"SYSTEM") selIdx = 1;
    else if (level == L"TrustedInstaller") selIdx = 2;
    SendMessageW(hElevateCombo_, CB_SETCURSEL, selIdx, 0);
}

void MainWindow::CreateSmartControls() {
    hSmartCheck_ = CreateWindowExW(
        0, WC_BUTTONW, L"Smart mode",
        WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_SMART_CHECK),
        hInstance_, nullptr
    );
    SendMessageW(hSmartCheck_, BM_SETCHECK, BST_CHECKED, 0);

    hAgeCombo_ = CreateWindowExW(
        0, WC_COMBOBOXW, L"",
        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | CBS_HASSTRINGS,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_AGE_COMBO),
        hInstance_, nullptr
    );
    SendMessageW(hAgeCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"24 hours"));
    SendMessageW(hAgeCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"3 days"));
    SendMessageW(hAgeCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"7 days"));
    SendMessageW(hAgeCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"30 days"));
    SendMessageW(hAgeCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"No age limit"));
    SendMessageW(hAgeCombo_, CB_SETCURSEL, 0, 0);

    hDetailsButton_ = CreateWindowExW(
        0, WC_BUTTONW, L"Details",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
        0, 0, 0, 0,
        hWnd_, MakeMenuID(IDC_DETAILS_BUTTON),
        hInstance_, nullptr
    );
    EnableWindow(hDetailsButton_, FALSE);
}

void MainWindow::LoadSmartSettings() {
    CleanupOptions options;
    options.smartMode = LoadSettingDword(L"SmartMode", 1) != 0;
    // 该开关暂无 UI，但清理确认框与引擎行为必须一致：始终跳过运行中的应用
    options.skipRunningApps = true;
    options.ageThresholdHours = static_cast<int>(LoadSettingDword(L"AgeHours", 24));

    int ageIdx = -1;
    for (int i = 0; i < static_cast<int>(_countof(kAgeHours)); ++i) {
        if (kAgeHours[i] == options.ageThresholdHours) {
            ageIdx = i;
            break;
        }
    }
    if (ageIdx < 0) {
        // 注册表里是自定义值时回落到默认 24 小时，避免界面显示与实际行为不符
        ageIdx = 0;
        options.ageThresholdHours = kAgeHours[0];
    }

    SendMessageW(hSmartCheck_, BM_SETCHECK, options.smartMode ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(hAgeCombo_, CB_SETCURSEL, ageIdx, 0);
    EnableWindow(hAgeCombo_, options.smartMode);

    scanner_->SetOptions(options);
    cleaner_->SetOptions(options);
}

void MainWindow::SaveSmartSettings() {
    const bool smart = SendMessageW(hSmartCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const int sel = static_cast<int>(SendMessageW(hAgeCombo_, CB_GETCURSEL, 0, 0));
    const int hours = (sel >= 0 && sel < static_cast<int>(_countof(kAgeHours)))
        ? kAgeHours[sel] : 24;

    SaveSettingDword(L"SmartMode", smart ? 1 : 0);
    SaveSettingDword(L"AgeHours", static_cast<DWORD>(hours));
    SaveSettingDword(L"SkipRunningApps", 1);
}

void MainWindow::ApplySmartOptions() {
    CleanupOptions options;
    options.smartMode = SendMessageW(hSmartCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;
    options.skipRunningApps = true;
    const int sel = static_cast<int>(SendMessageW(hAgeCombo_, CB_GETCURSEL, 0, 0));
    options.ageThresholdHours = (sel >= 0 && sel < static_cast<int>(_countof(kAgeHours)))
        ? kAgeHours[sel] : 24;

    EnableWindow(hAgeCombo_, options.smartMode);
    scanner_->SetOptions(options);
    cleaner_->SetOptions(options);
    SaveSmartSettings();

    // 阈值变化会影响可清理大小，提示重新扫描
    bool hasResults = false;
    for (const auto& item : scanner_->GetResults()) {
        if (item.scanned) { hasResults = true; break; }
    }
    if (hasResults) {
        UpdateStatusText(L"Smart settings changed - click Scan to refresh sizes");
    }
}

void MainWindow::OnDetailsClick() {
    if (detailsOpen_) return;  // 双击或队列中的第二次点击不重复打开

    const int sel = ListView_GetNextItem(hListView_, -1, LVNI_SELECTED);
    if (sel < 0) {
        MessageBoxW(hWnd_, L"Select a category first, then click Details.",
                    L"Details", MB_OK | MB_ICONINFORMATION);
        return;
    }
    auto results = scanner_->GetResults();
    if (sel >= static_cast<int>(results.size())) return;
    const CleanupItem& item = results[static_cast<size_t>(sel)];
    if (!item.scanned) {
        MessageBoxW(hWnd_, L"Scan first to see what is inside this category.",
                    L"Details", MB_OK | MB_ICONINFORMATION);
        return;
    }

    detailsOpen_ = true;
    ShowCategoryDetails(hWnd_, hInstance_, item.category, item.name, dpi_);
    detailsOpen_ = false;
}

void MainWindow::UpdateLayout(int width, int height) {
    const int padding = Scale(10);
    const int buttonHeight = Scale(40);
    const int buttonWidth = Scale(140);
    const int restoreButtonWidth = Scale(180);  // System Restore 文字较长，单独加宽
    const int statusHeight = Scale(30);
    const int progressHeight = Scale(25);
    const int rowHeight = Scale(20);
    const int comboWidth = Scale(180);
    const int labelWidth = Scale(70);
    const int contentWidth = width - padding * 2 > Scale(50)
        ? width - padding * 2 : Scale(50);

    int y = padding;

    // Top row: select all + smart controls + elevation combo
    MoveWindow(hSelectAllCheck_, padding, y, Scale(100), rowHeight, TRUE);
    int x = padding + Scale(108);
    MoveWindow(hSmartCheck_, x, y, Scale(130), rowHeight, TRUE);
    x += Scale(132);
    MoveWindow(hAgeCombo_, x, y, Scale(115), Scale(200), TRUE);
    x += Scale(122);
    MoveWindow(hDetailsButton_, x, y, Scale(88), Scale(25), TRUE);
    MoveWindow(hElevateLabel_, width - padding - Scale(250), y, labelWidth, rowHeight, TRUE);
    MoveWindow(hElevateCombo_, width - padding - comboWidth, y, comboWidth, Scale(25), TRUE);
    y += Scale(30);

    // List view
    int listHeight = height - y - statusHeight - progressHeight - buttonHeight - padding * 4;
    if (listHeight < Scale(100)) listHeight = Scale(100);
    MoveWindow(hListView_, padding, y, contentWidth, listHeight, TRUE);
    y += listHeight + padding;

    // Progress bar
    MoveWindow(hProgressBar_, padding, y, contentWidth, progressHeight, TRUE);
    y += progressHeight + padding;

    // Status row
    int statusWidth = contentWidth - Scale(200);
    if (statusWidth < Scale(100)) statusWidth = Scale(100);
    MoveWindow(hStatusText_, padding, y, statusWidth, statusHeight, TRUE);
    MoveWindow(hSizeText_, width - padding - Scale(200), y, Scale(200), statusHeight, TRUE);
    y += statusHeight + padding;

    // Buttons: System Restore 在左（单独加宽），Scan/Clean 在右
    MoveWindow(hRestoreButton_, padding, y, restoreButtonWidth, buttonHeight, TRUE);
    int buttonX = width - padding - buttonWidth * 2 - padding;
    if (buttonX < padding) buttonX = padding;
    MoveWindow(hScanButton_, buttonX, y, buttonWidth, buttonHeight, TRUE);
    MoveWindow(hCleanButton_, buttonX + buttonWidth + padding, y, buttonWidth, buttonHeight, TRUE);
}

void MainWindow::UpdateListView() {
    // 重建列表期间抑制 LVN_ITEMCHANGED，避免控件回传的中间状态覆盖扫描结果
    updatingList_ = true;
    ListView_DeleteAllItems(hListView_);
    auto results = scanner_->GetResults();
    for (int i = 0; i < static_cast<int>(results.size()); i++) {
        SetListViewItem(i, results[i]);
    }
    updatingList_ = false;
    UpdateSizeText(scanner_->GetTotalSize());
    UpdateSelectAllState();
}

void MainWindow::UpdateSelectAllState() {
    // 依据实际勾选情况回填 Select All：只有全部勾选时才显示 CHECKED，
    // 否则显示 UNCHECKED，消除“Select All 已勾但列表有未勾项”的矛盾。
    const int count = ListView_GetItemCount(hListView_);
    bool allChecked = count > 0;
    for (int i = 0; i < count && allChecked; ++i) {
        if (!ListView_GetCheckState(hListView_, i)) allChecked = false;
    }
    SendMessageW(hSelectAllCheck_, BM_SETCHECK, allChecked ? BST_CHECKED : BST_UNCHECKED, 0);
}

void MainWindow::UpdateActionButtons() {
    // 以 UI 线程状态为准，避免工作线程提前清标志造成按钮状态与可点击行为脱节。
    const bool scanning = scanActive_;
    const bool cleaning = cleanActive_;

    SetWindowTextW(hScanButton_, scanning ? L"Cancel" : L"Scan");
    SetWindowTextW(hCleanButton_, cleaning ? L"Cancel" : L"Clean");

    // 扫描/清理过程中按钮变为“取消”并保持可用；两者互斥
    EnableWindow(hScanButton_, !cleaning);
    EnableWindow(hRestoreButton_, !scanning && !cleaning);
    EnableWindow(hElevateCombo_, !scanning && !cleaning);
    EnableWindow(hSmartCheck_, !scanning && !cleaning);
    if (!scanning && !cleaning) {
        const bool smart = SendMessageW(hSmartCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;
        EnableWindow(hAgeCombo_, smart);
    } else {
        EnableWindow(hAgeCombo_, FALSE);
    }

    bool hasScanned = false;
    for (const auto& item : scanner_->GetResults()) {
        if (item.scanned) { hasScanned = true; break; }
    }
    EnableWindow(hDetailsButton_, hasScanned && !scanning && !cleaning);

    bool hasItems = cleaning;  // 清理过程中保持“取消”可用
    if (!hasItems) {
        auto results = scanner_->GetResults();
        for (const auto& item : results) {
            if (!item.enabled || !item.scanned) continue;
            if (item.size > 0 || IsCommandCleanup(item.category)) {
                hasItems = true;
                break;
            }
        }
    }
    EnableWindow(hCleanButton_, hasItems && !scanning);
}

void MainWindow::UpdateStatusText(const std::wstring& text) {
    SetWindowTextW(hStatusText_, text.c_str());
}

void MainWindow::UpdateSizeText(int64_t totalSize) {
    std::wstring text = L"Recoverable: " + FormatBytes(totalSize);
    SetWindowTextW(hSizeText_, text.c_str());
}

void MainWindow::OnScanClick() {
    if (scanActive_) {
        scanner_->StopScan();
        // 进度消息与完成消息都要丢弃，避免取消后被残留的完成消息覆盖状态。
        DrainProgressMessages(hWnd_, WM_SCAN_PROGRESS);
        DrainProgressMessages(hWnd_, WM_SCAN_COMPLETE);
        scanActive_ = false;
        UpdateActionButtons();
        UpdateListView();  // 反映取消前已扫描到的部分结果
        UpdateStatusText(L"Scan cancelled");
        return;
    }
    if (cleanActive_) return;  // 清理期间不允许启动扫描

    UpdateStatusText(L"Scanning...");
    SendMessageW(hProgressBar_, PBM_SETPOS, 0, 0);

    // Set callbacks that post messages to UI thread
    scanner_->SetProgressCallback([this](CleanupCategory cat, const std::wstring&) {
        PostMessageW(hWnd_, WM_SCAN_PROGRESS, static_cast<WPARAM>(cat), 0);
    });
    scanner_->SetCompleteCallback([this](const std::vector<CleanupItem>&) {
        PostMessageW(hWnd_, WM_SCAN_COMPLETE, 0, 0);
    });

    scanActive_ = true;
    scanner_->StartScan();
    UpdateActionButtons();
}

void MainWindow::OnCleanClick() {
    if (cleanActive_) {
        cleaner_->StopCleanup();
        // 取消前可能已删除部分内容，仍需提交还原点以便回滚。
        if (restorePointId_ != 0) {
            EndSystemRestorePoint(restorePointId_);
            restorePointId_ = 0;
        }
        DrainProgressMessages(hWnd_, WM_CLEAN_PROGRESS);
        DrainProgressMessages(hWnd_, WM_CLEAN_COMPLETE);
        cleanActive_ = false;
        UpdateActionButtons();
        UpdateStatusText(L"Cleanup cancelled");
        return;
    }
    if (scanActive_) return;  // 扫描期间不允许清理

    auto results = scanner_->GetResults();
    int64_t totalSize = scanner_->GetTotalSize();
    cleanTotalSize_ = totalSize;

    // Count cleanable items (ignore empty file-based categories like Cleaner does)
    int cleanableCount = 0;
    std::wstring highRiskList;
    int highRiskCount = 0;
    for (const auto& item : results) {
        if (!item.enabled || !item.scanned) continue;
        if (item.size == 0 && !IsCommandCleanup(item.category)) continue;
        cleanableCount++;
        if (item.risk == RiskLevel::High ||
            item.category == CleanupCategory::CrashDumpSettings) {
            highRiskList += L"\n  - " + item.name;
            highRiskCount++;
        }
    }

    std::wstring msg;
    if (totalSize > 0) {
        msg = L"Clean " + FormatBytes(totalSize) + L" from " + std::to_wstring(cleanableCount) + L" categories?";
    } else {
        msg = L"Clean " + std::to_wstring(cleanableCount) + L" categories (some have 0 estimated size)?";
    }
    if (highRiskCount > 0) {
        msg += L"\n\nHigh-risk / system-setting categories selected:" + highRiskList;
    }

    const CleanupOptions options = scanner_->GetOptions();
    if (options.smartMode) {
        if (options.ageThresholdHours <= 0) {
            msg += L"\n\nSmart mode: no age limit - every cache file in the selected categories will be removed.";
        } else if (options.ageThresholdHours < 24) {
            msg += L"\n\nSmart mode: files modified within the last " +
                   std::to_wstring(options.ageThresholdHours) + L" hours will be kept.";
        } else {
            msg += L"\n\nSmart mode: files modified within the last " +
                   std::to_wstring(options.ageThresholdHours / 24) + L" day(s) will be kept.";
        }
    }
    std::wstring busyList;
    for (const auto& item : results) {
        if (item.enabled && item.scanned && item.appRunning) {
            busyList += L"\n  - " + item.name + L" (" + item.runningProcess + L")";
        }
    }
    if (!busyList.empty()) {
        msg += L"\n\nThese categories are in use and will be skipped:" + busyList;
    }
    int ret = MessageBoxW(hWnd_, msg.c_str(), L"Confirm Cleanup",
        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
    if (ret != IDYES) return;

    // 清理前自动创建系统还原点，作为故障回滚保护
    EnableWindow(hScanButton_, FALSE);
    EnableWindow(hCleanButton_, FALSE);
    EnableWindow(hRestoreButton_, FALSE);
    SetWindowTextW(hScanButton_, L"Scan");
    SetWindowTextW(hCleanButton_, L"Preparing...");
    restorePointId_ = 0;
    UpdateStatusText(L"Creating system restore point...");
    SendMessageW(hProgressBar_, PBM_SETPOS, 0, 0);
    UpdateWindow(hWnd_);  // 还原点创建可能耗时，先刷新界面

    restorePointId_ = CreateSystemRestorePoint(L"DiskCleaner before cleanup");
    if (restorePointId_ == 0) {
        int retry = MessageBoxW(hWnd_,
            L"Failed to create a system restore point (System Restore may be disabled).\n"
            L"Continue cleanup anyway?",
            L"Warning", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
        if (retry != IDYES) {
            UpdateActionButtons();
            UpdateStatusText(L"Cleanup cancelled");
            return;
        }
    }

    UpdateStatusText(L"Cleaning...");

    // Set callbacks that post messages to UI thread
    cleaner_->SetProgressCallback([this](CleanupCategory, const std::wstring&, int64_t bytesFreed) {
        PostMessageW(hWnd_, WM_CLEAN_PROGRESS, static_cast<WPARAM>(bytesFreed), 0);
    });
    cleaner_->SetCompleteCallback([this](int64_t bytesFreed, int64_t filesDeleted) {
        PostMessageW(hWnd_, WM_CLEAN_COMPLETE, static_cast<WPARAM>(bytesFreed), static_cast<LPARAM>(filesDeleted));
    });

    cleanActive_ = true;
    cleaner_->StartCleanup(results);
    UpdateActionButtons();
}

void MainWindow::OnSelectAllClick() {
    // BS_AUTOCHECKBOX 已切换控件状态，以控件实际状态为准（可能被用户单独取消过某些项）
    const bool checked = SendMessageW(hSelectAllCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;

    // 以列表实际项数为上限，避免扫描前/取消后列表项不足时改动不存在的索引。
    const int count = ListView_GetItemCount(hListView_);
    updatingList_ = true;
    for (int i = 0; i < count; i++) {
        ListView_SetCheckState(hListView_, i, checked);
        scanner_->SetItemEnabled(static_cast<CleanupCategory>(i), checked);
    }
    updatingList_ = false;
    UpdateSizeText(scanner_->GetTotalSize());
    SendMessageW(hSelectAllCheck_, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
}

void MainWindow::OnRestoreClick() {
    // 打开系统还原界面，用户可选择清理前创建的还原点回滚
    if (!OpenSystemRestore()) {
        MessageBoxW(hWnd_,
            L"Failed to open System Restore.\n"
            L"Please search for 'Create a restore point' in the Start menu.",
            L"Error", MB_OK | MB_ICONERROR);
    }
}

void MainWindow::SetListViewItem(int index, const CleanupItem& item) {
    std::wstring displayName = item.name;
    if (item.appRunning) {
        displayName += L"  [in use]";
    }

    LVITEMW lvi = {};
    lvi.mask = LVIF_TEXT | LVIF_PARAM;
    lvi.iItem = index;
    lvi.iSubItem = 0;
    lvi.pszText = const_cast<LPWSTR>(displayName.c_str());
    lvi.lParam = static_cast<LPARAM>(index);

    if (index == ListView_GetItemCount(hListView_)) {
        ListView_InsertItem(hListView_, &lvi);
    } else {
        ListView_SetItem(hListView_, &lvi);
    }

    // Risk level (column 1)
    std::wstring riskStr = Scanner::GetRiskLevelName(item.risk);
    ListView_SetItemText(hListView_, index, 1, const_cast<LPWSTR>(riskStr.c_str()));

    // Description (column 2)
    ListView_SetItemText(hListView_, index, 2, const_cast<LPWSTR>(item.description.c_str()));

    // Size (column 3)
    std::wstring sizeStr = FormatBytes(item.size);
    ListView_SetItemText(hListView_, index, 3, const_cast<LPWSTR>(sizeStr.c_str()));

    // Files (column 4)
    std::wstring countStr = std::to_wstring(item.fileCount);
    ListView_SetItemText(hListView_, index, 4, const_cast<LPWSTR>(countStr.c_str()));

    // Checkbox - default enabled based on risk
    ListView_SetCheckState(hListView_, index, item.enabled);
}

} // namespace diskcleaner