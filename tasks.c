#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define CYAN   "\033[1;96m"
#define DIM    "\033[37m"
#define GRAY   "\033[90m"
#define END    "\033[0m"
#define HOT    "\033[1;30;106m"
#define YELLOW "\033[1;93m"
#define GREEN  "\033[1;92m"
#define RED    "\033[1;91m"

#define MAX_TASKS 3
#define FEED_LINES 6
#define CARD_RIGHT_COL 72
#define REFRESH_INTERVAL_MS 500
#define CLEANUP_WAIT_MS 1000

enum TaskState {
    TASK_EMPTY = 0,
    TASK_RUNNING,
    TASK_PAUSED,
    TASK_DONE,
    TASK_FAILED,
    TASK_KILLED
};

struct StreamBuf {
    int fd;                 /* 管道读端 fd，EOF 或关闭后置 -1 */
    int at_line_start;      /* 1 表示下一个字节需要补上来源标签 */
    char partial[256];      /* 还没收到换行符的半行内容 */
    size_t partial_len;
};

struct Task {
    int slot;               /* 槽位编号 1..MAX_TASKS */
    enum TaskState state;
    char name[64];          /* 定时报时 / 磁盘空间 / 内存状态 / 自定义命令 */
    char detail[128];       /* 报时参数或自定义命令 */
    pid_t pid;              /* 任务主进程 PID */
    pid_t pgid;             /* 任务进程组 ID（与 pid 相同） */
    int exited;             /* 1 表示 waitpid 已回收，不能再向其发信号 */
    int wait_status;        /* waitpid 取回的退出状态 */
    struct StreamBuf out;   /* 标准输出管道及行状态 */
    struct StreamBuf err;   /* 错误输出管道及行状态 */
    struct timespec start_mono;
    long elapsed_sec;       /* 退出后定格的耗时（秒） */
    char proc_state[32];    /* /proc/<pid>/status 的 State */
    long vm_rss_kb;         /* /proc/<pid>/status 的 VmRSS (kB)，无则为 -1 */
    char last_line[160];    /* 最近一行输出（含来源标签） */
    char result[96];        /* 退出结果描述 */
    int err_lines;          /* 累计错误输出行数 */
    unsigned long done_seq; /* 结束序号，用于优先复用最早结束的槽位 */
};

static struct termios normal;
static int term_saved = 0;

static struct Task tasks[MAX_TASKS];
static int selected_slot = 0;    /* 0..MAX_TASKS-1 */
static int selected_action = 0;  /* 0=暂停, 1=继续, 2=终止 */
static unsigned long done_counter = 0;

static char feed[FEED_LINES][220];
static int feed_count = 0;
static char notice[160] = "就绪：按 1/2/3 提交预设任务，c 用 smenu 选自定义命令，l 查看日志";

static volatile sig_atomic_t sigchld_flag = 0;
static volatile sig_atomic_t stop_requested = 0;

static const char *task_titles[] = {"", "定时报时", "磁盘空间", "内存状态", "任务日志"};

/* 正常退出或收到终止信号时都把终端恢复回行缓冲和回显。 */
static void restore_terminal(void)
{
    if (term_saved)
        tcsetattr(STDIN_FILENO, TCSANOW, &normal);
}

/* 看板模式下直接读单个按键；输入参数、调 smenu、查日志前恢复普通模式。 */
static void keyboard(int direct)
{
    if (!term_saved)
        return;
    struct termios mode = normal;
    if (direct) {
        mode.c_lflag &= (tcflag_t)~(ICANON | ECHO | ISIG);
        mode.c_cc[VMIN] = 1;
        mode.c_cc[VTIME] = 0;
    }
    tcsetattr(STDIN_FILENO, TCSANOW, &mode);
}

static void on_child(int sig)
{
    (void)sig;
    sigchld_flag = 1;
}

static void on_exit_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void set_notice(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(notice, sizeof notice, fmt, ap);
    va_end(ap);
}

static int key(void)
{
    unsigned char ch;
    ssize_t n = read(STDIN_FILENO, &ch, 1);
    if (n != 1)
        return (n < 0 && errno == EINTR) ? 0 : 'q';
    if (ch == 3) /* Ctrl+C 走统一退出清理流程。 */
        return 'q';
    if (ch == '\r')
        return '\n';
    if (ch != 27)
        return ch;
    /* 方向键依次发送 ESC、[、A/B/C/D。 */
    struct pollfd in = {STDIN_FILENO, POLLIN, 0};
    for (int i = 0; i < 2; i++)
        if (poll(&in, 1, 80) <= 0 || read(STDIN_FILENO, &ch, 1) != 1)
            return 0;
    return 256 + ch;
}

static void set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0)
        fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

static void set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0)
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void push_feed(const char *fmt, ...)
{
    char line[220];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (feed_count < FEED_LINES) {
        snprintf(feed[feed_count++], sizeof feed[0], "%s", line);
    } else {
        for (int i = 1; i < FEED_LINES; i++)
            memcpy(feed[i - 1], feed[i], sizeof feed[0]);
        snprintf(feed[FEED_LINES - 1], sizeof feed[0], "%s", line);
    }
}

/* 每次写日志立即打开、刷新并关闭，避免长期持有的 FILE* 泄漏给子进程。 */
static void append_log_text(const char *text, size_t len)
{
    FILE *logfile = fopen("tasks.log", "a");
    if (!logfile)
        return;
    fwrite(text, 1, len, logfile);
    fflush(logfile);
    fclose(logfile);
}

static void append_log_fmt(const char *fmt, ...)
{
    FILE *logfile = fopen("tasks.log", "a");
    if (!logfile)
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logfile, fmt, ap);
    va_end(ap);
    fflush(logfile);
    fclose(logfile);
}

static long calc_elapsed(const struct timespec *start)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return 0;
    long sec = (long)(now.tv_sec - start->tv_sec);
    return sec < 0 ? 0 : sec;
}

static int is_task_active(const struct Task *t)
{
    return t->state == TASK_RUNNING || t->state == TASK_PAUSED;
}

static int is_task_reusable(const struct Task *t)
{
    return t->state == TASK_EMPTY ||
           (t->exited && t->out.fd < 0 && t->err.fd < 0);
}

static int active_task_count(void)
{
    int count = 0;
    for (int i = 0; i < MAX_TASKS; i++)
        if (tasks[i].state != TASK_EMPTY && !is_task_reusable(&tasks[i]))
            count++;
    return count;
}

static const char *task_state_label(const struct Task *t)
{
    switch (t->state) {
    case TASK_EMPTY:   return "空闲";
    case TASK_RUNNING: return "运行中";
    case TASK_PAUSED:  return "已暂停";
    case TASK_DONE:    return "已完成";
    case TASK_FAILED:  return "执行失败";
    case TASK_KILLED:  return "已终止";
    default:           return "未知";
    }
}

static const char *task_state_color(const struct Task *t)
{
    switch (t->state) {
    case TASK_RUNNING: return GREEN;
    case TASK_PAUSED:  return YELLOW;
    case TASK_DONE:    return CYAN;
    case TASK_FAILED:
    case TASK_KILLED:  return RED;
    default:           return GRAY;
    }
}

/* 读取主进程 /proc/<pid>/status 中的 State 和 VmRSS（kB）。 */
static void update_proc_info(struct Task *t)
{
    if (t->exited || !is_task_active(t) || t->pid <= 0)
        return;
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/status", (long)t->pid);
    FILE *fp = fopen(path, "r");
    if (!fp) {
        snprintf(t->proc_state, sizeof t->proc_state, "退出中");
        t->vm_rss_kb = -1;
        return;
    }
    char line[256];
    int got_state = 0;
    t->vm_rss_kb = -1;
    while (fgets(line, sizeof line, fp)) {
        if (strncmp(line, "State:", 6) == 0) {
            char *p = line + 6;
            while (*p == ' ' || *p == '\t')
                p++;
            p[strcspn(p, "\r\n")] = '\0';
            snprintf(t->proc_state, sizeof t->proc_state, "%.31s", p);
            got_state = 1;
        } else if (strncmp(line, "VmRSS:", 6) == 0) {
            char *p = line + 6;
            while (*p == ' ' || *p == '\t')
                p++;
            char *end = NULL;
            long val = strtol(p, &end, 10);
            if (end != p && val >= 0)
                t->vm_rss_kb = val;
        }
    }
    fclose(fp);
    if (!got_state)
        snprintf(t->proc_state, sizeof t->proc_state, "-");
}

static void refresh_all_proc(void)
{
    for (int i = 0; i < MAX_TASKS; i++)
        if (is_task_active(&tasks[i]) && !tasks[i].exited)
            update_proc_info(&tasks[i]);
}

/* 把 UTF-8 字符串按显示宽度上限截断，避免中文字符被截成半个字节。 */
static void clip_utf8_cols(const char *src, char *dst, size_t dst_size, int max_cols)
{
    size_t i = 0, o = 0;
    int cols = 0;
    while (src[i] && o + 1 < dst_size) {
        unsigned char c = (unsigned char)src[i];
        size_t len = 1;
        int w = 1;
        if (c < 0x20 || c == 0x7f) {
            i++;
            continue;
        } else if (c >= 0xF0) {
            len = 4;
            w = 2;
        } else if (c >= 0xE0) {
            len = 3;
            w = 2;
        } else if (c >= 0xC0) {
            len = 2;
            w = 2;
        }
        if (cols + w > max_cols || o + len >= dst_size)
            break;
        int valid = 1;
        for (size_t k = 0; k < len; k++) {
            if (!src[i + k]) {
                valid = 0;
                break;
            }
        }
        if (!valid)
            break;
        memcpy(dst + o, src + i, len);
        i += len;
        o += len;
        cols += w;
    }
    dst[o] = '\0';
}

static void render_card(const struct Task *t, int is_sel)
{
    const char *edge = is_sel ? CYAN : GRAY;
    const char *buttons[] = {"P 暂停", "R 继续", "K 终止"};
    const char *bcolors[] = {YELLOW, GREEN, RED};
    char line_buf[180];

    /* 顶部边框 */
    printf("%s  ╭────────────────────────────────────────────────────────────────────╮\033[K\n", edge);

    /* 第 1 行：槽位、名称、状态、PID */
    printf("  │ %s[%d]%s ", is_sel ? HOT : DIM, t->slot, END);
    if (t->state == TASK_EMPTY) {
        printf("%s空槽位（按 1 报时 / 2 磁盘 / 3 内存 / c 自定义）%s", GRAY, END);
    } else {
        printf("%s%s%s  %s%s%s  PID=%ld",
               is_sel ? HOT : DIM, t->name, END,
               task_state_color(t), task_state_label(t), END,
               (long)t->pid);
        if (t->err_lines > 0)
            printf("  %sERR:%d%s", RED, t->err_lines, END);
    }
    printf("\033[%dG%s│\033[K\n", CARD_RIGHT_COL, edge);

    /* 第 2 行：/proc 主进程内核状态、耗时、常驻内存 */
    printf("  │ ");
    if (t->state == TASK_EMPTY) {
        printf("%s等待提交任务...%s", GRAY, END);
    } else if (!t->exited && is_task_active(t)) {
        long sec = calc_elapsed(&t->start_mono);
        char mem[32];
        if (t->vm_rss_kb >= 0)
            snprintf(mem, sizeof mem, "%.1fMB", (double)t->vm_rss_kb / 1024.0);
        else
            snprintf(mem, sizeof mem, "-");
        snprintf(line_buf, sizeof line_buf,
                 "主进程内核状态:%s  耗时:%02ld:%02ld  VmRSS:%s",
                 t->proc_state[0] ? t->proc_state : "-",
                 sec / 60, sec % 60, mem);
        char clipped[160];
        clip_utf8_cols(line_buf, clipped, sizeof clipped, 64);
        printf("%s%s%s", DIM, clipped, END);
    } else {
        snprintf(line_buf, sizeof line_buf,
                 "耗时:%02ld:%02ld  %s",
                 t->elapsed_sec / 60, t->elapsed_sec % 60,
                 t->result[0] ? t->result : "等待输出读取完成...");
        char clipped[160];
        clip_utf8_cols(line_buf, clipped, sizeof clipped, 64);
        printf("%s%s%s", DIM, clipped, END);
    }
    printf("\033[%dG%s│\033[K\n", CARD_RIGHT_COL, edge);

    /* 第 3 行：最近输出 */
    printf("  │ ");
    if (t->state == TASK_EMPTY) {
        printf("%s最近输出：无%s", GRAY, END);
    } else {
        const char *raw = t->last_line[0] ? t->last_line : (t->detail[0] ? t->detail : "暂无输出");
        char clipped[160];
        clip_utf8_cols(raw, clipped, sizeof clipped, 56);
        printf("输出: %s", clipped);
    }
    printf("\033[%dG%s│\033[K\n", CARD_RIGHT_COL, edge);

    /* 第 4 行：操作按钮 */
    printf("  │ ");
    for (int j = 0; j < 3; j++) {
        int active_btn = is_sel && is_task_active(t) && selected_action == j;
        printf("%s%s[%s]%s   ",
               bcolors[j], active_btn ? "\033[7m" : "", buttons[j], END);
    }
    printf("\033[%dG%s│\033[K\n", CARD_RIGHT_COL, edge);

    /* 底部边框 */
    printf("  ╰────────────────────────────────────────────────────────────────────╯%s\033[K\n", END);
}

static void render_dashboard(void)
{
    printf("\033[H");
    printf(CYAN "  smenu" END "  /  多任务并发调度控制台（最多 %d 个任务 · /proc 主进程监控）\033[K\n",
           MAX_TASKS);
    printf("  %s%s%s\033[K\n", YELLOW, notice, END);
    for (int i = 0; i < MAX_TASKS; i++)
        render_card(&tasks[i], i == selected_slot);
    printf(CYAN "  ── 最近实时输出（双管道按行标注）──" END "\033[K\n");
    if (feed_count == 0) {
        printf("  %s暂无任务输出%s\033[K\n", GRAY, END);
    } else {
        for (int i = 0; i < feed_count; i++) {
            char clipped[180];
            clip_utf8_cols(feed[i], clipped, sizeof clipped, 74);
            printf("  %s\033[K\n", clipped);
        }
    }
    printf("  1 报时  2 磁盘  3 内存  c 自定义(smenu)  l 日志  x 清空完成槽  q 退出\033[K\n");
    printf("  ↑↓ 切换任务槽   ←→ 选择按钮   Enter 确认   P 暂停   R 继续   K 终止\033[K\n");
    printf("\033[J");
}

/* 只用原版 smenu 选择命令文本，实际执行交给统一的任务进程管理流程。 */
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
    if (choice == '5')
        return "自定义命令";
    if (choice >= '1' && choice <= '4')
        return task_titles[choice - '0'];
    return "未知任务";
}

/* 保留原版 97ef0bb 的精确 PID 日志匹配逻辑。 */
static int log_matches(const char *line, const char *filter)
{
    if (strspn(filter, "0123456789") == strlen(filter)) {
        const char *pid = strstr(line, "PID=");
        if (!pid)
            return 0;
        pid += strlen("PID=");
        size_t length = strcspn(pid, " \t\r\n]");
        return strlen(filter) == length && strncmp(pid, filter, length) == 0;
    }
    return strstr(line, filter) != NULL;
}

static int extract_log_pid(const char *line, char *out, size_t size)
{
    const char *p = strstr(line, "PID=");
    if (!p)
        return 0;
    p += 4;
    size_t len = strcspn(p, " \t\r\n]");
    if (len == 0 || len >= size)
        return 0;
    memcpy(out, p, len);
    out[len] = '\0';
    return 1;
}

static int pid_in_list(char pids[][24], int count, const char *pid)
{
    for (int i = 0; i < count; i++)
        if (strcmp(pids[i], pid) == 0)
            return 1;
    return 0;
}

/* 兼容旧版顺序日志与新版并发 [PID=xxx] 标注日志。 */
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
    char matched_pids[256][24];
    int matched_count = 0;
    int show_record = filter[0] == '\0';
    int found = 0;
    int only_digits = filter[0] != '\0' && strspn(filter, "0123456789") == strlen(filter);

    while (fgets(line, sizeof line, file)) {
        if (strncmp(line, "任务 ", strlen("任务 ")) == 0 && strstr(line, "PID=")) {
            show_record = filter[0] == '\0' || log_matches(line, filter);
            if (show_record) {
                found++;
                char pid[24];
                if (filter[0] != '\0' && !only_digits &&
                    extract_log_pid(line, pid, sizeof pid) &&
                    matched_count < 256 && !pid_in_list(matched_pids, matched_count, pid)) {
                    snprintf(matched_pids[matched_count++], 24, "%s", pid);
                }
            }
            if (show_record)
                fputs(line, stdout);
            continue;
        }
        if (strncmp(line, "[PID=", 5) == 0) {
            if (filter[0] == '\0') {
                fputs(line, stdout);
            } else {
                char pid[24];
                if (extract_log_pid(line, pid, sizeof pid)) {
                    if ((only_digits && strcmp(pid, filter) == 0) ||
                        (!only_digits && pid_in_list(matched_pids, matched_count, pid))) {
                        fputs(line, stdout);
                    }
                }
            }
            continue;
        }
        if (show_record)
            fputs(line, stdout);
    }
    if (filter[0] && !found)
        puts("没有找到匹配记录。");
    fclose(file);
}

static void run_task_child(int choice, int interval, int count, const char *custom_cmd)
{
    if (choice == '1') {
        for (int i = 1; i <= count; i++) {
            sleep((unsigned int)interval);
            time_t now = time(NULL);
            char clock_buf[16];
            struct tm *tm_info = localtime(&now);
            strftime(clock_buf, sizeof clock_buf, "%H:%M:%S", tm_info);
            printf("第 %d 次报时  %s\n", i, clock_buf);
            fflush(stdout);
        }
        _exit(0);
    }
    if (choice == '2') {
        execlp("df", "df", "-h", ".", (char *)NULL);
    } else if (choice == '3') {
        execlp("free", "free", "-h", (char *)NULL);
    } else if (choice == '5') {
        execlp("sh", "sh", "-c", custom_cmd, (char *)NULL);
        perror("执行自定义命令");
        _exit(127);
    }
    perror("执行命令");
    _exit(1);
}

/* 向任务进程组发信号；仅对未回收的进程调用，防止误伤复用的 PID。 */
static int send_task_signal(const struct Task *t, int sig)
{
    if (t->exited || t->pid <= 0)
        return -1;
    if (t->pgid > 0 && kill(-t->pgid, sig) == 0)
        return 0;
    if (errno == ESRCH)
        return kill(t->pid, sig);
    return -1;
}

/* 停着的进程要先发 SIGTERM，再发 SIGCONT 唤醒它处理终止请求。 */
static void terminate_task(const struct Task *t)
{
    if (t->exited || t->pid <= 0)
        return;
    send_task_signal(t, SIGTERM);
    send_task_signal(t, SIGCONT);
}

/* 只有“子进程已 waitpid 回收”且“两条管道都读到 EOF”才定稿并允许槽位复用。 */
static void maybe_finalize_task(struct Task *t)
{
    if (!t->exited || t->out.fd >= 0 || t->err.fd >= 0)
        return;
    if (!is_task_active(t))
        return;
    if (WIFEXITED(t->wait_status)) {
        int code = WEXITSTATUS(t->wait_status);
        if (code == 0) {
            t->state = TASK_DONE;
            snprintf(t->result, sizeof t->result, "已完成，退出码 0");
        } else {
            t->state = TASK_FAILED;
            snprintf(t->result, sizeof t->result, "执行失败，退出码 %d", code);
        }
    } else {
        t->state = TASK_KILLED;
        snprintf(t->result, sizeof t->result, "已终止，信号 %d", WTERMSIG(t->wait_status));
    }
    snprintf(t->proc_state, sizeof t->proc_state, "-");
    t->vm_rss_kb = -1;
    t->done_seq = ++done_counter;
    append_log_fmt("[PID=%ld] 任务结束：%s\n", (long)t->pid, t->result);
    push_feed("[%d] PID=%ld %s", t->slot, (long)t->pid, t->result);
}

/* SIGCHLD 可能合并多次退出，循环非阻塞 waitpid 直到全部已退出子进程被回收。 */
static void reap_children(void)
{
    sigchld_flag = 0;
    for (;;) {
        int status = 0;
        pid_t p = waitpid(-1, &status, WNOHANG);
        if (p <= 0)
            break;
        for (int i = 0; i < MAX_TASKS; i++) {
            if (tasks[i].state != TASK_EMPTY && !tasks[i].exited && tasks[i].pid == p) {
                tasks[i].exited = 1;
                tasks[i].wait_status = status;
                tasks[i].elapsed_sec = calc_elapsed(&tasks[i].start_mono);
                snprintf(tasks[i].proc_state, sizeof tasks[i].proc_state, "回收中");
                tasks[i].vm_rss_kb = -1;
                maybe_finalize_task(&tasks[i]);
                break;
            }
        }
    }
}

static void record_finished_line(struct Task *t, struct StreamBuf *sb, int is_err)
{
    const char *tag = is_err ? "[错误输出] " : "[标准输出] ";
    while (sb->partial_len > 0 && sb->partial[sb->partial_len - 1] == '\r')
        sb->partial_len--;
    sb->partial[sb->partial_len] = '\0';
    snprintf(t->last_line, sizeof t->last_line, "%s%.140s", tag, sb->partial);
    push_feed("[%d] %s%s", t->slot, tag, sb->partial);
    if (is_err)
        t->err_lines++;
    sb->partial_len = 0;
}

/* 按行维护 stdout/stderr 的来源标签，避免 read() 分块把标签插在半行中间。 */
static void drain_stream(struct Task *t, struct StreamBuf *sb, int is_err)
{
    const char *tag = is_err ? "[错误输出] " : "[标准输出] ";
    char buf[1024];
    for (;;) {
        ssize_t n = read(sb->fd, buf, sizeof buf);
        if (n > 0) {
            char logbuf[4096];
            size_t lp = 0;
            for (ssize_t i = 0; i < n; i++) {
                char c = buf[i];
                if (sb->at_line_start) {
                    if (lp + 64 >= sizeof logbuf) {
                        append_log_text(logbuf, lp);
                        lp = 0;
                    }
                    int w = snprintf(logbuf + lp, sizeof logbuf - lp,
                                     "[PID=%ld]%s", (long)t->pid, tag);
                    if (w > 0)
                        lp += (size_t)w;
                    sb->at_line_start = 0;
                }
                if (lp + 2 >= sizeof logbuf) {
                    append_log_text(logbuf, lp);
                    lp = 0;
                }
                logbuf[lp++] = c;
                if (c == '\n') {
                    sb->at_line_start = 1;
                    record_finished_line(t, sb, is_err);
                } else if (c != '\r' && sb->partial_len + 1 < sizeof sb->partial) {
                    sb->partial[sb->partial_len++] = c;
                }
            }
            if (lp > 0)
                append_log_text(logbuf, lp);
            continue;
        }
        if (n == 0) {
            if (!sb->at_line_start) {
                append_log_text("\n", 1);
                record_finished_line(t, sb, is_err);
                sb->at_line_start = 1;
            }
            close(sb->fd);
            sb->fd = -1;
            maybe_finalize_task(t);
            break;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            break;
        close(sb->fd);
        sb->fd = -1;
        maybe_finalize_task(t);
        break;
    }
}

static int find_slot(void)
{
    for (int i = 0; i < MAX_TASKS; i++)
        if (tasks[i].state == TASK_EMPTY)
            return i;
    int best = -1;
    for (int i = 0; i < MAX_TASKS; i++) {
        if (is_task_reusable(&tasks[i])) {
            if (best < 0 || tasks[i].done_seq < tasks[best].done_seq)
                best = i;
        }
    }
    return best;
}

static int submit_task(int choice, int interval, int count, const char *custom_cmd)
{
    int idx = find_slot();
    if (idx < 0) {
        set_notice("最多同时运行 %d 个任务，请等待结束或按 K 终止后再提交", MAX_TASKS);
        return 0;
    }

    int out_pipe[2], err_pipe[2];
    if (pipe(out_pipe) < 0) {
        set_notice("创建 stdout 管道失败：%s", strerror(errno));
        return 0;
    }
    if (pipe(err_pipe) < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        set_notice("创建 stderr 管道失败：%s", strerror(errno));
        return 0;
    }
    set_cloexec(out_pipe[0]);
    set_cloexec(out_pipe[1]);
    set_cloexec(err_pipe[0]);
    set_cloexec(err_pipe[1]);

    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        set_notice("fork 失败：%s", strerror(errno));
        return 0;
    }

    if (pid == 0) {
        /* 独立进程组，便于对 shell 和它的子命令整组暂停、恢复、终止。 */
        if (setpgid(0, 0) < 0)
            _exit(1);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        /* 关闭其他任务槽的管道读端，确保内置子进程也不长期持有别的管道。 */
        for (int i = 0; i < MAX_TASKS; i++) {
            if (tasks[i].out.fd >= 0)
                close(tasks[i].out.fd);
            if (tasks[i].err.fd >= 0)
                close(tasks[i].err.fd);
        }
        close(out_pipe[0]);
        close(err_pipe[0]);
        if (dup2(out_pipe[1], STDOUT_FILENO) < 0 ||
            dup2(err_pipe[1], STDERR_FILENO) < 0)
            _exit(1);
        close(out_pipe[1]);
        close(err_pipe[1]);
        run_task_child(choice, interval, count, custom_cmd);
        _exit(127);
    }

    setpgid(pid, pid);
    close(out_pipe[1]);
    close(err_pipe[1]);
    set_nonblock(out_pipe[0]);
    set_nonblock(err_pipe[0]);

    struct Task *t = &tasks[idx];
    memset(t, 0, sizeof *t);
    t->slot = idx + 1;
    t->state = TASK_RUNNING;
    snprintf(t->name, sizeof t->name, "%s", task_name(choice));
    if (choice == '5' && custom_cmd)
        snprintf(t->detail, sizeof t->detail, "%s", custom_cmd);
    else if (choice == '1')
        snprintf(t->detail, sizeof t->detail, "间隔 %d 秒，共 %d 次", interval, count);
    t->pid = pid;
    t->pgid = pid;
    t->out.fd = out_pipe[0];
    t->out.at_line_start = 1;
    t->err.fd = err_pipe[0];
    t->err.at_line_start = 1;
    t->vm_rss_kb = -1;
    clock_gettime(CLOCK_MONOTONIC, &t->start_mono);
    update_proc_info(t);

    selected_slot = idx;
    selected_action = 0;

    time_t now = time(NULL);
    if (choice == '5' && custom_cmd)
        append_log_fmt("\n任务 %s [%s]  PID=%ld  %s",
                       t->name, custom_cmd, (long)pid, ctime(&now));
    else
        append_log_fmt("\n任务 %s  PID=%ld  %s", t->name, (long)pid, ctime(&now));
    if (choice == '1')
        append_log_fmt("报时间隔 %d 秒，共 %d 次\n", interval, count);

    set_notice("已提交槽位 [%d] %s（PID=%ld）", t->slot, t->name, (long)pid);
    return 1;
}

static void control_task(struct Task *t, int cmd)
{
    if (t->exited || !is_task_active(t)) {
        set_notice("槽位 [%d] 当前没有运行中的任务", t->slot);
        return;
    }
    if (cmd == 'p' || cmd == 'P') {
        if (send_task_signal(t, SIGSTOP) == 0) {
            t->state = TASK_PAUSED;
            selected_action = 1;
            update_proc_info(t);
            set_notice("已暂停槽位 [%d] %s（PID=%ld）", t->slot, t->name, (long)t->pid);
        } else {
            set_notice("暂停失败：%s", strerror(errno));
        }
    } else if (cmd == 'r' || cmd == 'R') {
        if (send_task_signal(t, SIGCONT) == 0) {
            t->state = TASK_RUNNING;
            selected_action = 0;
            update_proc_info(t);
            set_notice("已恢复槽位 [%d] %s（PID=%ld）", t->slot, t->name, (long)t->pid);
        } else {
            set_notice("恢复失败：%s", strerror(errno));
        }
    } else if (cmd == 'k' || cmd == 'K') {
        terminate_task(t);
        set_notice("已向槽位 [%d] 进程组 PGID=%ld 发送 SIGTERM+SIGCONT",
                   t->slot, (long)t->pgid);
    }
}

static void clear_finished_slots(void)
{
    int cleared = 0;
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].state != TASK_EMPTY && is_task_reusable(&tasks[i])) {
            int slot = tasks[i].slot;
            memset(&tasks[i], 0, sizeof tasks[i]);
            tasks[i].slot = slot;
            tasks[i].out.fd = -1;
            tasks[i].err.fd = -1;
            tasks[i].vm_rss_kb = -1;
            cleared++;
        }
    }
    set_notice(cleared > 0 ? "已清空 %d 个已结束任务槽" : "没有可清空的已结束任务槽", cleared);
}

static long elapsed_ms(const struct timespec *from)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long)(now.tv_sec - from->tv_sec) * 1000L +
           (long)(now.tv_nsec - from->tv_nsec) / 1000000L;
}

/* 退出控制台前先温和终止并排空输出，超时仍未退出的任务组再发 SIGKILL。 */
static void cleanup_all_tasks(void)
{
    int need_wait = 0;
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].state != TASK_EMPTY && !tasks[i].exited) {
            terminate_task(&tasks[i]);
            need_wait = 1;
        }
    }
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (need_wait && elapsed_ms(&start) < CLEANUP_WAIT_MS) {
        struct pollfd fds[MAX_TASKS * 2];
        int fslot[MAX_TASKS * 2];
        int ferr[MAX_TASKS * 2];
        nfds_t nfds = 0;
        for (int i = 0; i < MAX_TASKS; i++) {
            if (tasks[i].out.fd >= 0) {
                fds[nfds] = (struct pollfd){tasks[i].out.fd, POLLIN, 0};
                fslot[nfds] = i;
                ferr[nfds] = 0;
                nfds++;
            }
            if (tasks[i].err.fd >= 0) {
                fds[nfds] = (struct pollfd){tasks[i].err.fd, POLLIN, 0};
                fslot[nfds] = i;
                ferr[nfds] = 1;
                nfds++;
            }
        }
        if (nfds > 0) {
            int ret = poll(fds, nfds, 50);
            if (ret > 0) {
                for (nfds_t k = 0; k < nfds; k++) {
                    if (fds[k].revents) {
                        struct Task *t = &tasks[fslot[k]];
                        drain_stream(t, ferr[k] ? &t->err : &t->out, ferr[k]);
                    }
                }
            }
        } else {
            struct timespec pause = {0, 50000000L};
            nanosleep(&pause, NULL);
        }
        reap_children();
        need_wait = 0;
        for (int i = 0; i < MAX_TASKS; i++)
            if (tasks[i].state != TASK_EMPTY && !is_task_reusable(&tasks[i]))
                need_wait = 1;
    }

    for (int i = 0; i < MAX_TASKS; i++) {
        struct Task *t = &tasks[i];
        if (t->state == TASK_EMPTY)
            continue;
        if (!t->exited && t->pid > 0) {
            send_task_signal(t, SIGKILL);
            int st = 0;
            if (waitpid(t->pid, &st, 0) == t->pid) {
                t->exited = 1;
                t->wait_status = st;
                t->elapsed_sec = calc_elapsed(&t->start_mono);
            }
        }
        if (t->out.fd >= 0)
            drain_stream(t, &t->out, 0);
        if (t->err.fd >= 0)
            drain_stream(t, &t->err, 1);
        if (t->out.fd >= 0) {
            close(t->out.fd);
            t->out.fd = -1;
        }
        if (t->err.fd >= 0) {
            close(t->err.fd);
            t->err.fd = -1;
        }
        maybe_finalize_task(t);
    }
}

static void handle_key_event(int c, int *need_full_clear)
{
    if (c == 0)
        return;
    if (c == 'q' || c == 'Q') {
        stop_requested = 1;
        return;
    }
    if (c == 256 + 'A') {
        selected_slot = (selected_slot + MAX_TASKS - 1) % MAX_TASKS;
        return;
    }
    if (c == 256 + 'B') {
        selected_slot = (selected_slot + 1) % MAX_TASKS;
        return;
    }
    if (c == 256 + 'C') {
        selected_action = (selected_action + 1) % 3;
        return;
    }
    if (c == 256 + 'D') {
        selected_action = (selected_action + 2) % 3;
        return;
    }
    if (c == '\n') {
        if (is_task_active(&tasks[selected_slot]))
            control_task(&tasks[selected_slot], "prk"[selected_action]);
        else
            set_notice("空槽位或已结束，按 1/2/3 提交预设任务，或按 c 用 smenu 选命令");
        return;
    }
    if (c == 'p' || c == 'P' || c == 'r' || c == 'R' || c == 'k' || c == 'K') {
        control_task(&tasks[selected_slot], c);
        return;
    }
    if (c == 'x' || c == 'X') {
        clear_finished_slots();
        return;
    }
    if (c == '1') {
        int interval = 2, count = 30;
        if (active_task_count() == 0) {
            keyboard(0);
            printf("\033[2J\033[H");
            int ok = timer_settings(&interval, &count);
            keyboard(1);
            *need_full_clear = 1;
            if (!ok) {
                set_notice("已取消提交定时报时");
                return;
            }
        }
        submit_task('1', interval, count, NULL);
        return;
    }
    if (c == '2' || c == '3') {
        submit_task(c, 0, 0, NULL);
        return;
    }
    if (c == 'c' || c == 'C') {
        if (active_task_count() > 0) {
            set_notice("有任务运行中：为避免阻塞管道，请等结束或按 K 终止后再使用 smenu");
            return;
        }
        char custom_cmd[1024] = "";
        keyboard(0);
        printf("\033[2J\033[H");
        int ok = commands(custom_cmd, sizeof custom_cmd);
        keyboard(1);
        *need_full_clear = 1;
        if (ok)
            submit_task('5', 0, 0, custom_cmd);
        else
            set_notice("已返回看板");
        return;
    }
    if (c == 'l' || c == 'L') {
        if (active_task_count() > 0) {
            set_notice("有任务运行中：为避免阻塞管道，请等结束或按 K 终止后再查看日志");
            return;
        }
        keyboard(0);
        printf("\033[2J\033[H");
        show_log();
        printf("\n  回车返回看板 ");
        getchar();
        keyboard(1);
        *need_full_clear = 1;
        set_notice("已返回看板");
    }
}

static void run_dashboard(void)
{
    struct timespec last_refresh;
    clock_gettime(CLOCK_MONOTONIC, &last_refresh);
    int need_redraw = 1;
    int need_full_clear = 1;
    keyboard(1);

    while (!stop_requested) {
        if (sigchld_flag) {
            reap_children();
            need_redraw = 1;
        }

        struct pollfd fds[1 + MAX_TASKS * 2];
        int fslot[1 + MAX_TASKS * 2];
        int ferr[1 + MAX_TASKS * 2];
        nfds_t nfds = 0;

        fds[nfds] = (struct pollfd){STDIN_FILENO, POLLIN, 0};
        fslot[nfds] = -1;
        ferr[nfds] = 0;
        nfds++;

        for (int i = 0; i < MAX_TASKS; i++) {
            if (tasks[i].out.fd >= 0) {
                fds[nfds] = (struct pollfd){tasks[i].out.fd, POLLIN, 0};
                fslot[nfds] = i;
                ferr[nfds] = 0;
                nfds++;
            }
            if (tasks[i].err.fd >= 0) {
                fds[nfds] = (struct pollfd){tasks[i].err.fd, POLLIN, 0};
                fslot[nfds] = i;
                ferr[nfds] = 1;
                nfds++;
            }
        }

        if (need_redraw) {
            if (need_full_clear) {
                printf("\033[2J\033[H");
                need_full_clear = 0;
            }
            render_dashboard();
            need_redraw = 0;
        }

        int ret = poll(fds, nfds, 200);
        if (ret < 0) {
            if (errno == EINTR) {
                if (sigchld_flag) {
                    reap_children();
                    need_redraw = 1;
                }
                continue;
            }
            set_notice("poll 出错：%s", strerror(errno));
            break;
        }

        for (nfds_t k = 1; k < nfds; k++) {
            if (fds[k].revents) {
                struct Task *t = &tasks[fslot[k]];
                drain_stream(t, ferr[k] ? &t->err : &t->out, ferr[k]);
                need_redraw = 1;
            }
        }

        if (sigchld_flag) {
            reap_children();
            need_redraw = 1;
        }

        if (fds[0].revents & POLLIN) {
            int c = key();
            handle_key_event(c, &need_full_clear);
            need_redraw = 1;
        }

        if (active_task_count() > 0 && elapsed_ms(&last_refresh) >= REFRESH_INTERVAL_MS) {
            refresh_all_proc();
            clock_gettime(CLOCK_MONOTONIC, &last_refresh);
            need_redraw = 1;
        }
    }
}

int main(void)
{
    if (tcgetattr(STDIN_FILENO, &normal) < 0) {
        perror("tcgetattr");
        return 1;
    }
    term_saved = 1;
    atexit(restore_terminal);
    setbuf(stdout, NULL);
    setbuf(stdin, NULL);

    for (int i = 0; i < MAX_TASKS; i++) {
        tasks[i].slot = i + 1;
        tasks[i].out.fd = -1;
        tasks[i].err.fd = -1;
        tasks[i].vm_rss_kb = -1;
    }

    struct sigaction sa_chld = {.sa_handler = on_child, .sa_flags = SA_NOCLDSTOP};
    sigemptyset(&sa_chld.sa_mask);
    if (sigaction(SIGCHLD, &sa_chld, NULL) < 0) {
        perror("sigaction SIGCHLD");
        return 1;
    }

    struct sigaction sa_exit = {.sa_handler = on_exit_signal, .sa_flags = 0};
    sigemptyset(&sa_exit.sa_mask);
    if (sigaction(SIGINT, &sa_exit, NULL) < 0 ||
        sigaction(SIGTERM, &sa_exit, NULL) < 0) {
        perror("sigaction exit");
        return 1;
    }

    run_dashboard();
    cleanup_all_tasks();
    restore_terminal();
    printf("\033[2J\033[H已清理全部受管任务并恢复终端。\n");
    return 0;
}
