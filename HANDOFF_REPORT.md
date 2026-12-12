# EverythingExplorerSearch 项目技术报告与 Agent 交接手册

> **编写日期**：2026-12-12  
> **验证环境**：Windows 10 Pro for Workstations 22H2 (`Build 19045.6456`, x64) + Visual Studio 2026 (MSVC `14.51`, CMake + Ninja) + Everything `1.4.1.1026`  
> **当前状态**：最小 Demo 全链路已跑通（输入关键字回车 → 拦截导航 → 提取当前目录作用域 → Everything 1.4 IPC 检索 → 原生 `DefView` 渲染结果，实测端到端约 `29ms`）。

---

## 一、 项目目标与总体架构

本项目旨在**直接接管 Windows 10 文件资源管理器（`explorer.exe`）右上角内置搜索框**，将原本缓慢的 Windows Search 替换为 **Everything 1.4** 检索，并在资源管理器内以 **100% Windows 原生样式** 呈现搜索结果（支持详细信息/图标视图、列排序、双击打开、进入子目录、完整右键菜单）。

系统由四个核心层次组成：

```text
[Explorer 右上角搜索框回车]
        │
        ▼ (1) 拦截层: src/search_hook.cpp (MinHook)
        │     Hook explorerframe.dll 真实 IShellBrowser::BrowseObject (vtable[11])
        │     识别 CLSID_SearchFolder / CLSID_DBFolder 或 search-ms:
        │     通过 QueryActiveShellView 提取当前目录作为 scope
        │     构造绝对 PIDL: [shell:::{OUR_CLSID}][QueryFolderChildPidl(query, title)]
        ▼
[Explorer 导航到虚拟命名空间]
        │
        ▼ (2) 呈现层: src/shell_folder.cpp + src/pidl_util.h
        │     COM Shell Namespace Extension (IShellFolder2 + IPersistFolder2)
        │     CreateViewObject -> SHCreateShellFolderView (原生 DefView)
        │     GetUIObjectOf -> 委托给真实父目录 IShellFolder (原生图标/双击/右键)
        ▼
[EnumObjects 枚举结果]
        │
        ▼ (3) 检索层: src/everything_ipc.cpp
        │     零外部 DLL 依赖，直接通过 WM_COPYDATA (QUERY2W) 与 Everything 1.4 通信
        │     返回 fullPath / isFolder / fileSize / dateModified
        ▼
[宿主与加载层: src/dllmain.cpp + src/loader.cpp]
        │     HKLM/HKCU 注册 COM CLSID；常驻监听并自动注入新生成的 explorer.exe 进程
```

---

## 二、 关键变更与演进记录（含 Claude / Gemini Carbon 攻关成果）

### 阶段 A：基础框架、原生渲染与稳定性排坑

1. **零依赖 Everything 1.4 IPC 客户端**（`src/everything_ipc.h/.cpp`）
   - 直接查找 `EVERYTHING_TASKBAR_NOTIFICATION` 窗口并发送 `EVERYTHING_IPC_COPYDATA_QUERY2W (dwData = 18)`，在隐藏消息窗口（`HWND_MESSAGE`）中异步接收 `EVERYTHING_IPC_LIST2`。
   - 请求 `FULL_PATH_AND_NAME | SIZE | DATE_MODIFIED`，避免对每个结果单独做磁盘 IO。
2. **原生 `DefView` 虚拟文件夹**（`src/shell_folder.h/.cpp`, `src/pidl_util.h`）
   - 注册 CLSID `{E5E7A1B2-4F90-4C6D-9B21-8A4C6F1E2D30}`。
   - **修复 PIDL 解析前缀**：根路径必须使用 `shell:::{CLSID}`（不带 `shell:` 会返回 `0x80070057`）。
   - **修复高完整性账户（Administrator）COM 激活失败 (`0x80040154`)**：Windows 10 高完整性进程出于安全策略默认忽略 `HKCU\Software\Classes`，`DllRegisterServer` 改为优先注册到 `HKLM\Software\Classes`（同时写入 `HKCU` 作为普通权限回退）。
   - **修复 `ShellExecuteExW(SEE_MASK_IDLIST)` 报“没有注册类”**：在根文件夹 `GetUIObjectOf` 中针对 `QueryFolder` 子项补齐 `IID_IQueryAssociations`（返回 `AssocCreateForClasses(ASSOCCLASS_FOLDER)`）和 `IID_IContextMenu`（`SHCreateDefaultContextMenu`）。
3. **修复 `explorer.exe` 注入崩溃（卡巴斯基 `MSVCP140.dll` ABI 冲突）**（`CMakeLists.txt`）
   - 宿主环境中的卡巴斯基 21.22 向 `explorer.exe` 预加载了旧版 `MSVCP140.dll (14.34.31938.0)`，与 MSVC `14.51` 动态链接 `/MD` 的 `std::mutex` 存在 ABI 冲突（导致 `0xC0000005` 崩溃）。
   - 已通过 `set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")`（`/MT` 静态链接 CRT）彻底解决，DLL 仅依赖系统自带 DLL（`SHELL32 / ole32 / OLEAUT32 / SHLWAPI / PROPSYS / KERNEL32 / USER32 / ADVAPI32`）。

---

### 阶段 B：Claude & Gemini Carbon 攻克最后三道搜索拦截难关

在基础渲染层跑通后，搜索框回车仍走默认 Windows Search。后续排查定位并修复了以下 **3 个核心根因**（详见 [FIX_LOG.md](FIX_LOG.md)）：

#### 1. Win10 多进程 `explorer.exe` 按需拉起导致漏注入（`src/loader.cpp`）
- **根因**：Windows 10 打开文件夹窗口时会按需启动独立的 `explorer.exe /factory,{75dff2b7-6936-4c06-a8bb-676a7b00b24b} -Embedding` 进程。原先 `loader.cpp` 只在启动时注入一次已存在进程，导致后续新开的文件夹窗口未被注入。
- **改动**：
  - 将 `loader.cpp` 默认改为**常驻守护循环**（每 `150ms` 轮询所有 `explorer.exe` 进程）。
  - 新增 `ProcessCreateTime(DWORD pid)`，使用 `std::set<std::pair<DWORD, unsigned long long>>`（`PID + 进程创建时间`）去重，防止 PID 复用漏注或重复注入；注入失败时从集合移除以便下一轮重试。
  - 保留 `--once` 参数用于单次注入调试。

#### 2. `IShellWindows` 返回跨进程 COM Proxy 导致 Hook 失效（`src/search_hook.cpp`）
- **根因**：原先 `TryHookShellBrowserVtable()` 通过 `CLSID_ShellWindows` 获取 `IShellBrowser*`。对于运行在独立 `explorer.exe` 进程中的文件夹窗口，`IShellWindows` 返回的是**跨进程 COM 代理对象**，Hook 代理对象的 `vtable[11]` 无法拦截 `explorerframe.dll` 内部的真实 `IShellBrowser::BrowseObject`。
- **改动**：
  - 重写 `TryHookShellBrowserVtable()`，改用 `EnumWindows` 遍历**当前进程 PID** 下的 `CabinetWClass` 窗口，必要时 `EnumChildWindows` 查找 `ShellTabWindowClass` 子窗口。
  - 向窗口发送 Windows Shell 内部消息 **`WM_USER + 7`**（使用 `SendMessageTimeoutW` 防阻塞），直接取得进程内真实的 `IShellBrowser*` 裸指针（**注意：该消息不增加引用计数，切勿 `Release()`**）。
  - 使用 `VirtualQuery` 校验指针所在页为 `MEM_COMMIT` 后，读取 `vtable[11]` 并用 MinHook Hook 住 `explorerframe.dll` 中真正的 `CShellBrowser::BrowseObject`，同时通过 `GetModuleHandleExW` 打印所属模块路径用于确认。

#### 3. Win10 搜索框传给 `BrowseObject` 的 PIDL 并非 `search-ms:` 字符串（`src/search_hook.cpp`）
- **根因**：Hook 到真实 `explorerframe.dll!IShellBrowser::BrowseObject` 后，实测搜索框回车传入的 PIDL 形态为：
  ```text
  wFlags=0x80101 display='notepad' url='' parsing='“System32”中的搜索结果&notepad'
  ```
  其 `SIGDN_URL` 为空，`SIGDN_DESKTOPABSOLUTEPARSING` 也不是 `search-ms:`，原代码因此直接放行。
- **改动**：
  - 新增 `IsSearchFolderPidl()`：
    1. 优先通过 `SHBindToObject(nullptr, pidl, nullptr, IID_PPV_ARGS(&persist))` 获取 `IPersist::GetClassID`，精确匹配 `CLSID_SearchFolder` (`{04731B67-D933-450A-90E6-4ACD2E9408FE}`) 和 `CLSID_DBFolder` (`{B2952B16-0E07-4E5A-B993-58C52CB94CAE}`)。
    2. 兜底匹配 Win10 本地化搜索结果解析名格式（`url.empty()` 且 `parsing` 以 `&<display>` 结尾）。
  - 新增 `GetCurrentBrowserFolderPath(IShellBrowser* psb)`：
    - 在拦截并重定向之前，通过 `psb->QueryActiveShellView` → `IFolderView::GetFolder` → `IPersistFolder2::GetCurFolder` → `SIGDN_FILESYSPATH` 获取当前资源管理器窗口所在的真实磁盘目录作为搜索作用域 `scope`。
  - 结合 `display`（或 `parsing` 中最后一个 `&` 后的子串）提取关键字 `keyword`，调用 `CreateEverythingSearchAbsolutePidl(scope, keyword)` 替换原 `pidl` 传给 `g_origBrowseObject`。

---

## 三、 当前代码文件清单与职责

| 文件路径 | 职责说明 |
| :--- | :--- |
| `CMakeLists.txt` | CMake 构建脚本，C++17，`/utf-8`，强制 `/MT` 静态链接 CRT，集成 `third_party/minhook` |
| `build.bat` | 调用 VS 2026 `vcvars64.bat` + CMake + Ninja 一键编译 `Release` 产物 |
| `register.bat` / `unregister.bat` | 通过 `regsvr32` 注册/反注册 COM CLSID（`HKLM` + `HKCU`） |
| `src/common_guids.h` | 定义 `CLSID_EverythingSearchFolder` 与全局模块引用计数 |
| `src/log.h` | 线程安全 UTF-8 日志，同时写入 `%TEMP%\EverythingExplorerSearch.log` 与 `OutputDebugStringW` |
| `src/everything_ipc.h/.cpp` | Everything 1.4 `WM_COPYDATA` (`QUERY2W`) 同步查询封装与作用域拼接逻辑 |
| `src/pidl_util.h` | 两类自包含自定义子 PIDL（`QueryFolder`、`ResultItem`）的序列化与解析 |
| `src/shell_folder.h/.cpp` | `IShellFolder2` / `IPersistFolder2` / `IEnumIDList` 实现，调用 `SHCreateShellFolderView` 呈现原生 `DefView` |
| `src/search_hook.h/.cpp` | 进程内 Hook 安装/卸载，核心为 `explorerframe.dll` 真实 `IShellBrowser::BrowseObject` 拦截与重定向 |
| `src/dllmain.cpp` & `src/exports.def` | DLL 入口（仅在 `explorer.exe` 内拉起 Hook 线程）与 COM 导出函数 |
| `src/loader.cpp` | CLI 工具：支持 `--test-com`、`--test-ipc`、`--open-demo`、`--once` 及默认常驻监听自动注入 |
| `FIX_LOG.md` | 2026-12-12 搜索拦截排查与实测验证日志 |

---

## 四、 编译、运行与验证方法

```bat
:: 1. 编译（若旧 DLL 被 explorer.exe 占用，需先重命名旧 DLL 或重启 explorer.exe）
build.bat

:: 2. 注册 COM Shell Folder（建议管理员终端运行，写入 HKLM 与 HKCU）
register.bat

:: 3. 离线/单模块自检
build\EverythingSearchLoader.exe --test-com
build\EverythingSearchLoader.exe --test-ipc notepad.exe
build\EverythingSearchLoader.exe --open-demo notepad.exe

:: 4. 启动常驻注入器（保持窗口运行，自动注入已有及新打开的 explorer.exe 进程）
build\EverythingSearchLoader.exe
```

**实测成功日志特征**（`%TEMP%\EverythingExplorerSearch.log`）：
```text
Hooked REAL IShellBrowser::BrowseObject at ... (module C:\Windows\system32\explorerframe.dll)
BrowseObject wFlags=0x80101 display='notepad' url='' parsing='“System32”中的搜索结果&notepad'
BrowseObject -> redirected to Everything! scope='C:\Windows\System32', kw='notepad'
CEverythingSearchFolder::EnumObjects query='"C:\Windows\System32\" notepad'
QueryEverything14: query='"C:\Windows\System32\" notepad' -> total=12, returned=12
```

---

## 五、 已知限制与后续 Agent 优化建议

以下是当前最小 Demo 尚未覆盖的边界情况与代码层面可优化点，供后续接手开发的 Agent 参考：

1. **结果页内“二次搜索”丢失原目录作用域**
   - 当前在搜索结果页（`CEverythingSearchFolder`）里再次输入新关键字按回车时，`GetCurrentBrowserFolderPath()` 调用 `SIGDN_FILESYSPATH` 会返回空字符串，导致第二次搜索变成全盘搜索。
   - **建议**：在 `QueryFolderItemData`（`src/pidl_util.h`）中增加 `scopeDir` 字段单独保存原始搜索目录；二次搜索时若当前视图已是 `CEverythingSearchFolder`，从当前 PIDL 继承其 `scopeDir`。

2. **多选文件的右键菜单、复制与删除**
   - `CEverythingSearchFolder::GetUIObjectOf` 目前仅对 `apidl[0]` 委托给真实父目录 `IShellFolder`。当用户框选多个不同目录下的搜索结果并按 `Ctrl+C` / `Delete` / 右键时，仅对第一个文件生效。
   - **建议**：多选请求 `IID_IDataObject` 时构造 `CF_HDROP` 数据对象（或 `SHCreateDataObject`）；多选右键菜单可考虑按需合并或使用 `CDefFolderMenu_Create2` + 路径批量操作。

3. **清理冗余高频 Hook 与降低普通导航开销**
   - `src/search_hook.cpp` 目前仍保留早期调试阶段挂载的 8 个全局 API Hook（尤其是 `combase!CoCreateInstance`，在 `explorer.exe` 中调用频率极高）。既然 Win10 已确认由 `IShellBrowser::BrowseObject` 稳定接管，建议评估移除或通过开关关闭不必要的全局 Hook。
   - `IsSearchFolderPidl()` 目前对每次绝对 PIDL 导航都会调用 `SHBindToObject(..., IID_IPersist)`；建议前置快速剪枝（例如 `parsing` 以盘符 `X:\` 或 `\\` 开头时直接返回 `false`，避免对普通目录跳转产生额外 COM 绑定开销）。

4. **大结果集与用户体验打磨**
   - 目前 `EnumObjects` 硬编码上限 `maxResults = 500` 且同步查询。后续可支持可配置上限、支持 Everything 1.5a（兼容 `EVERYTHING_TASKBAR_NOTIFICATION_(1.5a)` 窗口类名）、支持将 `EverythingSearchLoader` 转为无控制台托盘守护进程或通过 Shell Extension 持久化加载。
   - 若未来需要适配 **Windows 11（22H2/23H2/24H2 标签页资源管理器）**，需注意 Win11 的窗口层级和 `WM_USER + 7` 行为可能有变化，且需验证标签页切换时的 `IShellBrowser` 实例获取方式。

5. **开发调试铁律（切勿踩坑）**
   - **必须保持 `/MT` 静态链接 CRT**：任何向 `explorer.exe` 注入的 DLL 都可能与安全软件/第三方 Shell 扩展加载的旧版 `MSVCP140.dll` 冲突。
   - **切勿在 `DllMain` 内调用 `MinHook` / `LoadLibrary` / COM**：已通过独立工作线程 `InitHookThread` 规避 Loader Lock 死锁。
   - **切勿对 `WM_USER + 7` 返回的 `IShellBrowser*` 调用 `Release()`**：该消息返回的是未 `AddRef` 的裸指针。
   - **Windows 10/11 环境下重编被占用的 DLL**：无需强制杀掉桌面进程，可直接先将 `build\EverythingExplorerSearch.dll` 重命名移走，再编译生成新 DLL。
