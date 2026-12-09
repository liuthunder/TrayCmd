#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <gdiplus.h>

#include <algorithm>
#include <string>

namespace {

constexpr wchar_t kWindowClassName[] = L"TrayCmdWindowClass";
constexpr wchar_t kWindowTitle[] = L"TrayCmd";
constexpr wchar_t kTrayTooltip[] = L"\u6258\u76D8 CMD \u547D\u4EE4\u884C";
constexpr wchar_t kOpenMenuText[] = L"\u6253\u5F00 CMD(&C)";
constexpr wchar_t kRunAsMenuText[] = L"\u4EE5\u7BA1\u7406\u5458\u8EAB\u4EFD\u6253\u5F00 CMD(&A)";
constexpr wchar_t kStartupMenuText[] = L"\u5F00\u673A\u81EA\u542F\u52A8(&S)";
constexpr wchar_t kExitMenuText[] = L"\u9000\u51FA(&X)";
constexpr wchar_t kOpenErrorMessage[] = L"\u65E0\u6CD5\u6253\u5F00 CMD\u3002";
constexpr wchar_t kStartupUpdateErrorMessage[] = L"\u65E0\u6CD5\u66F4\u65B0\u5F00\u673A\u81EA\u542F\u52A8\u8BBE\u7F6E\u3002";
constexpr wchar_t kStartupRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kStartupRunValueName[] = L"TrayCmd";
constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\TrayCmdSingleInstance";
constexpr UINT kTrayCallbackMessage = WM_APP + 1;
constexpr UINT kTrayIconId = 1;
constexpr UINT kMenuExitCommand = 2000;
constexpr UINT kMenuStartupCommand = 2001;
constexpr UINT kMenuOpenCommand = 2002;
constexpr UINT kMenuRunAsCommand = 2003;
constexpr int kDesignIconSize = 16;

UINT gTaskbarCreatedMessage = 0;
ULONG_PTR gGdiplusToken = 0;
HICON gTrayIcon = nullptr;
bool gLaunchAtStartupEnabled = false;
DWORD gLastOpenTick = 0;
HANDLE gSingleInstanceMutex = nullptr;

// 尝试占用单实例互斥体。返回 false 表示已有实例在运行，此时托盘图标已由那个实例提供。
bool AcquireSingleInstanceMutex() {
    gSingleInstanceMutex = CreateMutexW(nullptr, TRUE, kSingleInstanceMutexName);
    if (gSingleInstanceMutex == nullptr) {
        // 互斥体创建失败时不做拦截，避免程序完全无法启动。
        return true;
    }

    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // 没有拿到所有权，后面不负责释放。
        CloseHandle(gSingleInstanceMutex);
        gSingleInstanceMutex = nullptr;
        return false;
    }

    return true;
}

void ReleaseSingleInstanceMutex() {
    if (gSingleInstanceMutex == nullptr) {
        return;
    }

    ReleaseMutex(gSingleInstanceMutex);
    CloseHandle(gSingleInstanceMutex);
    gSingleInstanceMutex = nullptr;
}

std::wstring GetStartupCommandValue() {
    wchar_t executablePath[MAX_PATH]{};
    const DWORD pathLength = GetModuleFileNameW(nullptr, executablePath, static_cast<DWORD>(std::size(executablePath)));
    if (pathLength == 0 || pathLength >= std::size(executablePath)) {
        return {};
    }

    std::wstring commandValue = L"\"";
    commandValue += executablePath;
    commandValue += L"\"";
    return commandValue;
}

bool IsLaunchAtStartupEnabled() {
    wchar_t valueData[1024]{};
    DWORD valueSize = sizeof(valueData);
    const LSTATUS status = RegGetValueW(
        HKEY_CURRENT_USER,
        kStartupRunKeyPath,
        kStartupRunValueName,
        RRF_RT_REG_SZ,
        nullptr,
        valueData,
        &valueSize);

    return status == ERROR_SUCCESS && valueData[0] != L'\0';
}

bool SetLaunchAtStartupEnabled(bool enabled) {
    if (enabled) {
        const std::wstring commandValue = GetStartupCommandValue();
        if (commandValue.empty()) {
            return false;
        }

        HKEY runKey = nullptr;
        const LSTATUS createStatus = RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kStartupRunKeyPath,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &runKey,
            nullptr);
        if (createStatus != ERROR_SUCCESS) {
            return false;
        }

        const LSTATUS setStatus = RegSetValueExW(
            runKey,
            kStartupRunValueName,
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(commandValue.c_str()),
            static_cast<DWORD>((commandValue.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(runKey);
        return setStatus == ERROR_SUCCESS;
    }

    HKEY runKey = nullptr;
    const LSTATUS openStatus = RegOpenKeyExW(HKEY_CURRENT_USER, kStartupRunKeyPath, 0, KEY_SET_VALUE, &runKey);
    if (openStatus == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (openStatus != ERROR_SUCCESS) {
        return false;
    }

    const LSTATUS deleteStatus = RegDeleteValueW(runKey, kStartupRunValueName);
    RegCloseKey(runKey);
    return deleteStatus == ERROR_SUCCESS || deleteStatus == ERROR_FILE_NOT_FOUND;
}

void RefreshLaunchAtStartupState() {
    gLaunchAtStartupEnabled = IsLaunchAtStartupEnabled();
}

// 托盘图标连续收到重复的单击消息时（部分鼠标/触控板会连发），只响应第一次。
bool ShouldSuppressDuplicateOpen() {
    constexpr DWORD kDuplicateWindowMs = 300;
    const DWORD currentTick = GetTickCount();
    if (currentTick - gLastOpenTick <= kDuplicateWindowMs) {
        return true;
    }

    gLastOpenTick = currentTick;
    return false;
}

bool FileExists(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring GetEnvironmentPath(const wchar_t* variableName) {
    wchar_t buffer[MAX_PATH * 2]{};
    const DWORD length = GetEnvironmentVariableW(variableName, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) {
        return {};
    }
    return buffer;
}

// 解析 cmd.exe 路径：先看 COMSPEC，再退回系统目录；两者都不可用时让 ShellExecute 按 PATH 查找。
std::wstring ResolveCmdExecutablePath() {
    const std::wstring comspec = GetEnvironmentPath(L"COMSPEC");
    if (FileExists(comspec)) {
        return comspec;
    }

    wchar_t systemDirectory[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(systemDirectory, static_cast<UINT>(std::size(systemDirectory)));
    if (length != 0 && length < std::size(systemDirectory)) {
        const std::wstring candidate = std::wstring(systemDirectory) + L"\\cmd.exe";
        if (FileExists(candidate)) {
            return candidate;
        }
    }

    return L"cmd.exe";
}

// 打开一个新的命令行窗口。elevated 为 true 时走 runas，由 UAC 确认后拿到管理员权限。
void OpenCmd(HWND windowHandle, bool elevated) {
    const std::wstring cmdPath = ResolveCmdExecutablePath();
    // 起始目录固定为用户主目录，避免从开机自启动拉起时落在 C:\Windows\System32。
    const std::wstring workingDirectory = GetEnvironmentPath(L"USERPROFILE");

    SHELLEXECUTEINFOW executeInfo{};
    executeInfo.cbSize = sizeof(executeInfo);
    executeInfo.fMask = SEE_MASK_FLAG_NO_UI;
    executeInfo.lpVerb = elevated ? L"runas" : L"open";
    executeInfo.lpFile = cmdPath.c_str();
    executeInfo.lpParameters = nullptr;
    executeInfo.lpDirectory = workingDirectory.empty() ? nullptr : workingDirectory.c_str();
    executeInfo.nShow = SW_SHOWNORMAL;

    if (!ShellExecuteExW(&executeInfo)) {
        const DWORD error = GetLastError();
        // 用户在 UAC 弹窗里点了“否”时不算错误，不打扰用户。
        if (error != ERROR_CANCELLED) {
            MessageBoxW(windowHandle, kOpenErrorMessage, kWindowTitle, MB_OK | MB_ICONERROR);
        }
    }
}

// 用 32 位 ARGB 位图绘制托盘图标：深色圆角底板上一个白色的 ">_"，浅色/深色任务栏都能看清。
HICON CreateTrayIcon() {
    const int iconSize = std::max(GetSystemMetrics(SM_CXSMICON), kDesignIconSize);
    const Gdiplus::REAL size = static_cast<Gdiplus::REAL>(iconSize);

    Gdiplus::Bitmap bitmap(iconSize, iconSize, PixelFormat32bppARGB);
    Gdiplus::Graphics graphics(&bitmap);
    graphics.Clear(Gdiplus::Color(0, 0, 0, 0));
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);

    // 深色圆角底板，模拟命令行窗口本身。
    const Gdiplus::REAL inset = size * 0.04f;
    const Gdiplus::REAL radius = size * 0.18f;
    const Gdiplus::REAL diameter = radius * 2.0f;
    const Gdiplus::RectF plate(inset, inset, size - inset * 2.0f, size - inset * 2.0f);

    Gdiplus::GraphicsPath platePath;
    platePath.AddArc(plate.X, plate.Y, diameter, diameter, 180.0f, 90.0f);
    platePath.AddArc(plate.GetRight() - diameter, plate.Y, diameter, diameter, 270.0f, 90.0f);
    platePath.AddArc(plate.GetRight() - diameter, plate.GetBottom() - diameter, diameter, diameter, 0.0f, 90.0f);
    platePath.AddArc(plate.X, plate.GetBottom() - diameter, diameter, diameter, 90.0f, 90.0f);
    platePath.CloseFigure();

    Gdiplus::SolidBrush plateBrush(Gdiplus::Color(255, 24, 24, 24));
    graphics.FillPath(&plateBrush, &platePath);

    // 提示符转成路径后按实际墨迹边界缩放居中，铺满底板。
    Gdiplus::FontFamily fontFamily(L"Consolas");
    Gdiplus::GraphicsPath glyphPath;
    glyphPath.AddString(L">_", 2, &fontFamily, Gdiplus::FontStyleBold, size * 1.2f,
                        Gdiplus::PointF(0.0f, 0.0f), nullptr);
    Gdiplus::RectF glyphBounds;
    glyphPath.GetBounds(&glyphBounds);
    if (glyphBounds.Width > 0.0f && glyphBounds.Height > 0.0f) {
        const Gdiplus::REAL scale = size * 0.62f / glyphBounds.Width;
        const Gdiplus::REAL tx = size / 2.0f - (glyphBounds.X + glyphBounds.Width / 2.0f) * scale;
        const Gdiplus::REAL ty = size / 2.0f - (glyphBounds.Y + glyphBounds.Height / 2.0f) * scale;
        Gdiplus::Matrix transform(scale, 0.0f, 0.0f, scale, tx, ty);
        glyphPath.Transform(&transform);

        Gdiplus::SolidBrush glyphBrush(Gdiplus::Color(255, 245, 245, 245));
        graphics.FillPath(&glyphBrush, &glyphPath);
    }

    HICON iconHandle = nullptr;
    bitmap.GetHICON(&iconHandle);
    return iconHandle;
}

bool UpdateTrayIcon(HWND windowHandle, DWORD message) {
    NOTIFYICONDATAW notifyIcon{};
    notifyIcon.cbSize = sizeof(notifyIcon);
    notifyIcon.hWnd = windowHandle;
    notifyIcon.uID = kTrayIconId;
    notifyIcon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    notifyIcon.uCallbackMessage = kTrayCallbackMessage;
    notifyIcon.hIcon = gTrayIcon != nullptr
        ? gTrayIcon
        : LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
    lstrcpynW(notifyIcon.szTip, kTrayTooltip, static_cast<int>(std::size(notifyIcon.szTip)));

    return Shell_NotifyIconW(message, &notifyIcon) == TRUE;
}

void AddTrayIcon(HWND windowHandle) {
    UpdateTrayIcon(windowHandle, NIM_ADD);
}

void RemoveTrayIcon(HWND windowHandle) {
    NOTIFYICONDATAW notifyIcon{};
    notifyIcon.cbSize = sizeof(notifyIcon);
    notifyIcon.hWnd = windowHandle;
    notifyIcon.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &notifyIcon);
}

void ForceForegroundWindow(HWND windowHandle) {
    const DWORD currentThreadId = GetCurrentThreadId();
    HWND foregroundWindow = GetForegroundWindow();
    const DWORD foregroundThreadId = foregroundWindow != nullptr
        ? GetWindowThreadProcessId(foregroundWindow, nullptr)
        : 0;
    const bool attachInput = foregroundThreadId != 0 && foregroundThreadId != currentThreadId;

    if (attachInput) {
        AttachThreadInput(currentThreadId, foregroundThreadId, TRUE);
    }

    BringWindowToTop(windowHandle);
    SetForegroundWindow(windowHandle);
    SetActiveWindow(windowHandle);

    if (attachInput) {
        AttachThreadInput(currentThreadId, foregroundThreadId, FALSE);
    }
}

void ShowContextMenu(HWND windowHandle, POINT cursorPosition) {
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) {
        return;
    }

    RefreshLaunchAtStartupState();
    AppendMenuW(menu, MF_STRING, kMenuOpenCommand, kOpenMenuText);
    AppendMenuW(menu, MF_STRING, kMenuRunAsCommand, kRunAsMenuText);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(
        menu,
        MF_STRING | (gLaunchAtStartupEnabled ? MF_CHECKED : MF_UNCHECKED),
        kMenuStartupCommand,
        kStartupMenuText);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuExitCommand, kExitMenuText);
    SetMenuDefaultItem(menu, kMenuOpenCommand, FALSE);

    ForceForegroundWindow(windowHandle);
    const UINT command = TrackPopupMenu(
        menu,
        TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        cursorPosition.x,
        cursorPosition.y,
        0,
        windowHandle,
        nullptr);
    DestroyMenu(menu);
    PostMessageW(windowHandle, WM_NULL, 0, 0);

    switch (command) {
    case kMenuOpenCommand:
        OpenCmd(windowHandle, false);
        return;

    case kMenuRunAsCommand:
        OpenCmd(windowHandle, true);
        return;

    case kMenuStartupCommand: {
        const bool targetState = !gLaunchAtStartupEnabled;
        if (SetLaunchAtStartupEnabled(targetState)) {
            gLaunchAtStartupEnabled = targetState;
        } else {
            RefreshLaunchAtStartupState();
            MessageBoxW(windowHandle, kStartupUpdateErrorMessage, kWindowTitle, MB_OK | MB_ICONERROR);
        }
        return;
    }

    case kMenuExitCommand:
        DestroyWindow(windowHandle);
        return;

    default:
        return;
    }
}

LRESULT CALLBACK WindowProcedure(HWND windowHandle, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == gTaskbarCreatedMessage) {
        AddTrayIcon(windowHandle);
        return 0;
    }

    switch (message) {
    case WM_CREATE:
        RefreshLaunchAtStartupState();
        gTrayIcon = CreateTrayIcon();
        AddTrayIcon(windowHandle);
        return 0;

    case kTrayCallbackMessage: {
        const UINT trayId = static_cast<UINT>(wParam);
        if (trayId != kTrayIconId) {
            return 0;
        }

        switch (static_cast<UINT>(lParam)) {
        case WM_LBUTTONUP:
        case NIN_SELECT:
        case NIN_KEYSELECT:
            if (ShouldSuppressDuplicateOpen()) {
                return 0;
            }
            OpenCmd(windowHandle, false);
            return 0;

        case WM_RBUTTONUP:
        case WM_CONTEXTMENU: {
            POINT cursorPosition{};
            GetCursorPos(&cursorPosition);
            ShowContextMenu(windowHandle, cursorPosition);
            return 0;
        }

        default:
            return 0;
        }
    }

    case WM_DESTROY:
        RemoveTrayIcon(windowHandle);
        if (gTrayIcon != nullptr) {
            DestroyIcon(gTrayIcon);
            gTrayIcon = nullptr;
        }
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(windowHandle, message, wParam, lParam);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instanceHandle, HINSTANCE, PWSTR, int) {
    // 单实例检查放在最前面：已有实例在运行时直接退出，保证托盘里只有一个图标。
    if (!AcquireSingleInstanceMutex()) {
        return 0;
    }

    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Gdiplus::GdiplusStartupInput gdiplusStartupInput;
    GdiplusStartup(&gGdiplusToken, &gdiplusStartupInput, nullptr);
    gTaskbarCreatedMessage = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = WindowProcedure;
    windowClass.hInstance = instanceHandle;
    windowClass.lpszClassName = kWindowClassName;
    windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));

    if (RegisterClassExW(&windowClass) == 0) {
        Gdiplus::GdiplusShutdown(gGdiplusToken);
        if (SUCCEEDED(comResult)) {
            CoUninitialize();
        }
        ReleaseSingleInstanceMutex();
        return 1;
    }

    HWND windowHandle = CreateWindowExW(
        0,
        kWindowClassName,
        kWindowTitle,
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        nullptr,
        nullptr,
        instanceHandle,
        nullptr);

    if (windowHandle == nullptr) {
        Gdiplus::GdiplusShutdown(gGdiplusToken);
        if (SUCCEEDED(comResult)) {
            CoUninitialize();
        }
        ReleaseSingleInstanceMutex();
        return 1;
    }

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessage(&message);
    }

    Gdiplus::GdiplusShutdown(gGdiplusToken);
    if (SUCCEEDED(comResult)) {
        CoUninitialize();
    }
    ReleaseSingleInstanceMutex();

    return static_cast<int>(message.wParam);
}
