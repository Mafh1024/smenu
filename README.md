# smenu · Linux 多任务并发调度控制台

基于 [p-gen/smenu 1.6.0](https://github.com/p-gen/smenu/tree/b510a7cab05123b6a50f2093f09078be5c64b347) 的交互式终端任务调度控制台。原版 `./smenu` 负责显示终端菜单并返回选中命令，新增的 **`./tasks` 是多任务并发调度入口**，最多同时管理 **3 个任务**，并实时展示任务主进程的 `/proc/<pid>/status` 内核状态与常驻内存。

## 快速开始

虚拟机 `~/smenu` 中已编译好当前版本时，打开终端运行：

```bash
cd ~/smenu && ./tasks
```

首次在 Ubuntu 上使用，先安装依赖并编译：

```bash
sudo apt update
sudo apt install -y git build-essential libncurses-dev
git clone https://github.com/Mafh1024/smenu.git
cd smenu
./build.sh && make tasks
./tasks
```

请在项目根目录启动，控制台会从当前目录调用 `./smenu` 并读写 `tasks.log`。只修改了 `tasks.c` 时运行 `make tasks && ./tasks` 即可（不要运行 `make -B`，否则会触发原版构建工具 `aclocal-1.16` 缺失）。

## 看板布局与快捷键

建议使用至少 **80 列、30 行**的深色 UTF-8 终端。画面分为三张任务卡片、顶部提示栏和底部「最近实时输出」滚动区。每张卡片展示：

- 槽位编号、任务名、运行状态、主进程 `PID` 与错误输出行数 `ERR`
- 主进程 `/proc/<pid>/status` 中的 `State`（内核状态）、单调时钟耗时、`VmRSS`（常驻内存）
- 最近一行输出（双管道按行标注 `[标准输出]` / `[错误输出]`）
- 三个独立操作按钮：`[P 暂停]`、`[R 继续]`、`[K 终止]`

| 按键 | 功能 |
| --- | --- |
| `1` | 提交「定时报时」（空闲时可自定义间隔与次数；运行中直接按默认 2 秒 × 30 次异步提交） |
| `2` | 异步提交「磁盘空间」（`df -h .`） |
| `3` | 异步提交「内存状态」（`free -h`） |
| `c` | 空闲时调用原版 `./smenu` 选择自定义命令（多个命令用英文逗号分隔，如 `pwd,ls -l,df -h`） |
| `l` | 空闲时查看 `tasks.log` 历史记录（支持按精确 PID 或任务名筛选） |
| `↑` / `↓` | 在 3 个任务槽之间切换焦点 |
| `←` / `→` + `Enter` | 选择当前任务卡片的暂停 / 继续 / 终止按钮并确认 |
| `p` / `r` / `k` | 直接暂停、恢复或终止当前选中的任务（无需回车） |
| `x` | 清空已完成/失败/已终止的任务槽 |
| `q` / `Ctrl+C` | 清理本控制台管理的全部任务进程组、恢复终端回显并退出 |

> **为什么运行期间限制进入 `c` / `l`？** 原版 `./smenu` 和日志筛选都是阻塞交互，若在任务运行时切入它们，会导致后台任务管道暂时无人读取。本轮采用空闲时使用 `smenu` 选命令和查日志，运行期间用 `1/2/3` 异步提交预设任务，确保并发管道持续排空。

## 并发与监控原理

1. **固定任务槽与统一 `poll()` 主循环**：`struct Task tasks[3]` 保存每个任务的 `PID`、`PGID`、双管道及行缓冲状态、单调时钟起点与 `/proc` 指标。`run_dashboard()` 用一个 `poll()` 同时监听键盘与最多 6 条管道读端，运行期不再被单个任务阻塞。
2. **双管道按行标注与 FD 隔离**：父进程为每个任务创建 `stdout`/`stderr` 两条独立匿名管道并设 `FD_CLOEXEC`，子进程 `fork()` 后立即关闭其他任务槽的读端，避免内置任务长期持有他人管道。`drain_stream()` 逐行维护 `at_line_start` 状态，避免 `read()` 分块导致 `[标准输出]` / `[错误输出]` 标签插在半行中间，日志同步写入 `[PID=xxx]` 前缀以防并发串台。
3. **`SIGCHLD` + `WNOHANG` 循环回收**：信号处理器只设置 `sigchld_flag`，主循环调用 `while (waitpid(-1, &status, WNOHANG) > 0)` 一次性收完同时退出的多个子进程。只有当**子进程已回收且双管道均读到 EOF** 时，任务才定稿状态并开放槽位复用。
4. **`/proc` 实时看板**：每 500ms 读取活跃任务主进程的 `/proc/<pid>/status` 提取 `State` 与 `VmRSS`，耗时使用 `CLOCK_MONOTONIC` 计算；进程退出后定格为「已完成」「执行失败」或「已终止」。
5. **安全退出与终端恢复**：通过 `atexit()` 兜底及 `SIGINT`/`SIGTERM` 处理恢复终端属性；退出前对受管进程组先发 `SIGTERM`+`SIGCONT` 并排空管道，超过 1 秒仍未退出的再发 `SIGKILL` 强制回收，绝不向已回收或复用的 PID 发信号。

## 相关文件

- `tasks.c` · 多任务并发调度、`/proc` 监控、双管道按行标注、进程组控制与回收
- `smenu.c` · 原版终端菜单交互与按键处理（未做功能修改）
- [验收与答辩.md](验收与答辩.md) · 30 秒演示步骤、两人分工与答辩 Q&A
- [原版使用说明](https://github.com/p-gen/smenu/blob/master/README.rst) · smenu 独立用法

项目沿用 [Mozilla Public License 2.0](https://github.com/p-gen/smenu/blob/master/LICENSE)。
