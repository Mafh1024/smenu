#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <termios.h>
#include <string.h>

#define CYAN "\033[1;96m"
#define DIM  "\033[37m"
#define END  "\033[0m"
#define HOT  "\033[1;30;106m"

static struct termios normal;
static int selected = 1;
static const char *titles[] = {"命令选择", "定时报时", "磁盘空间", "检查文件", "任务日志"};

/* 菜单和任务控制只读一个键。输入命令前恢复终端的整行编辑功能。 */
static void keyboard(int direct)
{
    struct termios mode = normal;
    if (direct) {
        mode.c_lflag &= ~(ICANON | ECHO | ISIG);
        mode.c_cc[VMIN] = 1;
        mode.c_cc[VTIME] = 0;
    }
    tcsetattr(0, TCSANOW, &mode);
}

static int key(void)
{
    unsigned char ch;
    if (read(0, &ch, 1) != 1)
        return 'q';
    if (ch == 3)  /* Ctrl+C 也走正常退出流程，恢复回显。 */
        return 'q';
    if (ch != 27)
        return ch;
    /* 方向键通常依次发出 ESC、[、方向码。 */
    struct pollfd in = {0, POLLIN, 0};
    for (int i = 0; i < 2; i++)
        if (poll(&in, 1, 80) <= 0 || read(0, &ch, 1) != 1)
            return 0;
    return 256 + ch;
}

static void card(int i, int action, int paused)
{
    const char *hint[] = {"", "每 2 秒一次", "延时 3 秒", "输出与报错"};
    const char *buttons[] = {" p 暂停 ", " r 继续 ", " k 终止 "};
    const char *edge = i == selected ? CYAN : "\033[90m";
    printf("%s  ╭────────────────────────────────────────╮\n", edge);
    printf("  │  %s %s " END "   %s%s\033[44G%s│\n",
           i == selected ? HOT : DIM, titles[i], DIM,
           action < 0 ? hint[i] : paused ? "已暂停" : "运行中", edge);
    printf("  ├─────────────┬────────────┬─────────────┤\n  │");
    for (int j = 0; j < 3; j++) {
        const char *color = action == j ? HOT : j == 2 ? "\033[91m" : DIM;
        printf("  %s%s" END "%s%s│", color, buttons[j], j == 1 ? "  " : "   ", edge);
    }
    puts("\n  ╰────────────────────────────────────────╯" END);
}

/* 只把候选文字交给 smenu，回车确定后才让 shell 执行所选行。 */
static void commands(void)
{
    char line[1024], choice[1024];
    puts(CYAN "\n  命令选择" END "   输入 pwd ls whoami，带参数用逗号分隔");
    printf("  例如  ls -l,df -h,pwd   |   空行返回\n  > ");
    if (!fgets(line, sizeof line, stdin) || line[0] == '\n')
        return;
    if (!strchr(line, '\n')) {
        int c;
        while ((c = getchar()) != '\n' && c != EOF) {}
        puts("命令过长，已取消。");
        return;
    }
    char sep = strchr(line, ',') ? ',' : ' ';
    for (char *p = line; *p; p++)
        if (*p == sep)
            *p = '\n';
    setenv("SMENU_ITEMS", line, 1);
    FILE *fp = popen("printf '%s' \"$SMENU_ITEMS\" | ./smenu -W '\n' -l -d", "r");
    unsetenv("SMENU_ITEMS");
    if (!fp) {
        perror("smenu");
        return;
    }
    int picked = fgets(choice, sizeof choice, fp) != NULL;
    if (pclose(fp) == 0 && picked) {
        printf(CYAN "  $ %s\n" END, choice);
        if (system(choice) == -1) perror("system");
    }
}

static int menu(void)
{
    keyboard(1);
    for (;;) {
        printf("\033[2J\033[H" CYAN "  smenu" END "   /   Linux 任务控制台\n\n");
        printf("  01   原版菜单    %s 命令选择 " END "\n\n", selected == 0 ? HOT : DIM);
        puts("  02   定时任务");
        for (int i = 1; i <= 3; i++)
            card(i, -1, 0);
        printf("\n  %s l 任务日志 " END "    ↑↓ 选择   Enter 打开   q 退出\n",
               selected == 4 ? HOT : DIM);
        int c = key();
        if (c == 256 + 'A')
            selected = (selected + 4) % 5;
        else if (c == 256 + 'B')
            selected = (selected + 1) % 5;
        else if (c == 'q' || c == '0')
            return 0;
        else if (c == 'l' || c == '4')
            return '4';
        else if (c >= '1' && c <= '3') {
            selected = c - '0';
            return c;
        } else if (c == '\n')
            return '0' + selected;
    }
}

static void run_task(int choice)
{
    if (choice == '1') {
        for (int i = 1; i <= 30; i++) {
            sleep(2);
            time_t now = time(NULL);
            char clock[16];
            strftime(clock, sizeof clock, "%H:%M:%S", localtime(&now));
            printf("第 %d 次报时  %s\n", i, clock);
        }
        return;
    }
    if (choice == '2') {
        sleep(3);
        execlp("df", "df", "-h", ".", (char *)NULL);
    } else {
        /* 同时查一个存在和一个不存在的文件，方便观察两种输出。 */
        execlp("ls", "ls", "-l", "smenu.c", "missing-demo.txt", (char *)NULL);
    }
    perror("执行命令");
    exit(1);
}

/* 信号处理时只记一件事，稍后由父进程在主流程里回收。 */
static volatile sig_atomic_t finished;

static void on_child(int sig)
{
    (void)sig;
    finished = 1;
}

static void show_log(void)
{
    FILE *file = fopen("tasks.log", "r");
    if (!file) {
        if (errno == ENOENT)
            puts("还没有任务记录。");
        else
            perror("读取日志");
        return;
    }
    puts("── 历史记录 tasks.log ──");
    char line[1024];
    while (fgets(line, sizeof line, file))
        fputs(line, stdout);
    fclose(file);
}

/* 停着的进程要先收到终止请求，再唤醒它去处理，避免一直等。 */
static void terminate_task(pid_t pid)
{
    kill(pid, SIGTERM);
    kill(pid, SIGCONT);
}

static void monitor(pid_t pid, int output, FILE *logfile)
{
    /* 同时等管道和键盘。子进程退出时，最后几行可能还在管道里，
     * 所以既要收到 SIGCHLD，也要一直读到 EOF。 */
    struct pollfd fds[] = {{output, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}};
    int action = 0, paused = 0;
    keyboard(1);
    card(selected, action, paused);
    while (!finished || fds[0].fd >= 0) {
        if (poll(fds, 2, 200) < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            terminate_task(pid);
            break;
        }
        if (fds[0].revents) {
            char buf[1024];
            ssize_t n = read(output, buf, sizeof buf);
            if (n > 0) {
                /* 一次 read 可能只读到半行，按实际字节数写两份。 */
                /* 输出插在卡片上方，操作栏始终留在最新一行下面。 */
                printf("\033[5A\033[J");
                fwrite(buf, 1, n, stdout);
                if (buf[n - 1] != '\n')
                    putchar('\n');
                card(selected, action, paused);
                if (logfile) {
                    fwrite(buf, 1, n, logfile);
                    fflush(logfile);
                }
            } else if (n == 0 || errno != EINTR) {
                if (n < 0)
                    perror("read");
                fds[0].fd = -1;
            }
        }
        if (!finished && fds[1].revents) {
            int c = key();
            if (c == 256 + 'C' || c == 256 + 'D')
                action = (action + (c == 256 + 'C' ? 1 : 2)) % 3;
            else {
                if (c == '\n')
                    c = "prk"[action];
                if (c == 'k' || c == 'q') {
                    terminate_task(pid);
                    fds[1].fd = -1;
                    continue;
                }
                if (c != 'p' && c != 'r')
                    continue;
                paused = c == 'p';
                kill(pid, paused ? SIGSTOP : SIGCONT);
                action = paused ? 1 : 0;
            }
            printf("\033[5A");
            card(selected, action, paused);
        }
    }
    keyboard(0);
    close(output);
}

int main(void)
{
    if (tcgetattr(0, &normal) < 0)
        return 1;
    setbuf(stdout, NULL);
    setbuf(stdin, NULL);
    struct sigaction sa = {.sa_handler = on_child, .sa_flags = SA_NOCLDSTOP | SA_RESTART};
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGCHLD, &sa, NULL) < 0) {
        perror("sigaction");
        return 1;
    }
    int choice;
    for (;;) {
        choice = menu();
        keyboard(0);
        printf("\033[2J\033[H");
        if (!choice)
            break;
        if (choice == '0' || choice == '4') {
            if (choice == '0')
                commands();
            else
                show_log();
            printf("\n  回车返回菜单 ");
            getchar();
            continue;
        }
        /* 子进程负责等时间、跑任务。父进程留在终端管理它。 */
        int fd[2];
        if (pipe(fd) < 0) {
            perror("pipe");
            continue;
        }
        finished = 0;
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            close(fd[0]);
            close(fd[1]);
            continue;
        }
        if (pid == 0) {
            /* 子进程只写。把 1 和 2 都接到写端，连 ls 的报错也能收到。 */
            close(fd[0]);
            if (dup2(fd[1], STDOUT_FILENO) < 0 || dup2(fd[1], STDERR_FILENO) < 0) {
                perror("dup2");
                _exit(1);
            }
            close(fd[1]);
            run_task(choice);
            _exit(0);
        }
        /* 父进程只读。如果这里不关写端，读完数据后还会等不到 EOF。 */
        close(fd[1]);
        printf("已提交任务 %c  子进程 PID=%d\n", choice, pid);
        puts("  ← → 选择操作，回车确认  |  p / r / k 直接操作");
        puts("── 管道回显（stdout + stderr）──");
        /* 追加写入，重新启动控制台也能看到以前的任务。 */
        FILE *logfile = fopen("tasks.log", "a");
        if (logfile) {
            time_t now = time(NULL);
            fprintf(logfile, "\n任务 %c  PID=%d  %s", choice, pid, ctime(&now));
            fflush(logfile);
        } else {
            perror("写入日志");
        }
        /* Ctrl+C 由任务处理，父进程留下来读完输出并回收它。 */
        signal(SIGINT, SIG_IGN);
        monitor(pid, fd[0], logfile);
        signal(SIGINT, SIG_DFL);
        int status;
        char result[80];
        if (waitpid(pid, &status, 0) == -1)
            snprintf(result, sizeof result, "回收子进程失败");
        else if (WIFEXITED(status))
            snprintf(result, sizeof result, "任务结束，退出码 %d", WEXITSTATUS(status));
        else
            snprintf(result, sizeof result, "任务已终止，信号 %d", WTERMSIG(status));
        puts(result);
        if (logfile) {
            fprintf(logfile, "%s\n", result);
            if (ferror(logfile))
                perror("保存日志");
            if (fclose(logfile) != 0)
                perror("关闭日志");
        }
        printf("\n  回车返回菜单 ");
        getchar();
    }
    return 0;
}
