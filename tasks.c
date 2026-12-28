#define _POSIX_C_SOURCE 200809L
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

int main(void)
{
    setbuf(stdout, NULL);
    int choice;
    while ((choice = menu()) >= '1' && choice <= '3') {
        printf("已提交任务 %c\n", choice);
        run_task(choice);
    }
    return 0;
}
