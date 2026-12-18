# EverythingExplorerSearch

> **English** | [中文](#中文说明)

Replace the slow built-in Windows 10 File Explorer search with **Everything 1.4** instant search — rendered **100% natively** inside Explorer's own `DefView` (Details view, icons, sorting, double-click, context menus, multi-folder selection, Ribbon, and search box dropdown history).

## Features

- **Instant Search-As-You-Type**: Live-monitors Explorer's search box (`SearchEditBoxWrapperClass` via UI Automation) and refreshes results in place via `IShellView::Refresh()` — no view flicker, no focus loss, no IME interruption, no back-history spam.
- **Native Windows 10 Explorer Rendering**: Implemented as a COM Shell Namespace Extension (`IShellFolder2` + `IPersistFolder2` + `SHCreateShellFolderView`), defaulting to **Details view** with Name, Folder, Date Modified, Size, and Type columns.
- **Directory-Scoped & Safe Queries**: Automatically scopes searches to the current folder (supports Everything operators like `size:>10mb`, `dm:>2025`, and `|` OR queries without escaping the folder scope). Falls back to native Windows Search when Everything is not running or when advanced AQS filters / multi-directory Libraries are used.
- **Native Close-Search Behavior**: Clicking the Ribbon **Close Search** button or clearing the search box returns directly to the original folder.
- **Zero External Runtime Dependencies**: Zero-dependency Everything 1.4 IPC (`WM_COPYDATA`) with statically linked CRT (`/MT`) and MSVC security hardening (`/W4 /GS /guard:cf /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA`).

## Requirements

- **Windows 10 x64** (verified on Windows 10 22H2 Build 19045 x64)
- **[Everything 1.4](https://www.voidtools.com/)** running in the background (system tray)

## Installation & Usage (Two Modes)

Download the latest release archive from **[Releases](../../releases)** and extract it (or build from source using `build.bat`).

### Method 1: Native Explorer Auto-Load (Recommended — Zero Background Process)

Windows Explorer natively loads `EverythingExplorerSearch.dll` into every `explorer.exe` process (including on boot, after restarting Explorer, and in on-demand `/factory` folder processes) via a zero-slot `IShellIconOverlayIdentifier` registration (`GetOverlayInfo` returns `E_FAIL`, so it consumes **0 of the 15 overlay slots** and has **zero polling overhead**).

1. Right-click **`install_autoload.bat`** → **Run as Administrator**  
   *(Deploys to `C:\Program Files\EverythingExplorerSearch\` and registers COM + native auto-load in `HKLM`.)*
2. Restart `explorer.exe` (or run `install_autoload.bat --restart-explorer` in an elevated prompt).
3. Open any folder, type in the top-right search box — Everything results appear live as you type!

**Uninstall Method 1:**
- Right-click **`uninstall_autoload.bat`** → **Run as Administrator**, then restart `explorer.exe`.

---

### Method 2: Manual Loader (`EverythingSearchLoader.exe`)

If you prefer not to install a system-wide auto-load extension and want to test or run it on demand:

1. Register the virtual Shell Folder:
   ```bat
   register.bat
   ```
   *(Note: If your `explorer.exe` runs elevated / as built-in Administrator, Windows COM ignores `HKCU` and requires installing to a protected directory via Method 1.)*
2. Start the loader to inject into running and newly spawned `explorer.exe` processes:
   ```bat
   EverythingSearchLoader.exe
   ```
   Useful CLI flags:
   - `EverythingSearchLoader.exe --once` — Inject once into currently running `explorer.exe` processes and exit
   - `EverythingSearchLoader.exe --test-ipc notepad.exe` — Test Everything 1.4 IPC connectivity
   - `EverythingSearchLoader.exe --test-com` — Self-test COM Shell Folder registration and multi-folder UI objects
   - `EverythingSearchLoader.exe --history` — Display Explorer search dropdown history (`WordWheelQuery`)

**Uninstall Method 2:**
- Close `EverythingSearchLoader.exe`, run **`unregister.bat`**, and restart `explorer.exe`.

## Build from Source

Requires Visual Studio with C++ x64 build tools (CMake & Ninja are auto-detected via `vswhere.exe`).

```bat
git clone --recursive https://github.com/douzi2023/EverythingExplorerSearch.git
cd EverythingExplorerSearch
build.bat
```

Build outputs:
- `build\EverythingExplorerSearch.dll`
- `build\EverythingSearchLoader.exe`

## Debug Logging

Disabled by default in Release builds for privacy. To enable diagnostic logging to `%TEMP%\EverythingExplorerSearch.log` (2 MB auto-rotation, symlink-safe):

```bat
setx EES_DEBUG_LOG 1
```
Then restart `explorer.exe`.

---

<a id="中文说明"></a>

# EverythingExplorerSearch（中文说明）

> [English](#everythingexplorersearch) | **中文**

直接接管 **Windows 10 文件资源管理器（`explorer.exe`）** 右上角内置搜索框，将缓慢的 Windows Search 替换为 **Everything 1.4** 毫秒级检索，并以 **100% Windows 原生 `DefView` 样式**展示搜索结果（默认“详细信息”视图、原生图标、列排序、双击打开、完整右键菜单、跨目录多选复制/删除、Ribbon 功能区以及搜索下拉历史）。

## 核心特性

- **类 Everything 实时输入即搜**：通过 UI Automation 实时监听资源管理器搜索框（`SearchEditBoxWrapperClass`），内容变化后原地调用 `IShellView::Refresh()` 刷新列表——不闪烁、不丢焦点、不打断输入法、不产生多余后退记录。
- **100% 原生界面渲染**：以标准 COM Shell 命名空间扩展（`IShellFolder2` + `IPersistFolder2` + `SHCreateShellFolderView`）实现，默认**详细信息**视图，显示名称、所在文件夹、修改日期、大小、类型。
- **自动限定当前目录 & 语法安全**：自动提取当前所在文件夹作为搜索范围，兼容 `size:>10mb`、`dm:>2025` 及 `|`（OR）语法且防止作用域逃逸；Everything 未运行、或使用高级 AQS 过滤条件 / Windows 库多目录搜索时自动回退原生 Windows Search。
- **原生关闭搜索体验**：点击顶部功能区“关闭搜索”按钮或清空搜索框后，自动退回搜索前的原始文件夹。
- **零外部运行时依赖**：零依赖 Everything 1.4 `WM_COPYDATA` IPC 客户端，`/MT` 静态链接 CRT，开启 `/W4 /GS /guard:cf /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA` 安全编译加固。

## 运行环境

- **Windows 10 x64**（已在 Windows 10 22H2 Build 19045 x64 实测验证）
- **[Everything 1.4](https://www.voidtools.com/)** 已在后台运行（托盘运行即可）

## 安装与使用（两种运行方式）

前往 **[Releases](../../releases)** 下载最新压缩包并解压（或运行 `build.bat` 自行从源码编译）。

### 方式一：Explorer 原生自动加载（推荐，零后台进程）

通过零槽位占用的 `IShellIconOverlayIdentifier` 注册机制（`GetOverlayInfo` 直接返回 `E_FAIL`，**不占用 15 个系统图标覆盖槽位**，后续**零轮询、零运行时开销**），让 Windows 资源管理器在每次开机、重启或打开新文件夹进程时自动加载插件，彻底无需后台常驻注入器。

1. 右键 **`install_autoload.bat`** → **以管理员身份运行**  
   *（自动部署至受保护目录 `C:\Program Files\EverythingExplorerSearch\` 并注册 `HKLM` ShellFolder 与自动加载项）*
2. 重启一次 `explorer.exe`（或在管理员终端中直接执行 `install_autoload.bat --restart-explorer`）。
3. 打开任意文件夹，在右上角搜索框直接输入关键字，下方列表即刻随输入实时刷新！

**卸载方式一：**
- 右键 **`uninstall_autoload.bat`** → **以管理员身份运行**，然后重启 `explorer.exe` 即可。

---

### 方式二：手动运行注入器（`EverythingSearchLoader.exe`）

如果不想安装系统级自动加载，希望按需手动启动：

1. 注册虚拟文件夹组件：
   ```bat
   register.bat
   ```
   *（注：若你的 `explorer.exe` 以内置 Administrator / 高完整性权限运行，Windows COM 会忽略 `HKCU`，此时请使用方式一安装到 `Program Files`。）*
2. 手动运行注入器，自动注入当前及后续新打开的 `explorer.exe` 进程：
   ```bat
   EverythingSearchLoader.exe
   ```
   常用命令行参数：
   - `EverythingSearchLoader.exe --once` — 仅注入当前已存在的 `explorer.exe` 进程后退出
   - `EverythingSearchLoader.exe --test-ipc notepad.exe` — 测试 Everything 1.4 IPC 通信
   - `EverythingSearchLoader.exe --test-com` — 自检 COM ShellFolder 注册及多选接口
   - `EverythingSearchLoader.exe --history` — 查看资源管理器搜索框下拉历史（`WordWheelQuery`）

**卸载方式二：**
- 关闭 `EverythingSearchLoader.exe`，运行 **`unregister.bat`**，然后重启 `explorer.exe`。

## 从源码编译

需要安装 Visual Studio（含 C++ x64 生成工具，`build.bat` 会通过 `vswhere.exe` 自动定位编译器、CMake 和 Ninja）。

```bat
git clone --recursive https://github.com/douzi2023/EverythingExplorerSearch.git
cd EverythingExplorerSearch
build.bat
```

编译产物位于：
- `build\EverythingExplorerSearch.dll`
- `build\EverythingSearchLoader.exe`

## 调试日志

Release 版本默认关闭日志以保护搜索隐私。如需开启诊断日志（输出到 `%TEMP%\EverythingExplorerSearch.log`，超 2MB 自动轮转，防符号链接重定向）：

```bat
setx EES_DEBUG_LOG 1
```
设置后重启 `explorer.exe` 生效。
