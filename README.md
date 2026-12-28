# smenu · Linux 交互式任务调度控制台

基于 [p-gen/smenu 1.6.0](https://github.com/p-gen/smenu/tree/b510a7cab05123b6a50f2093f09078be5c64b347) 的终端任务控制台。原版 `./smenu` 负责显示菜单并返回选项，新增的 **`./tasks` 采用 54 列 360° 全包边圆角三格卡片 + 显性 5 按钮工具栏**，纯方向键即可操作全部功能，底层支持最多 **3 个任务并发运行** 与 `/proc/<pid>/status` 实时监控。

## 目录导航

| 路径 | 内容 |
| --- | --- |
| [src/tasks.c](src/tasks.c) | 课程控制台，包含任务调度、进程控制、管道与日志 |
| [docs/验收与答辩.md](docs/验收与答辩.md) | 现场演示步骤和源码讲解 |
| [upstream/](upstream/) | 原版 smenu 源码、文档、示例、测试和构建工具 |
| `build/` | 编译时生成的配置和目标文件 |
| `local/` | 虚拟机本地依赖和演示资料，仅本机使用 |

在项目根目录运行 `make` 生成 `./tasks` 和 `./smenu`。历史记录保存在 `tasks.log`。运行 `make clean` 可清理构建目录和两个程序，保留日志与本地资料。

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

只改 `src/tasks.c` 时运行 `make tasks && ./tasks`。

## 界面与操作

建议使用至少 60 列、28 行的深色 UTF-8 终端。

- 按 2 每秒 ping 本机 127.0.0.1，共 60 次，显示往返延迟。按 3 每两秒统计当前目录的顶层条目数和净增减，共 60 次。原来的 df 和 free 可按 C 再回车选择。
- **3 张任务卡片**（默认：**定时报时** / **回环测速** / **目录监控**）：选中时整圈边框高亮（360° 全包边），居中标题沿用原版风格。空闲时保持 5 行简洁比例；运行或暂停时多 1 行紧凑信息：`PID:xxx  S (sleeping)  00:08  内存:1.4M`。
- **底部 5 按钮工具栏**：`L 日志`、`C 拓展(smenu)`、`N 并发报时`、`X 清空`、`Q 退出`。按 `↑↓` 可在卡片与工具栏间自由切换，`←→` 选按钮、`Enter` 直接触发全部功能。
- **零命令行门槛的 `C 拓展(smenu)`**：进入后**直接按回车**即可用原版 `./smenu` 菜单点选内置常用命令（含 `ls -l upstream/smenu.c missing-demo.txt` 双输出示例）；手动输入自定义命令仅作拓展保留。
- **实时输出区**：底部显示最近 **4 行**输出，双管道按行标注 `[标准输出]` / `[错误输出]`。

| 按键 | 作用 |
| --- | --- |
| `↑` / `↓` | 在 3 张卡片与底部工具栏间切换 |
| `←` / `→` | 切换当前卡片的 `P 暂停 / R 继续 / K 终止` 或工具栏 5 按钮 |
| `Enter` | 空闲/结束卡片启动任务；运行中卡片或工具栏执行高亮按钮 |
| `1` / `2` / `3` / `n` | 快捷提交预设任务（`n` 直接异步多开一个定时报时） |
| `p` / `r` / `k` | 直接暂停、恢复、终止当前选中任务 |
| `c` | 空闲时打开原版 `./smenu` 拓展命令菜单（直接回车用内置菜单） |
| `l` | 空闲时查看 `tasks.log`（支持精确 PID 或任务名筛选） |
| `x` | 清空已结束任务槽，恢复默认卡片 |
| `q` / `Ctrl+C` | 清理全部受管任务、恢复终端回显并退出 |

## 运行原理

1. **固定槽位与 `poll()` 主循环**：`struct Task tasks[3]` 保存 PID、PGID、双管道、`CLOCK_MONOTONIC` 起点与 `/proc` 指标，`run_dashboard()` 同时监听键盘与最多 6 条管道。
2. **双管道按行标注与 FD 隔离**：`stdout`/`stderr` 分开建管道并设 `FD_CLOEXEC`，子进程关闭其他槽位读端；`drain_stream()` 维护 `at_line_start`，防止 `read()` 分块把标签插在半行中间，日志带 `[PID=xxx]` 前缀。
3. **`SIGCHLD` + `WNOHANG` 回收**：`on_child()` 仅置标志，`reap_children()` 循环 `waitpid(-1, &status, WNOHANG)` 回收；必须等**已回收且双管道 EOF** 才定稿状态并释放槽位。
4. **`/proc` 实时监控**：每 500ms 读取活跃任务主进程 `/proc/<pid>/status` 的 `State` 与 `VmRSS`。
5. **安全退出**：`atexit()` + `SIGINT`/`SIGTERM` 恢复终端，退出前向受管进程组发 `SIGTERM`+`SIGCONT` 并排空管道，1 秒后对未退出者补发 `SIGKILL`。

项目沿用 [Mozilla Public License 2.0](https://github.com/p-gen/smenu/blob/master/LICENSE)。
