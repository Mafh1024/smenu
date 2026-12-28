# smenu · Linux 交互式任务调度控制台

在终端里选一个任务，按回车启动。任务在子进程中运行，控制台实时显示输出。你可以随时暂停、继续或终止任务，退出后也能查到执行记录。

本项目基于 [p-gen/smenu 1.6.0](https://github.com/p-gen/smenu/tree/b510a7cab05123b6a50f2093f09078be5c64b347)。原版 `./smenu` 负责显示菜单并返回选项，新增的 **`./tasks` 是任务控制台入口**。每个控制台一次管理一个任务。

## 快速开始

已在主目录下编译好项目时，打开 Linux 终端运行下面的命令。

```bash
cd ~/smenu && ./tasks
```

首次在 Ubuntu 上使用，先安装依赖并编译两个程序。

```bash
sudo apt update
sudo apt install -y git build-essential libncurses-dev
git clone https://github.com/Mafh1024/smenu.git
cd smenu
./build.sh && make tasks
./tasks
```

请在项目根目录启动，控制台会从当前目录调用 `./smenu` 并读写 `tasks.log`。只修改了 `tasks.c` 时，运行 `make tasks && ./tasks` 即可。

## 试一次暂停和继续

用 **↑ / ↓** 选择菜单项，按 **Enter** 提交。先选第一项「定时报时」，记下屏幕上的子进程 PID。

| 操作 | 可以看到什么 |
| --- | --- |
| 等待 4 秒左右 | 屏幕依次显示第 1 次、第 2 次报时 |
| 输入 `p` 并回车 | 提示已暂停，报时停止 |
| 输入 `r` 并回车 | 从上次的序号接着报时 |
| 输入 `k` 并回车 | 显示终止信号 15，自动返回菜单 |
| 选择「查看任务日志」 | 按 PID 找到这次报时的输出和终止记录 |

在菜单中按 **q** 或选择「退出」即可关闭控制台。

## 菜单功能

| 菜单项 | 执行内容 |
| --- | --- |
| 1. 定时报时 | 每 2 秒输出一次当前时间，累计 30 次后自动结束 |
| 2. 磁盘空间 | 延时 3 秒执行 `df -h .`，查看当前目录所在文件系统的剩余空间 |
| 3. 检查文件 | 用 `ls -l` 同时查询 `smenu.c` 和 `missing-demo.txt`，演示正常输出和错误输出 |
| 4. 查看任务日志 | 读取历次任务的编号、PID、启动时间、输出和退出状态 |

**为什么文件检查会显示退出码 2？** 仓库里特意没有提供 `missing-demo.txt`。正常情况下，你会同时看到 `smenu.c` 的文件信息和另一个文件的缺失提示。这两条信息分别来自标准输出和标准错误，都会写入日志。

日志采用追加方式保存。退出控制台后，也可以在项目目录里查看最近 20 行。

```bash
tail -n 20 tasks.log
```

## 运行原理

1. **选择任务**　`menu()` 把候选项交给原版 smenu。smenu 通过 `/dev/tty` 读取按键，把选中的文字写到标准输出，控制台读取首字符来确定任务。
2. **启动子进程**　父进程先调用 `pipe()` 创建管道，再调用 `fork()`。子进程继承管道，用 `dup2()` 把标准输出和标准错误接到同一个写端，然后执行任务。
3. **回显与控制**　父进程用 `poll()` 同时等待管道和键盘输入。收到数据就显示并写入日志，收到 `p`、`r`、`k` 就向子进程发送相应信号。两路输出合并后按读取顺序保存，不另加来源标签。
4. **回收子进程**　子进程退出时，`SIGCHLD` 处理函数设置结束标志。父进程把管道中剩余的数据读完，再调用 `waitpid()` 取得退出状态并回收子进程。

## 源码与文档

- [tasks.c](https://github.com/Mafh1024/smenu/blob/master/tasks.c) · 任务绑定、定时执行、管道通信、信号控制与日志
- [smenu.c](https://github.com/Mafh1024/smenu/blob/master/smenu.c) · 原版终端交互、菜单绘制与按键处理
- [验收与答辩](验收与答辩.md) · 演示步骤、源码位置和进程状态检查
- [原版使用说明](https://github.com/Mafh1024/smenu/blob/master/README.rst) · smenu 的独立用法与命令行参数

项目沿用 [Mozilla Public License 2.0](https://github.com/Mafh1024/smenu/blob/master/LICENSE)。
