param(
    [string]$Configuration = 'Release'
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
$exePath = Join-Path $root "build\$Configuration\TrayCmd.exe"
if (-not (Test-Path $exePath)) {
    throw "Executable not found: $exePath. Build the project first."
}

Add-Type @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

public static class TrayCmdTestNative {
    [StructLayout(LayoutKind.Sequential)]
    public struct RECT {
        public int Left;
        public int Top;
        public int Right;
        public int Bottom;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct NOTIFYICONIDENTIFIER {
        public uint cbSize;
        public IntPtr hWnd;
        public uint uID;
        public Guid guidItem;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct MENUITEMINFOW {
        public uint cbSize;
        public uint fMask;
        public uint fType;
        public uint fState;
        public uint wID;
        public IntPtr hSubMenu;
        public IntPtr hbmpChecked;
        public IntPtr hbmpUnchecked;
        public IntPtr dwItemData;
        public string dwTypeData;
        public uint cch;
        public IntPtr hbmpItem;
    }

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern IntPtr FindWindow(string className, string windowTitle);

    [DllImport("user32.dll")]
    public static extern bool IsWindow(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern bool PostMessage(IntPtr hWnd, uint message, IntPtr wParam, IntPtr lParam);

    [DllImport("user32.dll")]
    public static extern IntPtr SendMessage(IntPtr hWnd, uint message, IntPtr wParam, IntPtr lParam);

    [DllImport("user32.dll")]
    public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint processId);

    [DllImport("user32.dll")]
    public static extern bool SetCursorPos(int x, int y);

    [DllImport("user32.dll")]
    public static extern int GetMenuItemCount(IntPtr hMenu);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern bool GetMenuItemInfoW(IntPtr hMenu, uint item, bool byPosition, ref MENUITEMINFOW itemInfo);

    [DllImport("user32.dll")]
    public static extern bool GetMenuItemRect(IntPtr hWnd, IntPtr hMenu, uint item, out RECT itemRect);

    [DllImport("user32.dll")]
    public static extern void mouse_event(uint flags, uint dx, uint dy, uint data, UIntPtr extraInfo);

    [DllImport("shell32.dll")]
    public static extern int Shell_NotifyIconGetRect(ref NOTIFYICONIDENTIFIER identifier, out RECT iconLocation);

    public static uint GetProcessId(IntPtr hWnd) {
        uint processId;
        GetWindowThreadProcessId(hWnd, out processId);
        return processId;
    }
}
'@

$trayCallbackMessage = 0x8001
$trayIconId = [IntPtr]1
$wmLeftButtonUp = [IntPtr]0x0202
$wmRightButtonUp = [IntPtr]0x0205
$wmClose = 0x0010
$menuExitCommand = [uint32]2000
$menuStartupCommand = [uint32]2001
$menuOpenCommand = [uint32]2002
$menuRunAsCommand = [uint32]2003

$runKeyPath = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$startupValueName = 'TrayCmd'

$script:passCount = 0
$script:failCount = 0
$script:spawnedConsoleIds = New-Object System.Collections.Generic.List[int]
$script:originalStartupValue = $null
$script:originalStartupExists = $false
$script:process = $null
$script:trayWindow = [IntPtr]::Zero

function Write-TestResult {
    param(
        [bool]$Condition,
        [string]$Message
    )

    if ($Condition) {
        $script:passCount++
        Write-Host "PASS: $Message"
    } else {
        $script:failCount++
        Write-Host "FAIL: $Message"
    }
}

function Get-TrayWindow {
    param([int]$ProcessId)

    $window = [TrayCmdTestNative]::FindWindow('TrayCmdWindowClass', 'TrayCmd')
    if ($window -eq [IntPtr]::Zero) {
        return [IntPtr]::Zero
    }

    if ([TrayCmdTestNative]::GetProcessId($window) -ne $ProcessId) {
        return [IntPtr]::Zero
    }

    return $window
}

function Wait-TrayWindow {
    param(
        [int]$ProcessId,
        [int]$TimeoutMilliseconds = 10000
    )

    $deadline = [DateTime]::UtcNow.AddMilliseconds($TimeoutMilliseconds)
    while ([DateTime]::UtcNow -lt $deadline) {
        $window = Get-TrayWindow -ProcessId $ProcessId
        if ($window -ne [IntPtr]::Zero) {
            return $window
        }
        Start-Sleep -Milliseconds 100
    }

    return [IntPtr]::Zero
}

function Test-TrayIconRegistered {
    param([IntPtr]$TrayWindow)

    $identifier = New-Object TrayCmdTestNative+NOTIFYICONIDENTIFIER
    $identifier.cbSize = [System.Runtime.InteropServices.Marshal]::SizeOf($identifier)
    $identifier.hWnd = $TrayWindow
    $identifier.uID = 1
    $identifier.guidItem = [Guid]::Empty

    $iconRect = New-Object TrayCmdTestNative+RECT
    $result = [TrayCmdTestNative]::Shell_NotifyIconGetRect([ref]$identifier, [ref]$iconRect)
    return $result -eq 0
}

function Get-StartupValue {
    $value = (Get-ItemProperty -Path $runKeyPath -Name $startupValueName -ErrorAction SilentlyContinue).$startupValueName
    if ($null -eq $value) {
        return $null
    }

    $text = [string]$value
    if ($text.Length -eq 0) {
        return $null
    }
    return $text
}

function Set-StartupValue {
    param([object]$Value)

    $text = if ($null -eq $Value) { $null } else { [string]$Value }
    if ($null -eq $text -or $text.Length -eq 0) {
        Remove-ItemProperty -Path $runKeyPath -Name $startupValueName -ErrorAction SilentlyContinue
        return
    }

    if (-not (Test-Path $runKeyPath)) {
        New-Item -Path $runKeyPath -Force | Out-Null
    }
    Set-ItemProperty -Path $runKeyPath -Name $startupValueName -Value $text -Type String
}

function Get-ConsoleProcessIds {
    return @(Get-Process -Name 'cmd' -ErrorAction SilentlyContinue | ForEach-Object { $_.Id })
}

function Wait-NewConsoleProcess {
    param(
        [int[]]$ExistingIds,
        [int]$TimeoutMilliseconds = 15000
    )

    $deadline = [DateTime]::UtcNow.AddMilliseconds($TimeoutMilliseconds)
    while ([DateTime]::UtcNow -lt $deadline) {
        $newIds = @(Get-ConsoleProcessIds | Where-Object { $ExistingIds -notcontains $_ })
        if ($newIds.Count -gt 0) {
            return $newIds
        }
        Start-Sleep -Milliseconds 200
    }

    return @()
}

function Close-StrayMenus {
    param([IntPtr]$TrayWindow)

    # 上一次点击失败时弹出菜单会留在屏幕上，先用 Esc 关掉，避免它吃掉后续的鼠标事件。
    for ($attempt = 0; $attempt -lt 3; $attempt++) {
        $menuWindow = [TrayCmdTestNative]::FindWindow('#32768', $null)
        if ($menuWindow -eq [IntPtr]::Zero) {
            return
        }

        [TrayCmdTestNative]::PostMessage($menuWindow, 0x0100, [IntPtr]0x1B, [IntPtr]::Zero) | Out-Null
        [TrayCmdTestNative]::PostMessage($TrayWindow, 0x0100, [IntPtr]0x1B, [IntPtr]::Zero) | Out-Null
        Start-Sleep -Milliseconds 200
    }
}

function Open-TrayMenu {
    param(
        [IntPtr]$TrayWindow,
        [int]$TimeoutMilliseconds = 5000
    )

    [TrayCmdTestNative]::SetCursorPos(100, 100) | Out-Null
    [TrayCmdTestNative]::PostMessage(
        $TrayWindow,
        $trayCallbackMessage,
        $trayIconId,
        $wmRightButtonUp) | Out-Null

    $trayProcessId = [TrayCmdTestNative]::GetProcessId($TrayWindow)
    $deadline = [DateTime]::UtcNow.AddMilliseconds($TimeoutMilliseconds)

    while ([DateTime]::UtcNow -lt $deadline) {
        $candidate = [TrayCmdTestNative]::FindWindow('#32768', $null)
        if ($candidate -ne [IntPtr]::Zero -and
            [TrayCmdTestNative]::GetProcessId($candidate) -eq $trayProcessId) {
            return $candidate
        }
        Start-Sleep -Milliseconds 50
    }

    return [IntPtr]::Zero
}

function Invoke-TrayMenuClickOnce {
    param(
        [IntPtr]$TrayWindow,
        [uint32]$CommandId,
        [int]$TimeoutMilliseconds = 5000
    )

    $menuWindow = Open-TrayMenu -TrayWindow $TrayWindow -TimeoutMilliseconds $TimeoutMilliseconds
    if ($menuWindow -eq [IntPtr]::Zero) {
        return $false
    }

    # 菜单有展开动画，等它稳定下来再取条目矩形，否则点击坐标可能落在菜单外。
    Start-Sleep -Milliseconds 300

    $menuHandle = [TrayCmdTestNative]::SendMessage($menuWindow, 0x01E1, [IntPtr]::Zero, [IntPtr]::Zero)
    if ($menuHandle -eq [IntPtr]::Zero) {
        return $false
    }

    $itemCount = [TrayCmdTestNative]::GetMenuItemCount($menuHandle)
    $itemIndex = -1
    for ($index = 0; $index -lt $itemCount; $index++) {
        $itemInfo = New-Object TrayCmdTestNative+MENUITEMINFOW
        $itemInfo.cbSize = [System.Runtime.InteropServices.Marshal]::SizeOf($itemInfo)
        $itemInfo.fMask = 0x00000002
        if ([TrayCmdTestNative]::GetMenuItemInfoW(
                $menuHandle,
                [uint32]$index,
                $true,
                [ref]$itemInfo) -and
            $itemInfo.wID -eq $CommandId) {
            $itemIndex = $index
            break
        }
    }

    if ($itemIndex -lt 0) {
        return $false
    }

    $itemRect = New-Object TrayCmdTestNative+RECT
    if (-not [TrayCmdTestNative]::GetMenuItemRect(
            $menuWindow,
            $menuHandle,
            [uint32]$itemIndex,
            [ref]$itemRect)) {
        return $false
    }

    $clickX = [int](($itemRect.Left + $itemRect.Right) / 2)
    $clickY = [int](($itemRect.Top + $itemRect.Bottom) / 2)
    [TrayCmdTestNative]::SetCursorPos($clickX, $clickY) | Out-Null
    Start-Sleep -Milliseconds 200
    [TrayCmdTestNative]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 80
    [TrayCmdTestNative]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero)

    $deadline = [DateTime]::UtcNow.AddSeconds(3)
    while ([DateTime]::UtcNow -lt $deadline) {
        if (-not [TrayCmdTestNative]::IsWindow($menuWindow)) {
            return $true
        }
        Start-Sleep -Milliseconds 50
    }

    return $false
}

# 菜单点击偶尔会被动画或焦点抢走，失败就重试几次；每次重试前先清掉残留菜单。
function Invoke-TrayMenuItem {
    param(
        [IntPtr]$TrayWindow,
        [uint32]$CommandId,
        [int]$TimeoutMilliseconds = 5000
    )

    for ($attempt = 1; $attempt -le 3; $attempt++) {
        Close-StrayMenus -TrayWindow $TrayWindow
        if (Invoke-TrayMenuClickOnce -TrayWindow $TrayWindow -CommandId $CommandId -TimeoutMilliseconds $TimeoutMilliseconds) {
            return $true
        }
        Start-Sleep -Milliseconds 300
    }

    return $false
}

function Test-MenuItems {
    param([IntPtr]$TrayWindow)

    Close-StrayMenus -TrayWindow $TrayWindow
    $menuWindow = Open-TrayMenu -TrayWindow $TrayWindow
    if ($menuWindow -eq [IntPtr]::Zero) {
        return $false
    }

    Start-Sleep -Milliseconds 300
    $menuHandle = [TrayCmdTestNative]::SendMessage($menuWindow, 0x01E1, [IntPtr]::Zero, [IntPtr]::Zero)
    if ($menuHandle -eq [IntPtr]::Zero) {
        return $false
    }

    # 打开 / 以管理员身份打开 / 分隔线 / 开机自启动 / 分隔线 / 退出
    $expectedCount = 6
    $itemCount = [TrayCmdTestNative]::GetMenuItemCount($menuHandle)

    $foundIds = New-Object System.Collections.Generic.List[uint32]
    for ($index = 0; $index -lt $itemCount; $index++) {
        $itemInfo = New-Object TrayCmdTestNative+MENUITEMINFOW
        $itemInfo.cbSize = [System.Runtime.InteropServices.Marshal]::SizeOf($itemInfo)
        $itemInfo.fMask = 0x00000002
        if ([TrayCmdTestNative]::GetMenuItemInfoW($menuHandle, [uint32]$index, $true, [ref]$itemInfo)) {
            $foundIds.Add($itemInfo.wID)
        }
    }

    # 用 Esc 关掉菜单，避免影响后续步骤。
    [TrayCmdTestNative]::PostMessage($menuWindow, 0x0100, [IntPtr]0x1B, [IntPtr]::Zero) | Out-Null
    Start-Sleep -Milliseconds 300
    Close-StrayMenus -TrayWindow $TrayWindow

    $allCommandsPresent = $foundIds -contains $menuOpenCommand -and
        $foundIds -contains $menuRunAsCommand -and
        $foundIds -contains $menuStartupCommand -and
        $foundIds -contains $menuExitCommand

    return ($itemCount -eq $expectedCount) -and $allCommandsPresent
}

try {
    $script:originalStartupValue = Get-StartupValue
    $script:originalStartupExists = $null -ne $script:originalStartupValue

    $script:process = Start-Process -FilePath $exePath -PassThru
    $script:trayWindow = Wait-TrayWindow -ProcessId $script:process.Id

    Write-TestResult ($script:trayWindow -ne [IntPtr]::Zero) 'tray window created'
    if ($script:trayWindow -eq [IntPtr]::Zero) {
        throw 'Tray window was not created.'
    }
    Write-TestResult (Test-TrayIconRegistered -TrayWindow $script:trayWindow) 'tray icon registered'

    # 单实例：再启动一个进程应立刻自行退出，进程数保持为 1。
    Start-Process -FilePath $exePath | Out-Null
    $singleInstanceKept = $false
    $deadline = [DateTime]::UtcNow.AddSeconds(5)
    while ([DateTime]::UtcNow -lt $deadline) {
        $instances = @(Get-Process -Name 'TrayCmd' -ErrorAction SilentlyContinue)
        if ($instances.Count -eq 1) {
            $singleInstanceKept = $true
            break
        }
        Start-Sleep -Milliseconds 100
    }
    Start-Sleep -Milliseconds 500
    $finalInstances = @(Get-Process -Name 'TrayCmd' -ErrorAction SilentlyContinue)
    $stillAlive = $null -ne (Get-Process -Id $script:process.Id -ErrorAction SilentlyContinue)
    Write-TestResult `
        ($singleInstanceKept -and $finalInstances.Count -eq 1 -and $stillAlive) `
        'second launch exits and keeps a single tray icon'

    # 左键单击托盘图标：应新开一个 cmd 窗口（表现为新的 cmd.exe 进程）。
    $existingConsoleIds = Get-ConsoleProcessIds
    [TrayCmdTestNative]::SendMessage(
        $script:trayWindow,
        $trayCallbackMessage,
        $trayIconId,
        $wmLeftButtonUp) | Out-Null

    $newConsoleIds = Wait-NewConsoleProcess -ExistingIds $existingConsoleIds
    foreach ($id in $newConsoleIds) {
        $script:spawnedConsoleIds.Add($id)
    }
    Write-TestResult ($newConsoleIds.Count -gt 0) 'left click opens a new cmd window'

    Start-Sleep -Milliseconds 500
    Write-TestResult (Test-MenuItems -TrayWindow $script:trayWindow) 'tray menu contains open / run-as / startup / exit'

    $toggleOnSucceeded = Invoke-TrayMenuItem -TrayWindow $script:trayWindow -CommandId $menuStartupCommand
    $expectedEnabled = -not $script:originalStartupExists
    $expectedCommand = '"' + $exePath + '"'
    $startupValue = Get-StartupValue
    $startupStateMatches = if ($expectedEnabled) {
        $null -ne $startupValue -and $startupValue -ieq $expectedCommand
    } else {
        $null -eq $startupValue
    }
    Write-TestResult ($toggleOnSucceeded -and $startupStateMatches) 'startup menu toggles the Run registry value'

    $toggleBackSucceeded = Invoke-TrayMenuItem -TrayWindow $script:trayWindow -CommandId $menuStartupCommand
    $restoredValue = Get-StartupValue
    $restoredStateMatches = if ($script:originalStartupExists) {
        $null -ne $restoredValue
    } else {
        $null -eq $restoredValue
    }
    Write-TestResult ($toggleBackSucceeded -and $restoredStateMatches) 'startup menu toggles back to the original state'

    $exitSucceeded = Invoke-TrayMenuItem -TrayWindow $script:trayWindow -CommandId $menuExitCommand
    $processExited = $false
    $deadline = [DateTime]::UtcNow.AddSeconds(5)
    while ([DateTime]::UtcNow -lt $deadline) {
        if ($null -eq (Get-Process -Id $script:process.Id -ErrorAction SilentlyContinue)) {
            $processExited = $true
            break
        }
        Start-Sleep -Milliseconds 100
    }
    Write-TestResult ($exitSucceeded -and $processExited) 'exit menu closes the program'
} finally {
    # 只清理测试自己拉起的 cmd 进程，用户自己的命令行窗口不动。
    foreach ($id in $script:spawnedConsoleIds) {
        $console = Get-Process -Id $id -ErrorAction SilentlyContinue
        if ($null -ne $console) {
            Stop-Process -Id $id -Force -ErrorAction SilentlyContinue
        }
    }

    if ($null -ne $script:process -and
        $null -ne (Get-Process -Id $script:process.Id -ErrorAction SilentlyContinue)) {
        if ($script:trayWindow -ne [IntPtr]::Zero) {
            [TrayCmdTestNative]::PostMessage(
                $script:trayWindow,
                $wmClose,
                [IntPtr]::Zero,
                [IntPtr]::Zero) | Out-Null
            Start-Sleep -Milliseconds 500
        }

        if ($null -ne (Get-Process -Id $script:process.Id -ErrorAction SilentlyContinue)) {
            Stop-Process -Id $script:process.Id -Force
        }
    }

    Set-StartupValue -Value $script:originalStartupValue
}

Write-Host ''
Write-Host "Passed: $script:passCount, Failed: $script:failCount"

if ($script:failCount -gt 0) {
    exit 1
}
exit 0
