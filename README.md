# EverythingExplorerSearch (Windows 10 Minimal Demo)

最小化验证 Demo：在 **Windows 10 (已针对 22H2 Build 19045 x64 编译验证)** 的文件资源管理器（`explorer.exe`）中拦截搜索框查询，调用 **Everything 1.4** IPC 实时检索，并通过 Windows 原生 `IShellFolder2` + `SHCreateShellFolderView` (`DefView`) 渲染搜索结果。

## 目录结构

- `src/everything_ipc.h/.cpp` — 零依赖的 Everything 1.4 `WM_COPYDATA` (`QUERY2`) 客户端
- `src/pidl_util.h` — 自定义自包含 PIDL 序列化/反序列化
- `src/shell_folder.h/.cpp` — `IShellFolder2` + 原生 `DefView` 虚拟文件夹（支持名称、所在文件夹、修改日期、大小、类型列，图标/双击/右键菜单委托给真实父目录）
- `src/search_hook.h/.cpp` — 基于开源 [MinHook](https://github.com/TsudaKageyu/minhook) 的搜索拦截（同时监听 `search-ms:` 解析与 `CLSID_SearchFolderItemFactory`）
- `src/dllmain.cpp` / `src/exports.def` — `HKCU` 免管理员 COM 注册与 `explorer.exe` Hook 初始化
- `src/loader.cpp` — 测试 IPC、直接打开原生视图与注入 `explorer.exe` 的命令行工具
- `build.bat` / `register.bat` / `unregister.bat` — 编译、注册、反注册脚本

## 使用步骤

1. **启动 Everything 1.4**（绿色版/便携版即可，确保托盘图标运行中）。
2. **验证 Everything 1.4 IPC 通信**：
   ```bat
   build\EverythingSearchLoader.exe --test-ipc notepad.exe
   ```
   正常会立刻打印出 Everything 查到的匹配结果。
3. **注册原生 Shell 虚拟文件夹（免管理员权限，仅写 `HKCU`）**：
   ```bat
   register.bat
   ```
4. **单独验证原生 `DefView` 视图**（无需注入 `explorer.exe`）：
   ```bat
   build\EverythingSearchLoader.exe --open-demo notepad.exe
   ```
   此时会打开一个 Windows 资源管理器窗口，用**原生的详细信息列表**展示 Everything 查到的 `notepad.exe`，支持双击打开、右键菜单、按列排序。
5. **注入 `explorer.exe` 接管搜索框**：
   ```bat
   build\EverythingSearchLoader.exe
   ```
   然后随便打开一个文件夹，在右上角搜索框输入关键字并**按回车**，即可触发 Everything 检索并用原生列表呈现（若 Everything 未运行则自动回退给原版 Windows Search）。

## 日志与排查

运行日志自动写入：
```
%TEMP%\EverythingExplorerSearch.log
```
如果搜索框回车后未命中预期，请查看该日志文件，里面会记录每次 `search-ms:` 或 `CLSID_SearchFolderItemFactory` 的拦截详情。

## 卸载 / 恢复干净

1. 运行 `unregister.bat` 删除 `HKCU` 注册表项。
2. 在任务管理器中重启 **Windows 资源管理器 (`explorer.exe`)** 即可彻底卸载内存中的 DLL。
