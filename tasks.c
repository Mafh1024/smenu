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
                     "'3.检查文件（含缺失文件）' '0.退出' | ./smenu -l -d", "r");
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
    while ((choice = menu()) >= '1' && choice <= '3') {
        /* 子进程负责等时间、跑任务。父进程留在终端管理它。 */
        finished = 0;
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            continue;
        }
        if (pid == 0) {
            run_task(choice);
            _exit(0);
        }
        printf("已提交任务 %c  子进程 PID=%d\n", choice, pid);
        puts("输入 k 回车终止，任务结束后自动返回菜单。");
        struct pollfd input = {STDIN_FILENO, POLLIN, 0};
        while (!finished) {
            /* 等待键盘时也能被 SIGCHLD 唤醒。超时可防止信号恰好在
             * 进入 poll 之前到达，造成父进程一直等按键。 */
            int n = poll(&input, 1, 200);
            if (n < 0 && errno == EINTR)
                continue;
            if (n != 0) {
                char line[64];
                if (n < 0 || !fgets(line, sizeof line, stdin) || line[0] == 'k')
                    kill(pid, SIGTERM);
            }
        }
        int status;
        if (waitpid(pid, &status, 0) == -1)
            perror("waitpid");
        else if (WIFEXITED(status))
            printf("任务结束，退出码 %d\n", WEXITSTATUS(status));
        else
            printf("任务已终止，信号 %d\n", WTERMSIG(status));
    }
    return 0;
}
