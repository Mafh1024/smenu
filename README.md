# smenu · Linux 交互式任务调度控制台

基于 [p-gen/smenu 1.6.0](https://github.com/p-gen/smenu/tree/b510a7cab05123b6a50f2093f09078be5c64b347) 的终端任务控制台。原版 `./smenu` 负责显示菜单并返回选项，新增的 **`./tasks` 沿用原版 42 列紧凑三格卡片**，底层支持最多 **3 个任务并发运行**，并在卡片内用 1 行精简展示主进程的 `/proc/<pid>/status` 状态、耗时与内存。

## 快速开始

```bash
cd ~/smenu && ./tasks
```

首次在 Ubuntu 上使用：

```bash
sudo apt update && sudo apt install -y git build-essential libncurses-dev
git clone https://github.com/Mafh1024/smenu.git
cd smenu && ./build.sh && make tasks && ./tasks
```

只改 `tasks.c` 时运行 `make tasks && ./tasks`（不要用 `make -B`，会触发原版构建工具 `aclocal-1.16` 缺失）。

## 操作方式

建议使用至少 50 列、26 行的深色 UTF-8 终端。空闲时是三张原版卡片：**定时报时**、**磁盘空间**、**内存状态**。

- 卡片运行或暂停时，内部只多 1 行紧凑信息：`PID  State  MM:SS  RSS`（例如 `243240  T (stopped)  00:04  1.3M`）。
- 底部只在有输出时显示最近 **3 行**实时输出（双管道按行标注 `[标准输出]` / `[错误输出]`）。

| 按键 | 作用 |
| --- | --- |
| `↑` / `↓` | 切换卡片（任务槽） |
| `Enter` | 空闲/已结束卡片直接启动；运行中卡片确认当前高亮按钮 |
| `1` / `2` / `3` | 直接提交对应预设任务（对应槽位在跑时自动借用其他槽位并发） |
| `←` / `→` | 在 `P 暂停` / `R 继续` / `K 终止` 按钮间切换 |
| `p` / `r` / `k` | 直接暂停、恢复、终止当前选中任务 |
| `c` | 空闲时调用原版 `./smenu` 选自定义命令（英文逗号分隔） |
| `l` | 空闲时查看 `tasks.log`（支持按精确 PID 或任务名筛选） |
| `x` | 清空已结束任务槽，恢复默认卡片 |
| `q` / `Ctrl+C` | 清理全部受管任务、恢复终端回显并退出 |

## 运行原理

1. **固定槽位与 `poll()` 主循环**：`struct Task tasks[3]` 保存 PID、PGID、双管道、`CLOCK_MONOTONIC` 起点与 `/proc` 指标，`run_dashboard()` 同时监听键盘与最多 6 条管道。
2. **双管道按行标注与 FD 隔离**：`stdout`/`stderr` 分开建管道并设 `FD_CLOEXEC`，子进程关闭其他槽位读端；`drain_stream()` 维护 `at_line_start`，防止 `read()` 分块把标签插在半行中间，日志带 `[PID=xxx]` 前缀。
3. **`SIGCHLD` + `WNOHANG` 回收**：`on_child()` 仅置标志，`reap_children()` 循环 `waitpid(-1, &status, WNOHANG)` 回收；必须等**已回收且双管道 EOF** 才定稿状态并释放槽位。
4. **`/proc` 实时监控**：每 500ms 读取活跃任务主进程 `/proc/<pid>/status` 的 `State` 与 `VmRSS`。
5. **安全退出**：`atexit()` + `SIGINT`/`SIGTERM` 恢复终端，退出前向受管进程组发 `SIGTERM`+`SIGCONT` 并排空管道，1 秒后对未退出者补发 `SIGKILL`。

项目沿用 [Mozilla Public License 2.0](https://github.com/p-gen/smenu/blob/master/LICENSE)。
