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
#define SAMPLE_MS 200       /* 吞吐 / 时间轴采样周期 */
#define SPARK_N 14          /* 吞吐曲线点数 */
#define TL_N 10             /* 状态时间轴格数 */
#define KEY_PGUP 1001       /* key() 对 PgUp 的返回值 */
#define KEY_PGDN 1002       /* key() 对 PgDn 的返回值 */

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
    double start_ts;        /* CLOCK_MONOTONIC 起点（秒） */
    double paused_secs;     /* 累计暂停时长（秒） */
    double pause_started;   /* 这一段暂停的开始时刻 */
    int paused_timing;      /* 1 表示正在累计暂停 */
    int choice;             /* 1 报时 / 2 磁盘 / 3 内存 / 5 拓展命令 */
    int interval;           /* 报时间隔（秒） */
    int count;              /* 报时总次数 */
    int prog_cur;           /* 已完成的报时次数 */
    double prog_mark;       /* 上次报时时的有效运行时刻 */
    unsigned long tick_bytes;   /* 本采样窗口内读到的字节数 */
    unsigned long peak_bytes;   /* 单窗口峰值字节数 */
    unsigned long spark[SPARK_N];
    char tl[TL_N];          /* 'R' 运行 / 'P' 暂停 / ' ' 初始 */
    int total_lines;        /* 已完成输出行数 */
    unsigned long long total_bytes;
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
    /* 读到 ESC 后再收完整转义序列：方向键 3 字节，PgUp/PgDn 是 ESC [ 5 ~ 四字节 */
    unsigned char seq[8];
    int len = 0;
    struct pollfd in = {STDIN_FILENO, POLLIN, 0};
    while (len < 7) {
        if (poll(&in, 1, 50) <= 0 || read(STDIN_FILENO, &ch, 1) != 1)
            break;
        seq[len++] = ch;
        if (len == 1 && ch != '[' && ch != 'O')
            break;
        if (len >= 2 && (ch == '~' || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')))
            break;
    }
    if (len == 0)
        return 0;                       /* 单独一个 Esc */
    if (len == 2 && (seq[0] == '[' || seq[0] == 'O'))
        return 256 + seq[1];            /* 方向键：256+'A'.. */
    if (len == 3 && seq[0] == '[' && seq[1] == '5')
        return KEY_PGUP;
    if (len == 3 && seq[0] == '[' && seq[1] == '6')
        return KEY_PGDN;
    return 0;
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

static double mono_now(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static void settle_pause(struct Task *t)
{
    if (t->paused_timing) {
        t->paused_secs += mono_now() - t->pause_started;
        t->paused_timing = 0;
    }
}

/* 有效运行时间：扣除暂停的几段，暂停期间读数完全冻结。 */
static double active_elapsed(const struct Task *t)
{
    double now = mono_now();
    double e = now - t->start_ts - t->paused_secs;
    if (t->paused_timing)
        e -= now - t->pause_started;
    return e > 0 ? e : 0;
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

/* 只有运行 / 暂停中的卡片才展开两行仪表，结束的卡片保持紧凑定格。 */
static int task_show_meters(const struct Task *t)
{
    return t->state != TASK_EMPTY && is_task_active(t) && !t->exited;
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

/* 每 SAMPLE_MS 推一格吞吐曲线与状态时间轴：运行记 R，暂停记 P。 */
static void sample_active_tasks(void)
{
    for (int i = 0; i < MAX_TASKS; i++) {
        struct Task *t = &tasks[i];
        if (t->state == TASK_EMPTY || t->exited || !is_task_active(t))
            continue;
        memmove(t->spark, t->spark + 1, sizeof(t->spark) - sizeof(t->spark[0]));
        t->spark[SPARK_N - 1] = t->tick_bytes;
        if (t->tick_bytes > t->peak_bytes)
            t->peak_bytes = t->tick_bytes;
        t->tick_bytes = 0;
        memmove(t->tl, t->tl + 1, TL_N - 1);
        t->tl[TL_N - 1] = (t->state == TASK_PAUSED) ? 'P' : 'R';
    }
}

/* 把字节速率格式化成最多 7 列的短文本。 */
static void fmt_rate(unsigned long bps, char *out, size_t cap)
{
    if (bps < 1000UL)
        snprintf(out, cap, "%luB/s", bps);
    else if (bps < 100000UL)
        snprintf(out, cap, "%.1fK/s", (double)bps / 1000.0);
    else
        snprintf(out, cap, "%.0fK/s", (double)bps / 1000.0);
}

/* 用 ▁▂▃▄▅▆▇█ 画最近 SPARK_N 个采样窗口的相对吞吐。 */
static void render_spark(const unsigned long *spark, int n, char *out, size_t cap)
{
    static const char *bars[8] = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    unsigned long mx = 0;
    for (int i = 0; i < n; i++)
        if (spark[i] > mx)
            mx = spark[i];
    size_t o = 0;
    for (int i = 0; i < n && o + 4 < cap; i++) {
        int lv = 0;
        if (mx > 0 && spark[i] > 0) {
            lv = (int)(spark[i] * 7UL / mx);
            if (lv < 1)
                lv = 1;
        }
        memcpy(out + o, bars[lv], 3);
        o += 3;
    }
    out[o] = '\0';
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
            long sec = (long)active_elapsed(t);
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

    /* 两行实时仪表：进度条（报时含下次倒计时）+ 吞吐曲线 / 状态时间轴 */
    if (task_show_meters(t)) {
        const int bar_w = 14;
        char label[32], extra[32], spark[SPARK_N * 3 + 1], peak[32], pclip[32];
        if (t->choice == '1' || t->choice == '3') {
            int pct = t->count > 0 ? t->prog_cur * 100 / t->count : 0;
            int filled = t->count > 0 ? pct * bar_w / 100 : 0;
            if (filled > bar_w)
                filled = bar_w;
            snprintf(label, sizeof label, "第%d/%d次", t->prog_cur, t->count);
            double left = (double)t->interval - (active_elapsed(t) - t->prog_mark);
            if (left < 0)
                left = 0;
            if (t->prog_cur >= t->count)
                snprintf(extra, sizeof extra, "收尾中");
            else
                snprintf(extra, sizeof extra, "下次 %.1fs", left);
            printf("\033[2K%s  │%s  %s进度 %s%s%s%s ", edge, END, GRAY, END, DIM, label, END);
            printf("%s", t->state == TASK_PAUSED ? YELLOW : GREEN);
            for (int i = 0; i < bar_w; i++)
                fputs(i < filled ? "█" : "░", stdout);
            printf("%s %3d%%   %s%s%s", END, pct, GRAY, extra, END);
        } else {
            int span = bar_w - 2;
            int pos = span > 0 ? (int)(active_elapsed(t) * 6.0) % (2 * span) : 0;
            if (pos > span)
                pos = 2 * span - pos;
            snprintf(extra, sizeof extra, "输出 %d 行", t->total_lines);
            printf("\033[2K%s  │%s  %s进度 %s%s执行中%s ", edge, END, GRAY, END, DIM, END);
            printf("%s", t->state == TASK_PAUSED ? YELLOW : CYAN);
            for (int i = 0; i < bar_w; i++)
                fputs(i == pos || i == pos + 1 ? "█" : "░", stdout);
            printf("%s  %s%s%s", END, GRAY, extra, END);
        }
        printf("\033[%dG%s│%s\033[K\n", CARD_RIGHT_COL, edge, END);

        render_spark(t->spark, SPARK_N, spark, sizeof spark);
        fmt_rate(t->peak_bytes * (1000UL / SAMPLE_MS), peak, sizeof peak);
        clip_utf8_cols(peak, pclip, sizeof pclip, 7);
        printf("\033[2K%s  │%s  %s吞吐 %s", edge, END, GRAY, END);
        printf("%s%s%s", t->state == TASK_PAUSED ? GRAY : CYAN, spark, END);
        printf("%s 峰值 %s%s%s", GRAY, END, pclip, END);
        printf("  %s状态 %s", GRAY, END);
        for (int i = 0; i < TL_N; i++) {
            char c = t->tl[i];
            if (c == 'R')
                printf("%s█%s", GREEN, END);
            else if (c == 'P')
                printf("%s▒%s", YELLOW, END);
            else
                printf("%s·%s", GRAY, END);
        }
        printf("\033[%dG%s│%s\033[K\n", CARD_RIGHT_COL, edge, END);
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
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].state != TASK_EMPTY)
            fixed_rows++;
        if (task_show_meters(&tasks[i]))
            fixed_rows += 2;
    }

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

/* ===================== 任务日志浏览器 ===================== */

#define MAX_LOG_RECS 200
#define MAX_LOG_LINES 6000
#define LOG_LINE_LEN 1024
#define WRAP_SEGS 4096
#define WRAP_LEN 640

struct LogRec {
    char name[64];
    char pid[24];
    char when[24];
    char status[16];
    char result[32];
    char duration[12];
    int ok;                 /* 1 成功 / 0 失败或终止 / -1 未结束或未知 */
    int first_line;         /* 在 log_lines 中的起始下标 */
    int line_count;
};

struct LogView {
    int sel, top, scroll, hits, jump;
    int searching;
    int wrap_sel, wrap_width;
    char filter[64];
    char search_buf[64];
};

static char log_lines[MAX_LOG_LINES][LOG_LINE_LEN];
static struct LogRec log_recs[MAX_LOG_RECS];
static int log_rec_count;
static int log_line_count;

static char log_wrap[WRAP_SEGS][WRAP_LEN];
static unsigned char log_wrap_kind[WRAP_SEGS];   /* 0 标准输出 / 1 成功 / 2 错误 / 3 说明 */
static int log_wrap_count;

static int decode_utf8(const char *s, unsigned int *cp)
{
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *cp = ((unsigned int)(c & 0x1F) << 6) | (unsigned int)(s[1] & 0x3F);
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *cp = ((unsigned int)(c & 0x0F) << 12) |
              ((unsigned int)(s[1] & 0x3F) << 6) | (unsigned int)(s[2] & 0x3F);
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 &&
        (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *cp = ((unsigned int)(c & 0x07) << 18) | ((unsigned int)(s[1] & 0x3F) << 12) |
              ((unsigned int)(s[2] & 0x3F) << 6) | (unsigned int)(s[3] & 0x3F);
        return 4;
    }
    *cp = c;
    return 1;
}

/* 终端列宽：CJK 全角占 2 列；制表/方块/箭头/勾叉等符号占 1 列。 */
static int cp_width(unsigned int cp)
{
    if (cp < 0x20 || cp == 0x7F)
        return 0;
    if (cp < 0x7F)
        return 1;
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

static int text_cols(const char *s)
{
    int cols = 0;
    while (*s) {
        unsigned int cp;
        int len = decode_utf8(s, &cp);
        cols += cp_width(cp);
        s += len;
    }
    return cols;
}

static void clip_width(const char *src, char *dst, size_t cap, int max_cols)
{
    size_t o = 0;
    int cols = 0;
    if (cap == 0)
        return;
    while (*src && o + 1 < cap) {
        unsigned int cp;
        int len = decode_utf8(src, &cp);
        int w = cp_width(cp);
        if (cols + w > max_cols)
            break;
        if (w == 0) {
            src += len;
            continue;
        }
        if (o + (size_t)len >= cap)
            break;
        memcpy(dst + o, src, (size_t)len);
        o += (size_t)len;
        cols += w;
        src += len;
    }
    dst[o] = '\0';
}

static void print_cell(const char *s, int width)
{
    if (width < 0)
        width = 0;
    char buf[LOG_LINE_LEN + 1];
    clip_width(s, buf, sizeof buf, width);
    fputs(buf, stdout);
    int w = text_cols(buf);
    for (int i = w; i < width; i++)
        putchar(' ');
}

static int ascii_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}

static const char *find_ci(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    if (nl == 0)
        return hay;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               ascii_lower((unsigned char)p[i]) == ascii_lower((unsigned char)needle[i]))
            i++;
        if (i == nl)
            return p;
    }
    return NULL;
}

static int is_log_header(const char *line)
{
    return strncmp(line, "任务 ", strlen("任务 ")) == 0 && strstr(line, "PID=") != NULL;
}

static void copy_field(const char *src, size_t len, char *dst, size_t cap)
{
    if (cap == 0)
        return;
    while (len > 0 && (*src == ' ' || *src == '\t')) {
        src++;
        len--;
    }
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\t'))
        len--;
    if (len >= cap)
        len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static int month_index(const char *mon)
{
    static const char *names[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    for (int i = 0; i < 12; i++)
        if (strncmp(mon, names[i], 3) == 0)
            return i + 1;
    return 0;
}

/* 解析一行 "任务 名称  PID=123  Sun Dec 28 21:35:20 2026"。 */
static void parse_log_header(const char *line, struct LogRec *r)
{
    const char *p = line + strlen("任务 ");
    const char *pidmark = strstr(p, "PID=");
    if (!pidmark)
        return;
    const char *name_end = pidmark;
    while (name_end > p && (name_end[-1] == ' ' || name_end[-1] == '\t'))
        name_end--;
    const char *br = memchr(p, '[', (size_t)(name_end - p));
    if (br) {
        const char *be = memchr(br, ']', (size_t)(name_end - br));
        if (be)
            name_end = br;
    }
    copy_field(p, (size_t)(name_end - p), r->name, sizeof r->name);
    const char *pid = pidmark + 4;
    size_t plen = strcspn(pid, " \t\r\n");
    if (plen >= sizeof r->pid)
        plen = sizeof r->pid - 1;
    memcpy(r->pid, pid, plen);
    r->pid[plen] = '\0';

    char mon[8] = "", hms[16] = "";
    int day = 0;
    const char *date = pid + plen;
    if (sscanf(date, " %*s %7s %d %15s", mon, &day, hms) == 3) {
        int m = month_index(mon);
        char hm[8] = "";
        memcpy(hm, hms, 5);
        hm[5] = '\0';
        if (m > 0)
            snprintf(r->when, sizeof r->when, "%02d-%02d %s", m, day, hm);
        else
            snprintf(r->when, sizeof r->when, "%.18s", hms);
    } else {
        r->when[0] = '\0';
    }
    snprintf(r->status, sizeof r->status, "未结束");
    snprintf(r->result, sizeof r->result, "-");
    snprintf(r->duration, sizeof r->duration, "--:--");
    r->ok = -1;
}

/* 从 "任务结束：..." 一行提取状态、退出码/信号和耗时。 */
static void parse_log_end(struct LogRec *r, const char *line)
{
    const char *p = strstr(line, "任务结束");
    if (!p)
        return;
    if (strstr(p, "已完成")) {
        snprintf(r->status, sizeof r->status, "已完成");
        r->ok = 1;
    } else if (strstr(p, "执行失败")) {
        snprintf(r->status, sizeof r->status, "失败");
        r->ok = 0;
    } else if (strstr(p, "已终止")) {
        snprintf(r->status, sizeof r->status, "终止");
        r->ok = 0;
    } else if (strstr(p, "退出码")) {
        int code = 0;
        if (sscanf(strstr(p, "退出码") + strlen("退出码"), " %d", &code) == 1) {
            r->ok = (code == 0);
            snprintf(r->status, sizeof r->status, "%s", code == 0 ? "已完成" : "失败");
        }
    } else if (strstr(p, "信号")) {
        r->ok = 0;
        snprintf(r->status, sizeof r->status, "终止");
    }
    const char *res = strstr(p, "退出码");
    size_t skip = strlen("退出码");
    if (!res) {
        res = strstr(p, "信号");
        skip = strlen("信号");
    }
    if (res) {
        const char *e = res + skip;
        while (*e && (unsigned char)*e < 0x80 && *e != ',' && *e != '\n' && *e != '\r' &&
               (size_t)(e - res) < sizeof r->result - 1)
            e++;
        copy_field(res, (size_t)(e - res), r->result, sizeof r->result);
    }
    const char *dur = strstr(p, "耗时");
    if (dur) {
        dur += strlen("耗时");
        while (*dur == ' ' || *dur == '\t')
            dur++;
        size_t dl = 0;
        while (dur[dl] && dur[dl] != '\n' && dur[dl] != '\r' && dur[dl] != ' ' && dl < 10)
            dl++;
        if (dl > 0 && dl < sizeof r->duration) {
            memcpy(r->duration, dur, dl);
            r->duration[dl] = '\0';
        }
    }
}

static int record_matches(const struct LogRec *r, const char *filter)
{
    if (!filter[0])
        return 1;
    if (find_ci(r->name, filter) || find_ci(r->pid, filter) ||
        find_ci(r->status, filter) || find_ci(r->result, filter))
        return 1;
    for (int i = 0; i < r->line_count; i++)
        if (find_ci(log_lines[r->first_line + i], filter))
            return 1;
    return 0;
}

static int load_log_file(void)
{
    log_rec_count = 0;
    log_line_count = 0;
    FILE *fp = fopen("tasks.log", "r");
    if (!fp)
        return -1;
    char raw[LOG_LINE_LEN];
    struct LogRec *cur = NULL;
    while (fgets(raw, sizeof raw, fp)) {
        raw[strcspn(raw, "\r\n")] = '\0';
        char clean[LOG_LINE_LEN];
        size_t o = 0;
        for (size_t i = 0; raw[i] && o + 1 < sizeof clean; i++) {
            unsigned char c = (unsigned char)raw[i];
            if (c == '\t')
                c = ' ';
            if (c < 0x20)
                continue;
            clean[o++] = (char)c;
        }
        clean[o] = '\0';
        if (is_log_header(clean)) {
            if (log_rec_count >= MAX_LOG_RECS || log_line_count >= MAX_LOG_LINES)
                break;
            cur = &log_recs[log_rec_count++];
            memset(cur, 0, sizeof *cur);
            cur->first_line = log_line_count;
            parse_log_header(clean, cur);
        }
        if (log_line_count >= MAX_LOG_LINES)
            break;
        snprintf(log_lines[log_line_count], LOG_LINE_LEN, "%s", clean);
        if (cur && log_line_count >= cur->first_line) {
            cur->line_count++;
            parse_log_end(cur, clean);
        }
        log_line_count++;
    }
    fclose(fp);
    return log_rec_count;
}

static void wrap_push(const char *s, size_t len, unsigned char kind)
{
    if (log_wrap_count >= WRAP_SEGS)
        return;
    if (len >= WRAP_LEN)
        len = WRAP_LEN - 1;
    memcpy(log_wrap[log_wrap_count], s, len);
    log_wrap[log_wrap_count][len] = '\0';
    log_wrap_kind[log_wrap_count] = kind;
    log_wrap_count++;
}

/* 把选中记录的全部输出按 pane 宽度折行，并标出每一行的颜色类别。 */
static void build_wrap(const struct LogRec *r, int width)
{
    log_wrap_count = 0;
    if (width < 8)
        width = 8;
    for (int li = 0; li < r->line_count; li++) {
        const char *raw = log_lines[r->first_line + li];
        if (li == 0 && is_log_header(raw))
            continue;   /* 记录头已经在右侧摘要行里显示，不必重复 */
        const char *p = raw;
        unsigned char kind = 3;
        if (strstr(raw, "任务结束")) {
            kind = (strstr(raw, "已完成") || (strstr(raw, "退出码 0") && !strstr(raw, "执行失败"))) ? 1 : 2;
        } else if (strstr(raw, "[错误输出]")) {
            kind = 2;
        } else if (strstr(raw, "[标准输出]")) {
            kind = 0;
        }
        /* 详情里省掉 [PID=xxx] 前缀，记录头里已经显示 PID */
        if (strncmp(p, "[PID=", 5) == 0) {
            const char *e = strchr(p, ']');
            if (e)
                p = e + 1;
            while (*p == ' ')
                p++;
        }
        char seg[WRAP_LEN];
        size_t sl = 0, sp = 0;   /* sp：当前行最后一个空格之后的位置，用于按词折行 */
        int cols = 0;
        while (*p) {
            unsigned int cp;
            int len = decode_utf8(p, &cp);
            int w = cp_width(cp);
            if (w == 0) {
                if (cp == '\t' && cols + 1 <= width) {
                    seg[sl++] = ' ';
                    cols++;
                    sp = sl;
                }
                p += len;
                continue;
            }
            if (cols + w > width && cols > 0) {
                if (sp > 0 && sp < sl) {
                    char tail[WRAP_LEN];
                    size_t tlen = sl - sp;
                    memcpy(tail, seg + sp, tlen);
                    tail[tlen] = '\0';
                    wrap_push(seg, sp, kind);
                    memcpy(seg, tail, tlen);
                    sl = tlen;
                    cols = text_cols(tail);
                    sp = 0;
                    for (size_t k = 0; k < sl; k++)
                        if (seg[k] == ' ')
                            sp = k + 1;
                    if (cols + w > width && cols > 0) {
                        wrap_push(seg, sl, kind);
                        sl = 0;
                        cols = 0;
                        sp = 0;
                    }
                } else {
                    wrap_push(seg, sl, kind);
                    sl = 0;
                    cols = 0;
                    sp = 0;
                }
            }
            if (sl + (size_t)len >= sizeof seg)
                break;
            memcpy(seg + sl, p, (size_t)len);
            sl += (size_t)len;
            cols += w;
            if (cp == ' ')
                sp = sl;
            p += len;
        }
        wrap_push(seg, sl, kind);
    }
    if (log_wrap_count == 0)
        wrap_push("（无输出记录）", strlen("（无输出记录）"), 3);
}

static const char *wrap_color(unsigned char kind)
{
    if (kind == 1)
        return GREEN;
    if (kind == 2)
        return RED;
    if (kind == 3)
        return GRAY;
    return DIM;
}

/* 输出一条折行后的详情，搜索命中处黄底高亮，并补齐到右栏宽度。 */
static void print_wrapped(const char *s, int width, const char *filter, unsigned char kind)
{
    const char *base = wrap_color(kind);
    int used = text_cols(s);
    fputs(base, stdout);
    const char *p = s;
    if (filter[0]) {
        for (;;) {
            const char *m = find_ci(p, filter);
            if (!m)
                break;
            fwrite(p, 1, (size_t)(m - p), stdout);
            fputs("\033[1;30;103m", stdout);
            fwrite(m, 1, strlen(filter), stdout);
            fputs(END, stdout);
            fputs(base, stdout);
            p = m + strlen(filter);
        }
    }
    fputs(p, stdout);
    fputs(END, stdout);
    for (int i = used; i < width; i++)
        putchar(' ');
}

static void draw_log_browser(struct LogView *v, int rows, int cols)
{
    const int lw = 30;
    const int rw = cols - lw - 4;       /* 左右各留边距，避免写满最后一列触发自动换行 */
    const int body_rows = rows - 3;     /* 标题、分隔线、页脚各占 1 行 */
    const int detail_rows = body_rows - 1;

    if (v->sel >= log_rec_count)
        v->sel = log_rec_count - 1;
    if (v->sel < 0)
        v->sel = 0;

    int per_page = body_rows / 2;
    if (per_page < 1)
        per_page = 1;
    if (v->sel < v->top)
        v->top = v->sel;
    if (v->sel >= v->top + per_page)
        v->top = v->sel - per_page + 1;
    if (v->top > log_rec_count - per_page)
        v->top = log_rec_count - per_page;
    if (v->top < 0)
        v->top = 0;

    int sel = v->sel;
    if (log_rec_count > 0) {
        if (v->wrap_sel != sel || v->wrap_width != rw) {
            build_wrap(&log_recs[sel], rw);
            v->wrap_sel = sel;
            v->wrap_width = rw;
        }
    } else {
        log_wrap_count = 0;
    }
    if (v->jump && v->filter[0]) {
        for (int i = 0; i < log_wrap_count; i++) {
            if (find_ci(log_wrap[i], v->filter)) {
                v->scroll = i > 1 ? i - 1 : 0;
                break;
            }
        }
        v->jump = 0;
    }
    int max_scroll = log_wrap_count > detail_rows ? log_wrap_count - detail_rows : 0;
    if (v->scroll > max_scroll)
        v->scroll = max_scroll;
    if (v->scroll < 0)
        v->scroll = 0;

    printf("\033[H");

    /* 标题行 */
    char title[96] = "  smenu / 任务日志浏览器";
    char infobuf[192];
    if (v->filter[0])
        snprintf(infobuf, sizeof infobuf, "记录 %d 条  ·  搜索「%s」命中 %d 条 ",
                 log_rec_count, v->filter, v->hits);
    else
        snprintf(infobuf, sizeof infobuf, "记录 %d 条 ", log_rec_count);
    int tw = text_cols(title);
    int avail = cols - 2 - tw;
    char infoc[192];
    clip_width(infobuf, infoc, sizeof infoc, avail > 0 ? avail : 0);
    int ic = text_cols(infoc);
    printf("%s%s%s", CYAN, title, END);
    for (int i = 0; i < cols - 2 - tw - ic; i++)
        putchar(' ');
    printf("%s%s%s\033[K\n", GRAY, infoc, END);

    /* 分隔线 */
    printf("%s  ", GRAY);
    for (int i = 0; i < cols - 4; i++)
        fputs("─", stdout);
    printf("%s\033[K\n", END);

    /* 左列表 + 右详情 */
    for (int row = 0; row < body_rows; row++) {
        char left[128] = "";
        int left_color = 0;   /* 0 默认 / 1 绿 / 2 红 / 3 灰 / 4 选中高亮 */
        if (log_rec_count > 0) {
            int ridx = v->top + row / 2;
            if (ridx < log_rec_count) {
                const struct LogRec *r = &log_recs[ridx];
                if (row % 2 == 0) {
                    snprintf(left, sizeof left, "%s #%d %s", ridx == sel ? "▶" : " ",
                             ridx + 1, r->name);
                    left_color = ridx == sel ? 4 : 0;
                } else {
                    const char *mark = r->ok == 1 ? "✓" : (r->ok == 0 ? "✗" : "…");
                    snprintf(left, sizeof left, "     %s %s %s", mark, r->status, r->duration);
                    left_color = ridx == sel ? 4 : (r->ok == 1 ? 1 : (r->ok == 0 ? 2 : 3));
                }
            }
        } else if (row == 0) {
            snprintf(left, sizeof left, "  （还没有任务记录）");
            left_color = 3;
        }

        if (left_color == 4)
            fputs(HOT, stdout);
        else if (left_color == 1)
            fputs(GREEN, stdout);
        else if (left_color == 2)
            fputs(RED, stdout);
        else if (left_color == 3)
            fputs(GRAY, stdout);
        print_cell(left, lw);
        if (left_color)
            fputs(END, stdout);
        printf("%s│%s ", GRAY, END);

        if (row == 0 && log_rec_count > 0) {
            const struct LogRec *r = &log_recs[sel];
            char info[256];
            int has_res = strcmp(r->result, "-") != 0;
            int has_dur = strcmp(r->duration, "--:--") != 0;
            if (has_res && has_dur)
                snprintf(info, sizeof info, "#%d %s  PID %s  %s  %s  %s  耗时 %s",
                         sel + 1, r->name, r->pid, r->when, r->status, r->result, r->duration);
            else if (has_res)
                snprintf(info, sizeof info, "#%d %s  PID %s  %s  %s  %s",
                         sel + 1, r->name, r->pid, r->when, r->status, r->result);
            else if (has_dur)
                snprintf(info, sizeof info, "#%d %s  PID %s  %s  %s  耗时 %s",
                         sel + 1, r->name, r->pid, r->when, r->status, r->duration);
            else
                snprintf(info, sizeof info, "#%d %s  PID %s  %s  %s",
                         sel + 1, r->name, r->pid, r->when, r->status);
            const char *col = r->ok == 1 ? GREEN : (r->ok == 0 ? RED : GRAY);
            fputs(col, stdout);
            print_cell(info, rw);
            fputs(END, stdout);
        } else if (log_rec_count == 0) {
            if (row == 1) {
                fputs(GRAY, stdout);
                print_cell("按 q 返回控制台", rw);
                fputs(END, stdout);
            } else {
                print_cell("", rw);
            }
        } else {
            int seg = v->scroll + (row - 1);
            if (seg >= 0 && seg < log_wrap_count)
                print_wrapped(log_wrap[seg], rw, v->filter, log_wrap_kind[seg]);
            else
                print_cell("", rw);
        }
        putchar('\n');
    }

    /* 页脚 */
    fputs("\033[K", stdout);
    if (v->searching) {
        char prompt[160], clipbuf[192];
        snprintf(prompt, sizeof prompt, "  搜索: %s_   Enter 确认 · Esc 取消", v->search_buf);
        clip_width(prompt, clipbuf, sizeof clipbuf, cols - 2);
        printf("%s%s%s", YELLOW, clipbuf, END);
    } else if (log_rec_count == 0) {
        printf("  %sq 返回控制台%s", GRAY, END);
    } else {
        const char *hint = "  ↑↓ 选记录  PgUp/PgDn 翻页  / 搜索  n 下一个  c 清除搜索  q 返回";
        char clipbuf[192];
        clip_width(hint, clipbuf, sizeof clipbuf, cols - 2);
        printf("%s%s%s", GRAY, clipbuf, END);
    }
}

static void log_browser(void)
{
    load_log_file();
    struct LogView v;
    memset(&v, 0, sizeof v);
    v.wrap_sel = -1;
    v.sel = log_rec_count > 0 ? log_rec_count - 1 : 0;   /* 默认选中最新一条 */

    int rows = 24, cols = 80;
    for (;;) {
        struct winsize ws;
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row && ws.ws_col) {
            rows = ws.ws_row;
            cols = ws.ws_col;
        }
        if (rows < 14 || cols < 60) {
            printf("\033[2J\033[H  %s请放大终端窗口至至少 60 列 × 14 行（q 返回）%s", YELLOW, END);
            int k = key();
            if (k == 'q' || k == 'Q' || k == 0)
                return;
            continue;
        }
        draw_log_browser(&v, rows, cols);
        int c = key();
        if (c == 'q' || c == 'Q' || c == 0 || c == 27)
            return;
        if (log_rec_count == 0)
            continue;
        if (c == 256 + 'A' || c == 'k') {
            if (v.sel > 0)
                v.sel--;
            v.scroll = 0;
            v.jump = 0;
            v.wrap_sel = -1;
        } else if (c == 256 + 'B' || c == 'j') {
            if (v.sel + 1 < log_rec_count)
                v.sel++;
            v.scroll = 0;
            v.jump = 0;
            v.wrap_sel = -1;
        } else if (c == KEY_PGUP || c == KEY_PGDN) {
            int page = rows - 6;
            if (page < 1)
                page = 1;
            v.scroll += (c == KEY_PGDN) ? page : -page;
            if (v.scroll < 0)
                v.scroll = 0;
        } else if (c == '/') {
            v.searching = 1;
            v.search_buf[0] = '\0';
            size_t len = 0;
            for (;;) {
                draw_log_browser(&v, rows, cols);
                int k = key();
                if (k == '\n') {
                    v.searching = 0;
                    snprintf(v.filter, sizeof v.filter, "%s", v.search_buf);
                    v.hits = 0;
                    for (int i = 0; i < log_rec_count; i++)
                        if (record_matches(&log_recs[i], v.filter))
                            v.hits++;
                    int found = -1;
                    if (v.filter[0]) {
                        for (int i = 0; i < log_rec_count; i++)
                            if (record_matches(&log_recs[i], v.filter)) {
                                found = i;
                                break;
                            }
                    }
                    if (found >= 0) {
                        v.sel = found;
                        v.scroll = 0;
                        v.jump = 1;
                        v.wrap_sel = -1;
                    }
                    break;
                }
                if (k == 0 || k == 27) {
                    v.searching = 0;
                    break;
                }
                if (k == 127 || k == 8) {
                    if (len > 0) {
                        len--;
                        while (len > 0 && ((unsigned char)v.search_buf[len] & 0xC0) == 0x80)
                            len--;
                        v.search_buf[len] = '\0';
                    }
                    continue;
                }
                if ((k >= 32 && k < 127) || k >= 0x80) {
                    if (len + 1 < sizeof v.search_buf) {
                        v.search_buf[len++] = (char)k;
                        v.search_buf[len] = '\0';
                    }
                }
            }
        } else if (c == 'n' || c == 'N') {
            if (v.filter[0] && v.hits > 0) {
                int found = -1;
                for (int step = 1; step <= log_rec_count; step++) {
                    int idx = (v.sel + step) % log_rec_count;
                    if (record_matches(&log_recs[idx], v.filter)) {
                        found = idx;
                        break;
                    }
                }
                if (found >= 0) {
                    v.sel = found;
                    v.scroll = 0;
                    v.jump = 1;
                    v.wrap_sel = -1;
                }
            }
        } else if (c == 'c' || c == 'C') {
            v.filter[0] = '\0';
            v.hits = 0;
            v.scroll = 0;
            v.jump = 0;
            v.wrap_sel = -1;
        }
    }
}

/* 分小段睡：被 SIGSTOP 冻住时最多只损失 100ms 剩余等待，暂停不会白等完。 */
static void active_sleep(double seconds)
{
    while (seconds > 0) {
        double step = seconds > 0.1 ? 0.1 : seconds;
        struct timespec ts;
        ts.tv_sec = (time_t)step;
        ts.tv_nsec = (long)((step - (double)ts.tv_sec) * 1e9);
        nanosleep(&ts, NULL);
        seconds -= step;
    }
}

static void run_task_child(int choice, int interval, int count, const char *custom_cmd)
{
    if (choice == '1') {
        for (int i = 1; i <= count; i++) {
            active_sleep((double)interval);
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
                active_sleep(2.0);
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
    if (t->paused_timing)
        settle_pause(t);
    /* 快速任务可能在一个采样周期内就结束，收尾时把剩余字节记进最后一格。 */
    if (t->tick_bytes > 0) {
        memmove(t->spark, t->spark + 1, sizeof(t->spark) - sizeof(t->spark[0]));
        t->spark[SPARK_N - 1] = t->tick_bytes;
        if (t->tick_bytes > t->peak_bytes)
            t->peak_bytes = t->tick_bytes;
        t->tick_bytes = 0;
    }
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
        append_log_fmt("[PID=%ld] 任务结束：已完成，%s，耗时 %02ld:%02ld\n",
                       (long)t->pid, t->result, t->elapsed_sec / 60, t->elapsed_sec % 60);
    else if (t->state == TASK_FAILED)
        append_log_fmt("[PID=%ld] 任务结束：执行失败，%s，耗时 %02ld:%02ld\n",
                       (long)t->pid, t->result, t->elapsed_sec / 60, t->elapsed_sec % 60);
    else
        append_log_fmt("[PID=%ld] 任务结束：已终止，%s，耗时 %02ld:%02ld\n",
                       (long)t->pid, t->result, t->elapsed_sec / 60, t->elapsed_sec % 60);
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
                settle_pause(&tasks[i]);
                tasks[i].elapsed_sec = (long)(active_elapsed(&tasks[i]) + 0.5);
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
    t->total_lines++;
    if (!is_err && t->choice == '1') {
        int n;
        if (sscanf(sb->partial, "第 %d 次报时", &n) == 1 && n > 0) {
            t->prog_cur = n;
            t->prog_mark = active_elapsed(t);
        }
    }
    if (!is_err && t->choice == '3') {
        int n, tot;
        if (sscanf(sb->partial, "扫描 %d/%d", &n, &tot) == 2 && n > 0 && tot > 0) {
            t->prog_cur = n;
            t->count = tot;
            t->prog_mark = active_elapsed(t);
        }
    }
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
            t->tick_bytes += (unsigned long)n;
            t->total_bytes += (unsigned long long)n;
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
    t->choice = choice;
    if (choice == '1') {
        t->interval = interval;
        t->count = count;
    } else if (choice == '3') {
        /* 目录监控固定每 2 秒一轮、共 60 轮，仪表按已知总量画进度条。 */
        t->interval = 2;
        t->count = 60;
    }
    t->start_ts = mono_now();
    for (int k = 0; k < TL_N; k++)
        t->tl[k] = ' ';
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
            if (!t->paused_timing) {
                t->pause_started = mono_now();
                t->paused_timing = 1;
            }
            selected_action = 1;
            update_proc_info(t);
            notice[0] = '\0';
        }
    } else if (cmd == 'r' || cmd == 'R') {
        if (send_task_signal(t, SIGCONT) == 0) {
            settle_pause(t);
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
                settle_pause(t);
                t->elapsed_sec = (long)(active_elapsed(t) + 0.5);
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
        log_browser();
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
    struct timespec last_refresh, last_sample;
    clock_gettime(CLOCK_MONOTONIC, &last_refresh);
    clock_gettime(CLOCK_MONOTONIC, &last_sample);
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
        if (active_task_count() > 0 && elapsed_ms(&last_sample) >= SAMPLE_MS) {
            sample_active_tasks();
            clock_gettime(CLOCK_MONOTONIC, &last_sample);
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
