#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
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
#define TOOLBAR_COUNT 5
#define CARD_RIGHT_COL 56
#define FEED_LINES 4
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
    int fd;
    int at_line_start;
    char partial[256];
    size_t partial_len;
};

struct Task {
    int slot;               /* 1..MAX_TASKS */
    enum TaskState state;
    char name[64];
    char detail[128];
    pid_t pid;
    pid_t pgid;
    int exited;             /* 1 表示 waitpid 已回收，不再发信号 */
    int wait_status;
    struct StreamBuf out;
    struct StreamBuf err;
    struct timespec start_mono;
    long elapsed_sec;
    char proc_state[32];    /* /proc/<pid>/status 的 State */
    long vm_rss_kb;         /* /proc/<pid>/status 的 VmRSS (kB) */
    char result[64];
    int err_lines;
    unsigned long done_seq;
};

static struct termios normal;
static int term_saved = 0;

static struct Task tasks[MAX_TASKS];
static int selected_row = 0;     /* 0..2 为任务卡片，3 为底部功能工具栏 */
static int selected_action = 0;  /* 卡片内：0=暂停, 1=继续, 2=终止 */
static int toolbar_idx = 0;      /* 工具栏：0=L, 1=C, 2=N, 3=X, 4=Q */
static unsigned long done_counter = 0;

static char feed[FEED_LINES][200];
static int feed_count = 0;
static char notice[120] = "";

static volatile sig_atomic_t sigchld_flag = 0;
static volatile sig_atomic_t stop_requested = 0;

static const char *task_titles[] = {"", "定时报时", "回环测速", "目录监控", "任务日志"};

/* 正常退出或收到终止信号时恢复终端回显和行缓冲。 */
static void restore_terminal(void)
{
    if (term_saved)
        tcsetattr(STDIN_FILENO, TCSANOW, &normal);
}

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
    if (ch == 3)
        return 'q';
    if (ch == '\r')
        return '\n';
    if (ch != 27)
        return ch;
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
    char line[200];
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

static long elapsed_ms(const struct timespec *from)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long)(now.tv_sec - from->tv_sec) * 1000L +
           (long)(now.tv_nsec - from->tv_nsec) / 1000000L;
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

/* 读取主进程 /proc/<pid>/status 中的 State 和 VmRSS（kB）。 */
static void update_proc_info(struct Task *t)
{
    if (t->exited || !is_task_active(t) || t->pid <= 0)
        return;
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/status", (long)t->pid);
    FILE *fp = fopen(path, "r");
    if (!fp) {
        snprintf(t->proc_state, sizeof t->proc_state, "exiting");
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

/* 按终端显示宽度截断 UTF-8 字符串，防止中文截成半字节。 */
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

/* 54 列三格圆角卡片：空闲保持原版 5 行比例，全部边框显式着色确保 360° 全包边。 */
static void render_card(int idx, const struct Task *t, int is_sel)
{
    const char *buttons[] = {"P 暂停", "R 继续", "K 终止"};
    const char *colors[] = {YELLOW, GREEN, RED};
    const char *lpad[] = {"     ", "     ", "     "};
    const char *rpad[] = {"      ", "     ", "      "};
    const char *edge = is_sel ? CYAN : GRAY;
    const char *title = (t->state == TASK_EMPTY) ? task_titles[idx + 1] : t->name;

    printf("%s  ╭────────────────────────────────────────────────────╮%s\033[K\n", edge, END);
    printf("\033[2K%s  │%s %s%d%s\033[26G%s%s%s",
           edge, END,
           is_sel ? CYAN : GRAY, idx + 1, END,
           is_sel ? HOT : DIM, title, END);
    if (t->state != TASK_EMPTY) {
        const char *st_text = "运行中";
        const char *st_col = GREEN;
        if (t->state == TASK_PAUSED) {
            st_text = "已暂停";
            st_col = YELLOW;
        } else if (t->state == TASK_DONE) {
            st_text = "已完成";
            st_col = CYAN;
        } else if (t->state == TASK_FAILED) {
            st_text = "失败";
            st_col = RED;
        } else if (t->state == TASK_KILLED) {
            st_text = "已终止";
            st_col = RED;
        }
        printf("\033[48G%s%s%s", st_col, st_text, END);
    }
    printf("\033[%dG%s│%s\033[K\n", CARD_RIGHT_COL, edge, END);

    if (t->state != TASK_EMPTY) {
        char info[160], clipped[120];
        if (!t->exited && is_task_active(t)) {
            long sec = calc_elapsed(&t->start_mono);
            char mem[16];
            if (t->vm_rss_kb >= 0)
                snprintf(mem, sizeof mem, "%.1fM", (double)t->vm_rss_kb / 1024.0);
            else
                snprintf(mem, sizeof mem, "-");
            const char *pstate = t->proc_state[0] ? t->proc_state : "-";
            const char *sc = (pstate[0] == 'T') ? YELLOW : DIM;
            snprintf(info, sizeof info, "PID:%ld  %s  %02ld:%02ld  内存:%s",
                     (long)t->pid, pstate, sec / 60, sec % 60, mem);
            clip_utf8_cols(info, clipped, sizeof clipped, 48);
            printf("\033[2K%s  │%s  %s%s%s\033[%dG%s│%s\033[K\n",
                   edge, END, sc, clipped, END, CARD_RIGHT_COL, edge, END);
        } else {
            const char *res = t->result[0] ? t->result : "回收中";
            snprintf(info, sizeof info, "PID:%ld  %s  耗时:%02ld:%02ld",
                     (long)t->pid, res, t->elapsed_sec / 60, t->elapsed_sec % 60);
            clip_utf8_cols(info, clipped, sizeof clipped, t->err_lines > 0 ? 41 : 48);
            printf("\033[2K%s  │%s  %s%s%s", edge, END, DIM, clipped, END);
            if (t->err_lines > 0)
                printf(" %sERR:%d%s", RED, t->err_lines, END);
            printf("\033[%dG%s│%s\033[K\n", CARD_RIGHT_COL, edge, END);
        }
    }

    printf("%s  ├─────────────────┬────────────────┬─────────────────┤%s\033[K\n", edge, END);
    printf("%s  │%s", edge, END);
    for (int j = 0; j < 3; j++) {
        int active_btn = is_sel && is_task_active(t) && selected_action == j;
        printf("%s%s%s%s%s%s%s│%s",
               lpad[j], colors[j], active_btn ? "\033[7m" : "",
               buttons[j], END, rpad[j], edge, END);
    }
    printf("\033[K\n%s  ╰────────────────────────────────────────────────────╯%s\033[K\n", edge, END);
}

/* 同宽 54 列显性 5 按钮工具栏，同样 360° 全包边着色。 */
static void render_toolbar(int is_sel)
{
    const char *labels[TOOLBAR_COUNT] = {
        "L 日志", "C 拓展(smenu)", "N 并发报时", "X 清空", "Q 退出"
    };
    const char *edge = is_sel ? CYAN : GRAY;

    printf("%s  ╭────────────────────────────────────────────────────╮%s\033[K\n", edge, END);
    printf("\033[2K%s  │%s  ", edge, END);
    for (int j = 0; j < TOOLBAR_COUNT; j++) {
        int active_btn = is_sel && toolbar_idx == j;
        const char *col = active_btn ? HOT : (j == 4 ? RED : DIM);
        printf("%s%s%s%s", col, labels[j], END, j + 1 < TOOLBAR_COUNT ? "  " : "");
    }
    printf("\033[%dG%s│%s\033[K\n", CARD_RIGHT_COL, edge, END);
    printf("%s  ╰────────────────────────────────────────────────────╯%s\033[K\n", edge, END);
}

static void render_dashboard(int rows, int cols)
{
    // 标题和提示 2 行、每张卡片 5 行、有任务的卡片再加 1 行、
    // 工具栏 3 行、输出标题 1 行。末行不换行，避免推动终端滚屏。
    int fixed_rows = 2 + MAX_TASKS * 5 + 3 + 1;
    for (int i = 0; i < MAX_TASKS; i++)
        fixed_rows += tasks[i].state != TASK_EMPTY;

    if (rows < fixed_rows || cols < CARD_RIGHT_COL) {
        char message[120];
        clip_utf8_cols("请放大终端窗口以显示控制台（Q 退出）",
                       message, sizeof message, cols);
        printf("\033[H%s\033[J", message);
        return;
    }

    int active = active_task_count();
    printf("\033[H" CYAN "  smenu" END "  /  Linux 任务调度控制台");
    printf("\033[45G%s活跃: %d/%d%s\033[K\n",
           active > 0 ? GREEN : GRAY, active, MAX_TASKS, END);
    if (notice[0]) {
        char clipped[120];
        clip_utf8_cols(notice, clipped, sizeof clipped, cols - 2);
        printf("  %s%s%s\033[K\n", YELLOW, clipped, END);
    } else
        printf("  %s↑↓ 选卡片或工具栏  ←→ 选按钮  Enter 确认  p/r/k 控任务%s\033[K\n",
               GRAY, END);

    for (int i = 0; i < MAX_TASKS; i++)
        render_card(i, &tasks[i], selected_row == i);
    render_toolbar(selected_row == MAX_TASKS);

    if (feed_count > 0) {
        printf(CYAN "  ── 实时输出（双管道按行标注）──" END "\033[K");
        int visible = rows - fixed_rows;
        int first = feed_count > visible ? feed_count - visible : 0;
        for (int i = first; i < feed_count; i++) {
            char clipped[160];
            clip_utf8_cols(feed[i], clipped, sizeof clipped, cols - 2);
            printf("\n  %s%s%s\033[K", DIM, clipped, END);
        }
    } else {
        printf("  %s── 实时输出：暂无（启动任务后在此滚动显示）──%s\033[K",
               GRAY, END);
    }
    printf("\033[J");
}

/* 拓展命令入口：直接回车打开内置实用菜单（smenu），手输命令仅作拓展。 */
static int commands(char *selected_command, size_t size)
{
    char line[1024], choice[1024];
    static const char *preset_items =
        "pwd\n"
        "ls -l upstream/smenu.c missing-demo.txt\n"
        "uname -a\n"
        "uptime\n"
        "df -h .\n"
        "free -h\n";

    puts(CYAN "\n  拓展命令" END "（原版 smenu 菜单）");
    puts("  直接回车：打开内置常用命令菜单（含正常/错误双输出示例）");
    printf("  也可输入自定义命令（逗号分隔），输入 q 返回\n  > ");
    if (!fgets(line, sizeof line, stdin))
        return 0;
    if (line[0] == '\n') {
        setenv("SMENU_ITEMS", preset_items, 1);
    } else {
        if (!strchr(line, '\n')) {
            int c;
            while ((c = getchar()) != '\n' && c != EOF) {}
            puts("命令过长，已取消。");
            return 0;
        }
        if ((line[0] == 'q' || line[0] == 'Q') && line[1] == '\n')
            return 0;
        char sep = strchr(line, ',') ? ',' : ' ';
        for (char *p = line; *p; p++)
            if (*p == sep)
                *p = '\n';
        setenv("SMENU_ITEMS", line, 1);
    }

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
        return "拓展命令";
    if (choice >= '1' && choice <= '4')
        return task_titles[choice - '0'];
    return "未知任务";
}

/* 保留精确 PID 日志匹配。 */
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
    char line[1024], matched_pids[256][24];
    int matched_count = 0, show_record = filter[0] == '\0', found = 0;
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
                if (extract_log_pid(line, pid, sizeof pid) &&
                    ((only_digits && strcmp(pid, filter) == 0) ||
                     (!only_digits && pid_in_list(matched_pids, matched_count, pid)))) {
                    fputs(line, stdout);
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
            strftime(clock_buf, sizeof clock_buf, "%H:%M:%S", localtime(&now));
            printf("第 %d 次报时  %s\n", i, clock_buf);
            fflush(stdout);
        }
        _exit(0);
    }
    if (choice == '2') {
        /* 只测本机回环，离线也能观察序号和往返延迟。 */
        execlp("ping", "ping", "-n", "-c", "60", "127.0.0.1", (char *)NULL);
    } else if (choice == '3') {
        /* 每次重新打开当前目录，统计顶层条目，跳过 . 和 ..。 */
        int previous = -1;
        for (int i = 1; i <= 60; i++) {
            DIR *dir = opendir(".");
            if (!dir) {
                perror("打开目录");
                _exit(1);
            }
            int entries = 0;
            struct dirent *item;
            errno = 0;
            while ((item = readdir(dir)) != NULL)
                if (strcmp(item->d_name, ".") && strcmp(item->d_name, ".."))
                    entries++;
            if (errno) {
                perror("读取目录");
                closedir(dir);
                _exit(1);
            }
            closedir(dir);
            printf("扫描 %d/60  目录条目 %d  变化 %+d\n", i, entries,
                   previous < 0 ? 0 : entries - previous);
            previous = entries;
            if (i < 60)
                sleep(2);
        }
        _exit(0);
    } else if (choice == '5') {
        execlp("sh", "sh", "-c", custom_cmd, (char *)NULL);
        perror("执行拓展命令");
        _exit(127);
    }
    perror("执行命令");
    _exit(1);
}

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

static void terminate_task(const struct Task *t)
{
    if (t->exited || t->pid <= 0)
        return;
    send_task_signal(t, SIGTERM);
    send_task_signal(t, SIGCONT);
}

/* 只有子进程已 waitpid 回收且双管道均 EOF，才定稿并允许槽位复用。 */
static void maybe_finalize_task(struct Task *t)
{
    if (!t->exited || t->out.fd >= 0 || t->err.fd >= 0 || !is_task_active(t))
        return;
    if (WIFEXITED(t->wait_status)) {
        int code = WEXITSTATUS(t->wait_status);
        t->state = code == 0 ? TASK_DONE : TASK_FAILED;
        snprintf(t->result, sizeof t->result, "退出码 %d", code);
    } else {
        t->state = TASK_KILLED;
        snprintf(t->result, sizeof t->result, "信号 %d", WTERMSIG(t->wait_status));
    }
    snprintf(t->proc_state, sizeof t->proc_state, "-");
    t->vm_rss_kb = -1;
    t->done_seq = ++done_counter;
    if (t->state == TASK_DONE)
        append_log_fmt("[PID=%ld] 任务结束：已完成，%s\n", (long)t->pid, t->result);
    else if (t->state == TASK_FAILED)
        append_log_fmt("[PID=%ld] 任务结束：执行失败，%s\n", (long)t->pid, t->result);
    else
        append_log_fmt("[PID=%ld] 任务结束：已终止，%s\n", (long)t->pid, t->result);
    push_feed("[%d] PID=%ld %s", t->slot, (long)t->pid, t->result);
}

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
                snprintf(tasks[i].proc_state, sizeof tasks[i].proc_state, "-");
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
    push_feed("[%d] %s%s", t->slot, tag, sb->partial);
    if (is_err)
        t->err_lines++;
    sb->partial_len = 0;
}

/* 双管道各自维护行首状态，避免 read() 分块把标签插在半行中间。 */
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

/* 预设任务优先用对应卡片槽位；该槽正在运行时自动借用其他空闲或已结束槽位。 */
static int find_slot_for(int choice)
{
    if (choice >= '1' && choice <= '3') {
        int pref = choice - '1';
        if (is_task_reusable(&tasks[pref]))
            return pref;
    }
    for (int i = 0; i < MAX_TASKS; i++)
        if (tasks[i].state == TASK_EMPTY)
            return i;
    int best = -1;
    for (int i = 0; i < MAX_TASKS; i++)
        if (is_task_reusable(&tasks[i]) &&
            (best < 0 || tasks[i].done_seq < tasks[best].done_seq))
            best = i;
    return best;
}

static int submit_task(int choice, int interval, int count, const char *custom_cmd)
{
    int idx = find_slot_for(choice);
    if (idx < 0) {
        set_notice("最多同时运行 %d 个任务，请先终止或等待结束", MAX_TASKS);
        return 0;
    }
    int out_pipe[2], err_pipe[2];
    if (pipe(out_pipe) < 0) {
        set_notice("创建 stdout 管道失败");
        return 0;
    }
    if (pipe(err_pipe) < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        set_notice("创建 stderr 管道失败");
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
        set_notice("fork 失败");
        return 0;
    }
    if (pid == 0) {
        if (setpgid(0, 0) < 0)
            _exit(1);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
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
    t->pid = pid;
    t->pgid = pid;
    t->out.fd = out_pipe[0];
    t->out.at_line_start = 1;
    t->err.fd = err_pipe[0];
    t->err.at_line_start = 1;
    t->vm_rss_kb = -1;
    clock_gettime(CLOCK_MONOTONIC, &t->start_mono);
    update_proc_info(t);

    selected_row = idx;
    selected_action = 0;
    notice[0] = '\0';

    time_t now = time(NULL);
    if (choice == '5' && custom_cmd)
        append_log_fmt("\n任务 %s [%s]  PID=%ld  %s",
                       t->name, custom_cmd, (long)pid, ctime(&now));
    else
        append_log_fmt("\n任务 %s  PID=%ld  %s", t->name, (long)pid, ctime(&now));
    if (choice == '1')
        append_log_fmt("报时间隔 %d 秒，共 %d 次\n", interval, count);
    return 1;
}

static void control_task(struct Task *t, int cmd)
{
    if (t->exited || !is_task_active(t))
        return;
    if (cmd == 'p' || cmd == 'P') {
        if (send_task_signal(t, SIGSTOP) == 0) {
            t->state = TASK_PAUSED;
            selected_action = 1;
            update_proc_info(t);
            notice[0] = '\0';
        }
    } else if (cmd == 'r' || cmd == 'R') {
        if (send_task_signal(t, SIGCONT) == 0) {
            t->state = TASK_RUNNING;
            selected_action = 0;
            update_proc_info(t);
            notice[0] = '\0';
        }
    } else if (cmd == 'k' || cmd == 'K') {
        terminate_task(t);
        notice[0] = '\0';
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
    if (cleared > 0)
        set_notice("已清空 %d 个已结束任务槽", cleared);
    else
        set_notice("当前没有已结束的任务槽可清空");
}

/* 退出前温和终止并排空管道，1 秒后兜底 SIGKILL。 */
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
        int fslot[MAX_TASKS * 2], ferr[MAX_TASKS * 2];
        nfds_t nfds = 0;
        for (int i = 0; i < MAX_TASKS; i++) {
            if (tasks[i].out.fd >= 0) {
                fds[nfds] = (struct pollfd){tasks[i].out.fd, POLLIN, 0};
                fslot[nfds] = i;
                ferr[nfds++] = 0;
            }
            if (tasks[i].err.fd >= 0) {
                fds[nfds] = (struct pollfd){tasks[i].err.fd, POLLIN, 0};
                fslot[nfds] = i;
                ferr[nfds++] = 1;
            }
        }
        if (nfds > 0) {
            if (poll(fds, nfds, 50) > 0) {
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
        if (t->out.fd >= 0) { close(t->out.fd); t->out.fd = -1; }
        if (t->err.fd >= 0) { close(t->err.fd); t->err.fd = -1; }
        maybe_finalize_task(t);
    }
}

static void launch_preset(int choice, int *need_full_clear)
{
    int interval = 2, count = 30;
    if (choice == '1' && active_task_count() == 0) {
        keyboard(0);
        printf("\033[2J\033[H");
        int ok = timer_settings(&interval, &count);
        keyboard(1);
        *need_full_clear = 1;
        if (!ok)
            return;
    }
    submit_task(choice, interval, count, NULL);
}

static void trigger_toolbar_item(int idx, int *need_full_clear)
{
    if (idx == 0) {
        if (active_task_count() > 0) {
            set_notice("有任务运行中，请先结束或按 K 终止后再查看日志");
            return;
        }
        keyboard(0);
        printf("\033[2J\033[H");
        show_log();
        printf("\n  回车返回菜单 ");
        getchar();
        keyboard(1);
        *need_full_clear = 1;
        notice[0] = '\0';
    } else if (idx == 1) {
        if (active_task_count() > 0) {
            set_notice("有任务运行中，请先结束或按 K 终止后再打开 smenu 菜单");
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
    } else if (idx == 2) {
        submit_task('1', 2, 30, NULL);
    } else if (idx == 3) {
        clear_finished_slots();
    } else if (idx == 4) {
        stop_requested = 1;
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
        selected_row = (selected_row + MAX_TASKS) % (MAX_TASKS + 1);
        return;
    }
    if (c == 256 + 'B') {
        selected_row = (selected_row + 1) % (MAX_TASKS + 1);
        return;
    }
    if (c == 256 + 'C') {
        if (selected_row == MAX_TASKS)
            toolbar_idx = (toolbar_idx + 1) % TOOLBAR_COUNT;
        else
            selected_action = (selected_action + 1) % 3;
        return;
    }
    if (c == 256 + 'D') {
        if (selected_row == MAX_TASKS)
            toolbar_idx = (toolbar_idx + TOOLBAR_COUNT - 1) % TOOLBAR_COUNT;
        else
            selected_action = (selected_action + 2) % 3;
        return;
    }
    if (c == '\n') {
        if (selected_row == MAX_TASKS)
            trigger_toolbar_item(toolbar_idx, need_full_clear);
        else if (is_task_active(&tasks[selected_row]))
            control_task(&tasks[selected_row], "prk"[selected_action]);
        else
            launch_preset('1' + selected_row, need_full_clear);
        return;
    }
    if (c == 'p' || c == 'P' || c == 'r' || c == 'R' || c == 'k' || c == 'K') {
        if (selected_row < MAX_TASKS)
            control_task(&tasks[selected_row], c);
        return;
    }
    if (c == 'n' || c == 'N') {
        trigger_toolbar_item(2, need_full_clear);
        return;
    }
    if (c == 'x' || c == 'X') {
        trigger_toolbar_item(3, need_full_clear);
        return;
    }
    if (c >= '1' && c <= '3') {
        launch_preset(c, need_full_clear);
        return;
    }
    if (c == 'c' || c == 'C') {
        trigger_toolbar_item(1, need_full_clear);
        return;
    }
    if (c == 'l' || c == 'L') {
        trigger_toolbar_item(0, need_full_clear);
    }
}

static void run_dashboard(void)
{
    struct timespec last_refresh;
    clock_gettime(CLOCK_MONOTONIC, &last_refresh);
    int need_redraw = 1, need_full_clear = 1;
    int rows = 24, cols = 80;
    keyboard(1);

    while (!stop_requested) {
        if (sigchld_flag) {
            reap_children();
            need_redraw = 1;
        }
        struct pollfd fds[1 + MAX_TASKS * 2];
        int fslot[1 + MAX_TASKS * 2], ferr[1 + MAX_TASKS * 2];
        nfds_t nfds = 0;

        fds[nfds] = (struct pollfd){STDIN_FILENO, POLLIN, 0};
        fslot[nfds] = -1;
        ferr[nfds++] = 0;

        for (int i = 0; i < MAX_TASKS; i++) {
            if (tasks[i].out.fd >= 0) {
                fds[nfds] = (struct pollfd){tasks[i].out.fd, POLLIN, 0};
                fslot[nfds] = i;
                ferr[nfds++] = 0;
            }
            if (tasks[i].err.fd >= 0) {
                fds[nfds] = (struct pollfd){tasks[i].err.fd, POLLIN, 0};
                fslot[nfds] = i;
                ferr[nfds++] = 1;
            }
        }

        struct winsize size;
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 &&
            size.ws_row && size.ws_col &&
            (rows != size.ws_row || cols != size.ws_col)) {
            rows = size.ws_row;
            cols = size.ws_col;
            need_redraw = need_full_clear = 1;
        }

        if (need_redraw) {
            if (need_full_clear) {
                printf("\033[2J\033[H");
                need_full_clear = 0;
            }
            render_dashboard(rows, cols);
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
            handle_key_event(key(), &need_full_clear);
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
    if (tcgetattr(STDIN_FILENO, &normal) < 0)
        return 1;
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
    printf("\033[2J\033[H");
    return 0;
}
