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
#define YELLOW "\033[1;93m"
#define GREEN "\033[1;92m"
#define RED "\033[1;91m"

static struct termios normal;
static int selected = 1;
static const char *titles[] = {"", "定时报时", "磁盘空间", "内存状态", "任务日志"};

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
    if (ch == '\r')
        return '\n';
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
    const char *buttons[] = {"P 暂停", "R 继续", "K 终止"};
    const char *colors[] = {YELLOW, GREEN, RED};
    const char *padding[] = {"     ", "    ", "     "};
    const char *edge = i == selected ? CYAN : "\033[90m";
    printf("%s  ╭────────────────────────────────────────╮\n", edge);
    printf("  │                %s%s%s", i == selected ? HOT : DIM, titles[i], END);
    if (action >= 0)
        printf("\033[34G%s%s%s", DIM, paused ? "已暂停" : "运行中", END);
    printf("\033[44G%s│\n", edge);
    printf("  ├─────────────┬────────────┬─────────────┤\n  │");
    for (int j = 0; j < 3; j++) {
        printf("  %s%s%s%s%s│", colors[j], action == j ? "\033[7m" : "",
               buttons[j], END, padding[j]);
    }
    printf("\n  ╰────────────────────────────────────────╯%s\n", END);
}

/* 只选择命令文本，实际执行交给下面统一的任务进程管理流程。 */
static int commands(char *selected_command, size_t size)
{
    char line[1024], choice[1024];
    puts(CYAN "\n  自定义命令" END "   输入候选命令，多个命令用英文逗号分隔");
    printf("  例如  ls -l,df -h,pwd   |   空行返回\n  > ");
    if (!fgets(line, sizeof line, stdin) || line[0] == '\n')
        return 0;
    if (!strchr(line, '\n')) {
        int c;
        while ((c = getchar()) != '\n' && c != EOF) {}
        puts("命令过长，已取消。");
        return 0;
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
        return 0;
    }
    int picked = fgets(choice, sizeof choice, fp) != NULL;
    int status = pclose(fp);
    if (status != 0 || !picked)
        return 0;
    choice[strcspn(choice, "\n")] = '\0';
    if (!choice[0])
        return 0;
    snprintf(selected_command, size, "%s", choice);
    return 1;
}

static int menu(void)
{
    keyboard(1);
    for (;;) {
        printf("\033[2J\033[H" CYAN "  smenu" END "   /   Linux 任务控制台\n\n");
        for (int i = 1; i <= 3; i++)
            card(i, -1, 0);
        printf("\n  c 自定义命令    l 任务日志    ↑↓ 选择任务    Enter 启动    q 退出\n");
        int c = key();
        if (c == 256 + 'A')
            selected = selected == 1 ? 3 : selected - 1;
        else if (c == 256 + 'B')
            selected = selected == 3 ? 1 : selected + 1;
        else if (c == 'q' || c == '0')
            return 0;
        else if (c == 'l' || c == 'L')
            return '4';
        else if (c == 'c' || c == 'C')
            return '0';
        else if (c >= '1' && c <= '3') {
            selected = c - '0';
            return c;
        } else if (c == '\n')
            return '0' + selected;
    }
}

static int read_setting(const char *prompt, int default_value, int maximum, int *value)
{
    char line[64], *end;
    printf("%s（默认 %d，范围 1-%d）：", prompt, default_value, maximum);
    if (!fgets(line, sizeof line, stdin))
        return 0;
    if (line[0] == '\n') {
        *value = default_value;
        return 1;
    }
    errno = 0;
    long entered = strtol(line, &end, 10);
    if (errno || end == line || (*end != '\n' && *end != '\0') ||
        entered < 1 || entered > maximum) {
        puts("输入无效，已使用默认值。");
        *value = default_value;
    } else {
        *value = (int)entered;
    }
    return 1;
}

static int timer_settings(int *interval, int *count)
{
    return read_setting("报时间隔（秒）", 2, 3600, interval) &&
           read_setting("报时次数", 30, 100, count);
}

static const char *task_name(int choice)
{
    return choice == '5' ? "自定义命令" : titles[choice - '0'];
}

static void run_task(int choice, int interval, int count)
{
    if (choice == '1') {
        for (int i = 1; i <= count; i++) {
            sleep((unsigned int)interval);
            time_t now = time(NULL);
            char clock[16];
            strftime(clock, sizeof clock, "%H:%M:%S", localtime(&now));
            printf("第 %d 次报时  %s\n", i, clock);
        }
        return;
    }
    if (choice == '2') {
        execlp("df", "df", "-h", ".", (char *)NULL);
    } else {
        execlp("free", "free", "-h", (char *)NULL);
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

static int log_matches(const char *line, const char *filter)
{
    if (strspn(filter, "0123456789") == strlen(filter)) {
        const char *pid = strstr(line, "PID=");
        if (!pid)
            return 0;
        pid += strlen("PID=");
        size_t length = strcspn(pid, " \t\r\n");
        return strlen(filter) == length && strncmp(pid, filter, length) == 0;
    }
    return strstr(line, filter) != NULL;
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
    char filter[128];
    printf("输入 PID 或任务名称筛选，直接回车显示全部：");
    if (!fgets(filter, sizeof filter, stdin)) {
        fclose(file);
        return;
    }
    filter[strcspn(filter, "\n")] = '\0';
    puts("── 历史记录 tasks.log ──");
    char line[1024];
    int show_record = filter[0] == '\0';
    int found = 0;
    while (fgets(line, sizeof line, file)) {
        if (strncmp(line, "任务 ", strlen("任务 ")) == 0 && strstr(line, "PID=")) {
            show_record = filter[0] == '\0' || log_matches(line, filter);
            if (show_record)
                found++;
        }
        if (show_record)
            fputs(line, stdout);
    }
    if (filter[0] && !found)
        puts("没有找到匹配记录。");
    fclose(file);
}

/* 停着的进程要先收到终止请求，再唤醒它去处理，避免一直等。 */
static void terminate_task(pid_t pid)
{
    if (kill(-pid, SIGTERM) < 0 && errno == ESRCH)
        kill(pid, SIGTERM);
    if (kill(-pid, SIGCONT) < 0 && errno == ESRCH)
        kill(pid, SIGCONT);
}

static void show_output(int *fd, const char *source, FILE *logfile, int action, int paused)
{
    char buf[1024];
    ssize_t n = read(*fd, buf, sizeof buf);
    if (n > 0) {
        printf("\033[5A\033[J%s", source);
        fwrite(buf, 1, (size_t)n, stdout);
        if (buf[n - 1] != '\n')
            putchar('\n');
        card(selected, action, paused);
        if (logfile) {
            fputs(source, logfile);
            fwrite(buf, 1, (size_t)n, logfile);
            if (buf[n - 1] != '\n')
                fputc('\n', logfile);
            fflush(logfile);
        }
    } else if (n == 0 || errno != EINTR) {
        if (n < 0)
            perror("read");
        close(*fd);
        *fd = -1;
    }
}

static void monitor(pid_t pid, int output, int error_output, FILE *logfile)
{
    /* 分别等待两路输出和键盘。退出后读到两个管道的 EOF 再回收任务。 */
    struct pollfd fds[] = {{output, POLLIN, 0}, {error_output, POLLIN, 0},
                           {STDIN_FILENO, POLLIN, 0}};
    int action = 0, paused = 0;
    keyboard(1);
    card(selected, action, paused);
    while (!finished || fds[0].fd >= 0 || fds[1].fd >= 0) {
        if (poll(fds, 3, 200) < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            terminate_task(pid);
            break;
        }
        if (fds[0].fd >= 0 && fds[0].revents)
            show_output(&fds[0].fd, "[标准输出] ", logfile, action, paused);
        if (fds[1].fd >= 0 && fds[1].revents)
            show_output(&fds[1].fd, "[错误输出] ", logfile, action, paused);
        if (!finished && fds[2].revents) {
            int c = key();
            if (c == 256 + 'C' || c == 256 + 'D')
                action = (action + (c == 256 + 'C' ? 1 : 2)) % 3;
            else {
                if (c == '\n')
                    c = "prk"[action];
                if (c == 'k' || c == 'K' || c == 'q' || c == 'Q') {
                    terminate_task(pid);
                    fds[2].fd = -1;
                    continue;
                }
                if (c != 'p' && c != 'P' && c != 'r' && c != 'R')
                    continue;
                paused = c == 'p' || c == 'P';
                if (kill(-pid, paused ? SIGSTOP : SIGCONT) < 0 && errno == ESRCH)
                    kill(pid, paused ? SIGSTOP : SIGCONT);
                action = paused ? 1 : 0;
            }
            printf("\033[5A");
            card(selected, action, paused);
        }
    }
    keyboard(0);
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
        char custom_command[1024] = "";
        if (choice == '0') {
            if (!commands(custom_command, sizeof custom_command))
                continue;
            choice = '5';
        } else if (choice == '4') {
            show_log();
            printf("\n  回车返回菜单 ");
            getchar();
            continue;
        }
        int interval = 2, count = 30;
        if (choice == '1' && !timer_settings(&interval, &count))
            continue;
        /* 子进程负责等时间、跑任务。父进程留在终端管理它。 */
        int output_pipe[2], error_pipe[2];
        if (pipe(output_pipe) < 0) {
            perror("pipe");
            continue;
        }
        if (pipe(error_pipe) < 0) {
            perror("pipe");
            close(output_pipe[0]);
            close(output_pipe[1]);
            continue;
        }
        finished = 0;
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            close(output_pipe[0]);
            close(output_pipe[1]);
            close(error_pipe[0]);
            close(error_pipe[1]);
            continue;
        }
        if (pid == 0) {
            if (setpgid(0, 0) < 0) {
                perror("setpgid");
                _exit(1);
            }
            close(output_pipe[0]);
            close(error_pipe[0]);
            if (dup2(output_pipe[1], STDOUT_FILENO) < 0 ||
                dup2(error_pipe[1], STDERR_FILENO) < 0) {
                perror("dup2");
                _exit(1);
            }
            close(output_pipe[1]);
            close(error_pipe[1]);
            if (choice == '5') {
                execlp("sh", "sh", "-c", custom_command, (char *)NULL);
                perror("执行自定义命令");
                _exit(127);
            }
            run_task(choice, interval, count);
            _exit(0);
        }
        setpgid(pid, pid);
        close(output_pipe[1]);
        close(error_pipe[1]);
        printf("已提交任务 %s  子进程 PID=%d\n", task_name(choice), pid);
        if (choice == '5')
            printf("命令：%s\n", custom_command);
        else if (choice == '1')
            printf("报时间隔 %d 秒，共 %d 次\n", interval, count);
        puts("  ← → 选择操作，Enter 确认  |  P / R / K 直接操作");
        puts("── 管道回显（已标注输出来源）──");
        /* 追加写入，重新启动控制台也能看到以前的任务。 */
        FILE *logfile = fopen("tasks.log", "a");
        if (logfile) {
            time_t now = time(NULL);
            fprintf(logfile, "\n任务 %s", task_name(choice));
            if (choice == '5')
                fprintf(logfile, " [%s]", custom_command);
            fprintf(logfile, "  PID=%d  %s", pid, ctime(&now));
            if (choice == '1')
                fprintf(logfile, "报时间隔 %d 秒，共 %d 次\n", interval, count);
            fflush(logfile);
        } else {
            perror("写入日志");
        }
        /* Ctrl+C 由任务处理，父进程留下来读完输出并回收它。 */
        signal(SIGINT, SIG_IGN);
        monitor(pid, output_pipe[0], error_pipe[0], logfile);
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
