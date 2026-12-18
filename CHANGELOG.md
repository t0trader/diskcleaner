# 变更记录

## [未发布] - 2026-12-14

本次为代码审查后的第二轮修复，覆盖清理引擎、扫描、安全护栏、GUI、提权、站点归因与构建脚本。构建通过（Ninja/Release，0 error）。未创建提交。

### 修复

#### 清理引擎（[src/cleaner.cpp](src/cleaner.cpp)）
- **Windows Update 清理范围过大**：此前清完 `Download` 后又整目录删除 `SoftwareDistribution`，会连带删除 `DataStore` 更新数据库与历史，且远超扫描显示的大小。现严格只清理扫描登记的 `Download`，与界面预估一致。
- **服务重启不再误改用户状态**：SearchIndex / FontCache / WindowsUpdate / PrintSpooler 只重启“清理前确实在运行”的服务；原本已停止的服务保持停止，重启失败计入 skipped 统计。
- **hiberfil 假成功**：`powercfg -h off` 执行后验证 `hiberfil.sys` 确实消失才计入释放量。
- **递归结果累积**：`CleanupTree` 子目录递归与单文件删除的失败结果不再被丢弃，正确反映到整体状态。
- `CrashDumpSettings` 描述改为明确“通过系统还原恢复”，不再误导为可逆开关。

#### 系统命令 / 事件日志 / 还原点（[src/utils.cpp](src/utils.cpp)）
- `ExecuteSystemCommand` 改用 `lpApplicationName` 显式指定 exe（支持含空格路径、可写命令行缓冲），并校验子进程退出码；`powercfg`/`ipconfig` 失败不再上报成功。
- `ClearEventLogs` 检查 `EvtClearLog` 结果，一个通道都没清除成功时返回失败，不再“假成功”。
- **系统还原点现在真正生效**：`CreateSystemRestorePoint` 检查 `nStatus`；新增 `EndSystemRestorePoint`，GUI 在清理完成/取消时提交 `END_SYSTEM_CHANGE`（此前只 BEGIN 不 END，还原点从未提交）。
- `GetRegistryValue` 正确处理 `REG_DWORD` 与字符串类型，失败时不再写入 outValue；`IsSystemRestoreEnabled` 不再 fail-open；`ExpandGlob` 正确展开 `\Windows\Temp` 这类根相对路径。

#### 扫描与安全（[src/scanner.cpp](src/scanner.cpp)、[src/safety.cpp](src/safety.cpp)）
- PrintSpooler 扫描改用与清理一致的过滤统计（跳过符号链接/受保护数据名）。
- 危险根路径表改为基于实际系统盘/系统目录动态构造，兼容非 C 盘安装；回收站与卷影副本按子树拒绝。保留合法清理项（System32\spool、WinSxS\Backup 等）不受影响。

#### GUI（[src/gui.cpp](src/gui.cpp)、[src/gui.h](src/gui.h)）
- 修复完成/取消竞态：新增 UI 线程侧 `scanActive_`/`cleanActive_` 状态，消除“按钮显示 Cancel 但工作线程已提前清标志”导致点击触发新一轮操作的问题；取消时同时丢弃残留的完成消息，并在取消扫描后刷新列表反映部分结果。
- `Select All` 状态按列表实际勾选回填，消除“已勾选但列表有未勾项”的矛盾；遍历以实际列表项数为上限。
- `WM_GETMINMAXINFO` 在窗口创建早期直接处理（`GWLP_USERDATA` 尚未设置时最小尺寸约束不再失效）；`Run()` 正确处理 `GetMessage` 返回 -1。

#### 详情窗口与站点归因（[src/details.cpp](src/details.cpp)、[src/chromium_cache.cpp](src/chromium_cache.cpp)、[src/chromium_cache.h](src/chromium_cache.h)）
- 站点归因只对 `CacheStorage` 目录执行，跳过结构不同的 `ScriptCache`。
- 同一 origin 跨浏览器/多哈希目录合并展示（大小累加、取最近使用时间、记录全部 bucket）；按站点删除会删除该站点的所有 bucket。
- `index.txt` 与抽样路径统一过滤 w3.org/adobe 等噪声域名。
- “最近使用”统计：取不到时间戳显示 `unknown` 而非 `<1h`；修复 360~364 天显示 `0y ago`、12 月与 1 年边界重叠的问题。
- 详情窗口销毁时清空 `GWLP_USERDATA`，循环异常退出时先销毁窗口再让栈对象失效，并转发 `WM_QUIT` 给主循环，避免悬空指针与消息丢失。

#### 提权（[src/elevator.cpp](src/elevator.cpp)）
- `EnablePrivilege` / `EnableOnePrivilege` 检查 `AdjustTokenPrivileges` 的 `GetLastError`，不再把“部分权限未启用”误判为成功。
- `GetTokenInformation(TokenSessionId)` 检查返回值；`CreateProcessAsUserW` 传入独立可写、NUL 结尾的命令行缓冲。

#### 构建脚本（[tools/build.ps1](tools/build.ps1)）
- 去除硬编码绝对路径：按脚本位置定位项目根，用 `vswhere`/环境变量发现 VS 安装，构建显式 `--config Release`。

### 第二轮补充修复

- **扫描/清理口径完全一致**：`GetDirectorySizeFiltered` 增加 `skipIndexTxt`，BrowserSWCache 扫描时同样跳过保留的 `index.txt`，界面显示的可释放量与实际删除一致（[src/smart.cpp](src/smart.cpp)、[src/scanner.cpp](src/scanner.cpp)）。
- **各类别清理结果正确累积**：`MemoryDump` 与默认路径循环不再无条件返回 true，逐项累积 `CleanupTree`/`CleanupFile` 结果（[src/cleaner.cpp](src/cleaner.cpp)）。
- **提权下拉框状态一致**：当前为 SYSTEM/TI 时选择“Admin (Current)”会把下拉框恢复到实际权限级别，不再出现显示与实际不符（[src/gui.cpp](src/gui.cpp)）。
- **Select All 状态同步**：单条勾选变化也回填 Select All 复选框（[src/gui.cpp](src/gui.cpp)）。
- **提权到 SYSTEM / TrustedInstaller 后新窗口未前置**：旧实例在提权前调用 `AllowSetForegroundWindow(ASFW_ANY)`，`LaunchProcess` 显式以 `SW_SHOWNORMAL` 启动，新实例显示后通过 `AttachThreadInput` + 置顶切换兜底将窗口激活到前台（[src/elevator.cpp](src/elevator.cpp)、[src/gui.cpp](src/gui.cpp)）。

## [未发布] - 2026-11-20

### 新增：智能清理（Smart mode）

- 时间闸门：只删除超过阈值（默认 24 小时，可选 3/7/30 天或关闭）未修改的文件。扫描与清理共用同一策略，界面显示的可清理大小即实际可删除量，避免误删正在写入的临时文件与活跃缓存。
- 应用占用感知：新增类别→进程名映射（msedge/chrome/firefox/Code/Cursor/Trae/Qoder CN/JetBrains/Weixin…）。扫描时列表标记 `[in use]`，清理时整类跳过并在确认框与完成提示中说明。
- 新增 `Browser Service Worker Cache` 类别：覆盖 Edge、Edge SxS、Chrome（含 Beta/Dev/SxS）、Brave、Vivaldi、Chromium 的 `Service Worker\CacheStorage` 与 `ScriptCache`。这是浏览器占用磁盘的大头（实测单机可达 3.6 GB），此前完全未覆盖。
- 新增 `WeChat Media Cache` 类别：微信 4.x 的 `xwechat\log` 与 `radium\web`，保留 `radium\users`（聊天数据）与 `xplugin`（插件）。
- 站点级归因：解析 CacheStorage 哈希目录的 `index.txt` 得到站点域名；无域名时从缓存条目开头抽样 URL 取众数。详情窗口按站点展示大小与最近使用时间，支持按站点删除。
- 详情窗口：任意类别可查看 Top 10 大子目录/文件（只读）。
- 安全护栏：`Login Data` / `Cookies` / `Bookmarks` / `Preferences` / `Local Storage` / `IndexedDB` / `*.ost` / `settings.json` 等受保护名永不删除；盘符根、用户目录根、Windows 系统目录、目录联接拒绝作为删除目标；只删目录内容，不删类别根目录；CacheStorage 的 `index.txt` 保留以维持站点注册。
- GUI：新增 Smart mode 开关、时间阈值下拉与 Details 按钮；设置持久化到 `HKCU\Software\JCleaner`。

### 修复 / 调整

- `TraeCache` 修正为同时匹配 `Trae CN`（国内版真实目录名）。
- `QoderCache` 修正为 `.qoder-cn`（logs/tmp/.cache）与 `%APPDATA%\com.qodercn.app.stable`，保留 bin/plugins/projects/memories。
- `EdgeCache` 补齐 Edge SxS 与 `Crashpad`、`component_crx_cache`、`ProvenanceData`。
- 清理引擎改为逐文件过滤删除：不再整目录 `remove_all`，未到阈值的文件与被占用文件会保留，空子目录自动移除。
- 完成提示新增 “kept N recent files / protected N files / N categories skipped (app running)”。
- 修复详情窗口关闭导致整个程序退出的问题：原实现用 `PostQuitMessage` 结束模态循环，会把主窗口的消息循环一并终止；改为 `PostThreadMessage(WM_APP+2)` 私有通知，且不再依赖 `IsWindow` 判断退出。
- 详情窗口加载改为窗口显示后再统计（`WM_APP+1`），避免打开瞬间卡顿；新增重入保护，连点 Details 不会叠加多个窗口。
- 修复扫描与清理阈值不一致：服务托管类别（搜索索引/字体缓存/Windows Update/打印队列）在扫描侧此前仍按 24h 过滤，导致显示 0 且无法清理；现在两侧统一不做时间过滤。
- 修复关闭 Smart mode 时 Prefetch 的行为不一致：扫描仍保留 24h 规则、清理却全删；现统一为始终至少保留 24h。
- `Cleaner` 删除单个文件前同样执行危险根路径校验；`CacheStorage` 统计增加文件大小/时间的错误码保护，避免异常值污染显示。
- Smart mode 阈值下拉对无法识别的注册表值回落到 24 小时。

## [未发布] - 2026-11-11

本次为代码审查后的修复与增强，覆盖扫描、清理、权限提升、GUI、构建配置与文档。
版本基线：1.0.0。未创建提交、未推送。

### 修复

#### 扫描引擎（[src/scanner.cpp](src/scanner.cpp)、[src/scanner.h](src/scanner.h)）
- 修复 `QoderCache` 从未被扫描的问题：移除手写类别数组，改为遍历 `CleanupCategory::Count`，避免今后新增类别再次遗漏。
- 修复 `MEMORY.DMP` 文件本身未被统计的问题，现在同时统计该文件与 `Minidump`、`LiveKernelReports` 目录。
- 修复 Prefetch 扫描大小与清理规则不一致的问题：扫描时同样跳过最近 24 小时内使用的文件。
- 重新扫描时保留用户手动勾选/取消的选择，不再被默认勾选状态覆盖。
- `CrashDumpSettings` 默认不勾选，避免默认清理时静默修改系统设置。
- Claude Code、Codex CLI 会删除会话/命令历史，风险等级由中调整为高，默认不勾选。
- 完成回调改为在互斥锁外触发快照，避免回调方调用 `GetResults()` 时死锁。

#### 清理引擎（[src/cleaner.cpp](src/cleaner.cpp)、[src/cleaner.h](src/cleaner.h)）
- 只累计真正删除成功的字节数与文件数，删除失败不再虚报释放量。
- 新增 skipped 计数，清理完成时提示被占用而跳过的文件数量。
- 只读文件自动清除只读属性后重试删除；失败时恢复原属性。
- 目录删除失败时清除树内只读属性后重试，且不跟踪符号链接。
- 修复 MemoryDump 清理时重复累加扫描大小的问题。
- 休眠文件关闭成功后按扫描大小计入释放量。
- 打印后台、Windows Update 改为统一走可统计的目录清理流程。
- `CrashDumpSettings` 的 WER `Disabled` 值由 0（启用）修正为 1（禁用）。
- 跳过扫描结果为 0 的文件类类别，避免无意义地停止/重启系统服务。
- 清理进度回调做 100ms 节流，避免大量小文件刷爆 UI 消息队列。

#### 权限提升（[src/elevator.cpp](src/elevator.cpp)、[src/elevator.h](src/elevator.h)）
- 修复 SYSTEM / TrustedInstaller 提权始终失败的问题：原实现把空字符串当作 exe 路径。现在自动解析当前模块路径并传入 `--elevated`。
- 提权成功后退出原进程，避免同时存在两个窗口；失败时显示具体错误并恢复下拉框。
- 修复 TrustedInstaller 服务启动失败时的忙等死循环，改为带 20 秒超时的轮询。
- 修复 TrustedInstaller 识别：同时检查 `TokenUser` 与 `TokenGroups` 中的 TI SID，不再误判为 Admin。
- 修复 `AdjustTokenPrivileges` 使用过期 `GetLastError` 判断结果的问题。
- 修复 `winlogon.exe` 枚举中 `pUserSid` 为空时的潜在崩溃。
- 启动提权进程不再使用 `CREATE_NEW_CONSOLE`，避免 GUI 程序额外弹出控制台窗口。
- 移除 `std::format` 依赖，改用 `std::to_wstring`。

#### GUI（[src/gui.cpp](src/gui.cpp)、[src/gui.h](src/gui.h)）
- 扫描/清理过程中按钮改为 **Cancel** 并保持可用，支持真正的协作式取消。
- 提权切换（Admin → SYSTEM / TrustedInstaller）时传递当前窗口位置、大小与最大化状态，新实例在原位置显示，不再跳到屏幕其他位置。
- 首次打开时窗口居中显示在鼠标所在显示器的工作区。
- 修复 Clean 按钮清理结束后仍停留在 "Cleaning..." 的问题。
- 取消后丢弃队列中残留的进度消息，避免旧状态覆盖 "cancelled" 提示。
- 修复 `Select All` 使用过期内部状态的问题，改为读取复选框实际状态。
- 列表重建期间抑制 `LVN_ITEMCHANGED`，避免控件中间状态覆盖扫描结果。
- 高 DPI 下窗口初始尺寸、边距、按钮、状态栏、列宽全部按 DPI 缩放；启动时读取实际窗口 DPI。
- `DefWindowProc` 默认分支改用传入的 `HWND`，不再使用成员变量。
- 清理确认框列出高风险/系统设置类类别；完成提示包含 skipped 数量。
- 缓存清理总量，避免每条进度消息都遍历并加锁全部扫描结果。
- 修正零大小但需执行系统操作的类别（DNS/事件日志/崩溃转储设置等）被错误禁用的问题。

#### 构建与配置（[CMakeLists.txt](CMakeLists.txt)、[resources/app.manifest](resources/app.manifest)、[src/main.cpp](src/main.cpp)）
- 修复 `app.manifest` 从未嵌入 exe 的问题：longPathAware、PerMonitorV2、SegmentHeap、supportedOS 之前全部缺失。
- 清单改为 `asInvoker` 以避免与链接器生成的 UAC 片段合并冲突；启动后仍由 `main.cpp` 调用 `ShellExecuteEx("runas")` 主动请求管理员权限。
- Release 配置不再覆盖 CMake 默认的 `/MD /O2 /DNDEBUG`，改为追加 `/GL /GF /Gy` 与 `/LTCG`。
- 移除与清单重复的 `VS_DPI_AWARE` 属性。
- `main.cpp` 将 SYSTEM / TrustedInstaller 令牌也视为已提权，避免重复触发 UAC。
- `ExpandPath` / `GetEnvVar` 改为动态长度缓冲，支持超过 `MAX_PATH` 的路径。
- `CreateProcessW` 使用可写的 `std::wstring::data()` 缓冲区。
- 清除事件日志前启用 `SeSecurityPrivilege`，使安全日志也可被清除。

### 变更与增强

- 新增应用图标：咖啡色渐变背景 + `JCleaner` 字标，提供 16/32/64/128 四种尺寸（小尺寸使用 J 字标），已嵌入 exe、窗口和任务栏；生成脚本位于 [tools/make_icon.py](tools/make_icon.py)。
- 新增 [src/category_paths.h](src/category_paths.h) / [src/category_paths.cpp](src/category_paths.cpp)：扫描与清理共用同一份类别路径表，消除约 500 行重复代码和两处漂移风险。
- 类别内路径按大小写不敏感去重，修复 `%TEMP%` 与 `%LOCALAPPDATA%\Temp` 指向同一目录时大小翻倍的问题。
- 系统级路径改用 `%ProgramData%` / `%SystemDrive%` 展开，不再硬编码 `C:\`。
- 新增 NVIDIA `DXCache`、`D3DSCache` 着色器缓存路径。
- Recent Documents 仅清理 Recent 根目录下的 `*.lnk`，与 Quick Access History 的跳转列表不再重复统计。
- Store App Cache 枚举时排除 Windows Terminal 包，Terminal 缓存补充 `TempState`，消除交叉重复。
- Visual Studio 缓存不再重复包含 NuGet 缓存（由 NuGet Cache 类别单独负责）。
- README 同步更新：C++23、取消能力、统计口径、DPI 缩放、统一路径表、清单与提权说明。

### 行为变化说明

- 清理统计口径变为“实际删除成功”，因此显示的释放量可能低于旧版本。
- 扫描结果为 0 的文件类类别不会执行清理，减少无意义的服务重启。
- Claude Code / Codex CLI 历史记录默认不勾选；CrashDumpSettings 默认不勾选。
- Recent Documents 不再删除 Quick Access 的跳转列表目录。
- 双击启动仍会自动弹出 UAC，但方式改为进程内主动请求。

### 验证

- `cmake -G "Visual Studio 18 2026" -A x64` 配置成功。
- `Release` 与 `Debug` x64 构建均通过。
- 使用 `mt.exe` 提取 exe 内嵌清单，确认 PerMonitorV2、longPathAware、SegmentHeap、supportedOS 已生效。
- 独立测试程序验证：
  - 95 个类别全部参与扫描，进度回调 95 次；
  - 类别名称、描述、风险等级无缺失；
  - 抽检类别路径无重复；
  - Qoder Cache 能正确扫描到（本机约 37 MB）；
  - UserTemp 去重后仅保留 1 条路径。
- 未执行 GUI 交互点测（需交互式 UAC），未创建提交或推送。
