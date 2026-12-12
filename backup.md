# EverythingExplorerSearch 版本备份说明

> **备份时间**：2026-12-12 15:08  
> **仓库路径**：`e:\Documents\杂乱\EverythingExplorerSearch`

---

## 一、 Git 仓库与备份点信息

已初始化本地 Git 仓库（默认分支 `main`），并将当前已验证跑通的最小 Demo 状态完整提交、打分支与标签备份：

| 项目 | 值 |
| :--- | :--- |
| **当前主分支** | `main` |
| **备份分支** | `backup/initial-demo` |
| **备份标签** | `v0.1-initial-demo` |
| **备份 Commit** | `742310714d4a8b863528a6056b24bab4f97d9a46` (`7423107`) |
| **子模块 `third_party/minhook`** | `https://github.com/TsudaKageyu/minhook.git` @ `6c159f4` |

### 备份包含内容（22 个跟踪文件）
- 构建与脚本：`CMakeLists.txt`、`build.bat`、`register.bat`、`unregister.bat`、`.gitignore`、`.gitmodules`
- 文档：`README.md`、`FIX_LOG.md`、`HANDOFF_REPORT.md`
- 源码：`src/` 下全部 12 个文件（`common_guids.h`、`dllmain.cpp`、`everything_ipc.h/.cpp`、`exports.def`、`loader.cpp`、`log.h`、`pidl_util.h`、`search_hook.h/.cpp`、`shell_folder.h/.cpp`）
- 第三方依赖：`third_party/minhook`（Git submodule 记录）

### 未纳入 Git 跟踪的目录/文件（`.gitignore`）
- `build/`（当前已编译好的产物 `EverythingExplorerSearch.dll`、`EverythingSearchLoader.exe` 保留在工作区，未受影响）
- `out/`、`x64/`、`Debug/`、`Release/`、`.vs/`、`*.user`、`*.suo`、`*.log`、`*.tmp`

---

## 二、 如何恢复到该备份版本

如需将工作区代码回滚到本次备份状态：

```powershell
# 方式 1：临时切到备份标签查看或重新编译
git checkout v0.1-initial-demo

# 方式 2：新建恢复分支继续开发
git checkout -b restore-initial-demo v0.1-initial-demo

# 方式 3：将 main 分支硬重置回初始备份（会丢弃 main 上的后续未提交/已提交改动）
git checkout main
git reset --hard backup/initial-demo
```

> **注意**：若需要连同子模块一起同步，执行 `git submodule update --init --recursive`；若工作区 `build\EverythingExplorerSearch.dll` 正被 `explorer.exe` 占用，重编前先重命名移走旧 DLL 即可。
