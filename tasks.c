#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* 候选项由管道送给原版 smenu。它自己去 /dev/tty 读按键，
 * 所以这里只会读到选中的文字，取第一个字符就知道选了哪行。 */
static int menu(void)
{
    puts("\n任务控制台  |  ↑ ↓ 选择，回车提交，q 退出");
    FILE *fp = popen("printf '%s\\n' '1.定时报时（每2秒）' '2.磁盘空间（3秒后）' "
                     "'3.检查文件（含缺失文件）' '4.查看任务日志' '0.退出' | ./smenu -l -d", "r");
    if (!fp) {
        perror("打开菜单");
        exit(1);
    }
    int choice = fgetc(fp);
    pclose(fp);
    return choice;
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
                fwrite(buf, 1, n, stdout);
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
            char line[64];
            if (!fgets(line, sizeof line, stdin) || line[0] == 'k') {
                terminate_task(pid);
                fds[1].fd = -1;
            } else if (line[0] == 'p') {
                if (kill(pid, SIGSTOP) == 0)
                    puts("已暂停，输入 r 继续或 k 终止。");
            } else if (line[0] == 'r') {
                if (kill(pid, SIGCONT) == 0)
                    puts("已继续。");
            } else {
                puts("请输入 p、r 或 k，然后回车。");
            }
        }
    }
    close(output);
}

int main(void)
{
    setbuf(stdout, NULL);
    struct sigaction sa = {.sa_handler = on_child, .sa_flags = SA_NOCLDSTOP | SA_RESTART};
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGCHLD, &sa, NULL) < 0) {
        perror("sigaction");
        return 1;
    }
    int choice;
    while ((choice = menu()) >= '1' && choice <= '4') {
        if (choice == '4') {
            show_log();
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
        puts("p 暂停  |  r 继续  |  k 终止  （输入字母后回车）");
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
    }
    return 0;
}
