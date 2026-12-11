# TrayCmd（托盘 CMD）

TrayCmd 是一个 Windows 托盘小工具。程序启动后只显示一个托盘图标，点击图标就打开一个 cmd.exe 命令行窗口。

## 演示

![使用演示](media/demo.gif)

## 功能

- 单击托盘图标：新打开一个 cmd.exe 窗口，起始目录是用户主目录。
- 右键单击托盘图标：弹出菜单。
  - 打开 CMD
  - 以管理员身份打开 CMD
  - 开机自启动（勾选/取消）
  - 退出

## 单实例

程序只允许运行一个实例，托盘里始终只有一个图标。重复双击 exe 时，后启动的进程会立刻自行退出，不影响已经运行的那个。

注意：单实例限制只针对程序自身，不影响打开命令行——单击托盘图标每次都会新开一个 cmd 窗口。

## 图标

深色圆角底板上一个白色的 `>_` 提示符，浅色任务栏和深色任务栏都能看清。

## 运行方式

如果你已经有编译好的 exe：

1. 运行 `dist\TrayCmd.exe`（或 `build\Release\TrayCmd.exe`）。
2. 程序会常驻系统托盘，不显示主窗口。
3. 左键单击托盘图标打开 CMD；右键单击显示菜单。
4. 退出请使用右键菜单中的“退出”。

## 自行编译

需要 Visual Studio 2026（含 C++ 桌面开发工作负载）和 CMake：

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
.\build\Release\TrayCmd.exe
```

> 如果编译时报 `MSB6001` 并提示 `HTTPS_PROXY` 关键字重复，是因为环境里同时存在 `HTTPS_PROXY` 和 `https_proxy` 两个变量。先清掉小写版本再编译即可：
>
> ```powershell
> Remove-Item Env:https_proxy, Env:http_proxy, Env:all_proxy, Env:no_proxy -ErrorAction SilentlyContinue
> ```

也可以使用 VS 自带的 CMake：

```powershell
& "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" -S . -B build -G "Visual Studio 18 2026" -A x64
& "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" --build build --config Release
```

构建完成后，CMake 会自动把 exe 复制到 `dist\TrayCmd.exe`。

## 发布

```powershell
powershell -ExecutionPolicy Bypass -File .\发布.ps1              # 构建并发布
powershell -ExecutionPolicy Bypass -File .\发布.ps1 -SkipBuild   # 只发布现有 dist 里的 exe
```

发布会把 `dist\TrayCmd.exe` 复制到 `D:\syn\tools\TrayCmd\dist\`。

## 回归测试

```powershell
powershell -ExecutionPolicy Bypass -File .\test\automation_regression.ps1
```

测试会自动验证托盘图标注册、单实例、左键打开 cmd 窗口、右键菜单条目、开机自启动切换和退出，结束后清理测试用的 cmd 进程并恢复注册表。

## 开机自启动

勾选右键菜单中的“开机自启动”后，程序会写入当前用户的注册表启动项：

```text
HKEY_CURRENT_USER\Software\Microsoft\Windows\CurrentVersion\Run
值名称：TrayCmd
```

取消勾选会删除该启动项。不需要管理员权限。

## 开发文档

实现细节和测试方式见 [docs/设计文档.md](docs/设计文档.md)。
