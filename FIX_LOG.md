# EverythingExplorerSearch 修复日志

**日期**：2026-12-12  
**目标环境**：Windows 10 x64 + Everything 1.4 (`D:\Program Files\Everything\Everything.exe`)

---

## 一、问题现象

- `EverythingSearchLoader.exe --test-ipc` 和 `--open-demo` 可正常工作，虚拟文件夹（`IShellFolder2` + `DefView`）能正常列出 Everything 检索结果。
- 注入 `explorer.exe` 后终端显示注入成功，但在资源管理器右上角搜索框输入关键字并回车时没有任何变化，仍走系统默认 Windows Search。

---

## 二、根因分析

排查日志与实际进程行为后，定位到 **3 个叠加根因**：

1. **多进程 `explorer.exe` 导致新窗口未被注入（`src/loader.cpp`）**
   - Windows 10 在打开文件夹窗口时会按需拉起独立的 `explorer.exe /factory,{75dff2b7-6936-4c06-a8bb-676a7b00b24b} -Embedding` 进程。
   - 原 `loader.cpp` 仅在启动时扫描并注入一次当前已存在的 `explorer.exe`（通常是桌面/任务栏进程），后续新开的文件夹窗口进程从未被注入。

2. **`IShellWindows` 拿到的是跨进程 COM 代理而非真实 `IShellBrowser`（`src/search_hook.cpp`）**
   - 原 `TryHookShellBrowserVtable()` 通过 `IShellWindows::Item` 获取 `IShellBrowser*` 并 Hook 其 vtable[11]（`BrowseObject`）。
   - 跨进程时 `IShellWindows` 返回的是代理对象，Hook 代理 vtable 无法拦截 `explorerframe.dll` 内部的真实 `IShellBrowser::BrowseObject` 调用。

3. **Win10 资源管理器搜索框的 PIDL 不是 `search-ms:` 字符串（`src/search_hook.cpp`）**
   - Hook 到 `explorerframe.dll` 真实的 `IShellBrowser::BrowseObject` 后，实测搜索框回车传入的 PIDL 表现为：
     `wFlags=0x80101 display='notepad' url='' parsing='“System32”中的搜索结果&notepad'`
   - 原逻辑只判断 `url` 或 `parsing` 是否以 `search-ms:` 开头，因此直接放行，未触发重定向。

---

## 三、修复内容

1. **`src/loader.cpp`**
   - 默认改为常驻监听模式：持续轮询新拉起的 `explorer.exe` 进程（通过 PID + 进程创建时间去重）并自动注入 DLL；保留 `--once` 参数用于单次注入。

2. **`src/search_hook.cpp`**
   - 重写 `TryHookShellBrowserVtable()`：改为枚举本进程的 `CabinetWClass` 窗口及其 `ShellTabWindowClass` 子窗口，通过 `WM_USER + 7` 获取进程内真实的 `IShellBrowser*`（并校验内存可读性，避免访问无效指针崩溃），成功 Hook `explorerframe.dll` 中的真实 `IShellBrowser::BrowseObject`。
   - 完善 `HookedBrowseObject()`：
     - 保留原有 `search-ms:` URI 解析分支；
     - 新增 `IsSearchFolderPidl()`，识别 `CLSID_SearchFolder` / `CLSID_DBFolder` 以及 Win10 搜索结果 PIDL 格式（`<localized>&<keyword>`）；
     - 新增 `GetCurrentBrowserFolderPath()`，在重定向前从当前 `IShellBrowser` 视图提取所在文件系统目录作为搜索范围 `scope`，并结合 `display` 关键字构造 `CreateEverythingSearchAbsolutePidl(scope, keyword)` 完成重定向。

---

## 四、验证结果

在 `Everything.exe` 与 `EverythingSearchLoader.exe` 运行状态下，打开 `C:\Windows\System32` 并在资源管理器搜索框输入 `notepad` 回车，日志记录如下：

```text
[14:42:57.839][PID:11796][TID:14204] Hooked REAL IShellBrowser::BrowseObject at 00007FFF6D80A280 (module C:\Windows\system32\explorerframe.dll)
[14:43:07.885][PID:11796][TID:12060] BrowseObject wFlags=0x80101 display='notepad' url='' parsing='“System32”中的搜索结果&notepad'
[14:43:07.885][PID:11796][TID:12060] BrowseObject -> redirected to Everything! scope='C:\Windows\System32', kw='notepad'
[14:43:07.905][PID:11796][TID:2524] CEverythingSearchFolder::EnumObjects query='"C:\Windows\System32\" notepad'
[14:43:07.914][PID:11796][TID:2524] QueryEverything14: query='"C:\Windows\System32\" notepad' -> total=12, returned=12
```

- 拦截、重定向、Everything 1.4 IPC 检索与原生列表枚举全链路打通，耗时约 29ms。

---

## 五、使用说明

1. 确保 `D:\Program Files\Everything\Everything.exe` 已启动并在托盘运行。
2. 运行 `build\EverythingSearchLoader.exe`（保持运行，以便自动注入新打开的文件夹窗口；如需仅注入当前进程可加 `--once`）。
3. 在任意资源管理器窗口右上角搜索框输入关键字并回车，即可直接由 Everything 返回结果。
