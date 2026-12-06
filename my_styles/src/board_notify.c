/*
 * 板载 LED / 提示音
 *
 * 全部走 sysfs，不涉及内核驱动，三条路：
 *   LED      /sys/class/leds/<名字>/brightness   写 max_brightness 亮、0 灭
 *   GPIO 灯  /sys/class/gpio/gpioN/value         先写 direction=out，再写 1/0
 *   蜂鸣器   /sys/class/leds 下的 beep 节点 / PWM 通道 / 扬声器 aplay
 *
 * 为什么不再写死路径：
 *   以前这里按 imx6ull 的节点名（sys-led / beep）写死了四个路径，
 *   换到 RK3568 一个都对不上，init 探测不到就直接降级成"什么都不做"，
 *   表现就是"来消息了但灯不闪"，而且一句报错都没有 —— 最难查的那种。
 *
 * 这块 RK3568 EVB 的实际情况（实测）：
 *   /sys/class/leds 里只有一个 mmc0::，是 SD 卡读写灯，贴没贴片都难说；
 *   四颗用户灯是裸 GPIO 120/121/123/124，leds 子系统扫不到；
 *   两路 PWM 全被背光占了，没有蜂鸣器节点；
 *   唯一能出声的是扬声器，功放脚 spk-ctl(gpio-98) 由音频驱动自动管。
 *   所以这里三条路都留着，按需自动降级。
 *
 * 临时指定（不用重新编译，跑 demo 前 export 一下就行）：
 *   BOARD_GPIO_LEDS=120,121,123,124                GPIO 编号，逗号分隔，最多 4 个
 *   BOARD_LEDS=work,user                          按名字指定 leds 节点
 *   BOARD_LEDS=/sys/class/leds/x/brightness        也可以直接给完整路径
 *   BOARD_BEEP=beep                               蜂鸣器在 /sys/class/leds 下的节点名
 *   BOARD_BEEP_PWM=/sys/class/pwm/pwmchip0/pwm0   蜂鸣器是 PWM 的
 *   BOARD_BEEP_GPIO=98                            蜂鸣器直接挂 GPIO，给编号
 *   BOARD_BEEP_GPIO_PASSIVE=1                     上面那个是无源蜂鸣器，要翻转才响
 *   BOARD_BEEP_AUDIO=1                            强制用扬声器播提示音
 *   BOARD_NOTIFY_SELFTEST=1                       启动后自动播一轮，用来验接线
 *
 * 上板子先摸清楚有什么：
 *   ls /sys/class/leds/
 *   cat /sys/kernel/debug/gpio        括号里的标签就是答案
 *   ls /sys/class/pwm/                看 pwmchipN 下有没有 pwm0，只有 export 说明被占了
 *
 * 注意：brightness 和 gpio 的 value 都是 root 才能写，
 *       demo 得用 root 跑，否则写不进去（写失败会静默关掉这个灯）。
 */

#include "board_notify.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ============ 可调参数 ============ */

/* 最多几个灯做流水灯，够用就行 */
#define LED_MAX 4

/* sysfs 两个根目录，板子上不会变 */
#define LEDS_DIR "/sys/class/leds"
#define PWM_DIR  "/sys/class/pwm"

/* 流水灯每步停留多久（微秒）。70000 = 70ms，扫一轮约 0.5 秒，不刺眼 */
#define LED_STEP_US 70000

/* 蜂鸣器单声持续多久（微秒） */
#define BEEP_ON_US  60000
#define BEEP_OFF_US 60000

/* PWM 蜂鸣器的方波：period 200us => 5kHz，占空比 50% */
#define PWM_PERIOD_NS 200000
#define PWM_DUTY_NS   100000

/* ============ 内部状态 ============ */

typedef struct {
    int  fd;          /* brightness 的 fd，-1 表示这个灯已失效 */
    char name[64];    /* 节点名，只用于打印日志 */
    char on[16];      /* 点亮时该写的值，来自 max_brightness */
} led_t;

typedef enum {
    BEEP_NONE = 0,
    BEEP_LED,         /* /sys/class/leds/xxx/brightness */
    BEEP_PWM,         /* /sys/class/pwm/pwmchipN/pwmM/enable */
    BEEP_AUDIO,       /* 板子上是扬声器，用 aplay 播一段提示音 */
    BEEP_GPIO         /* 蜂鸣器直接挂 GPIO，靠 value 拉高/翻转 */
} beep_kind_t;

static led_t        s_led[LED_MAX];
static int          s_led_cnt;

static beep_kind_t  s_beep_kind;
static int          s_beep_fd;              /* BEEP_LED 用 */
static char         s_beep_on[16];          /* BEEP_LED 点亮值 */
static char         s_pwm_enable[128];      /* BEEP_PWM 用 */
static char         s_pwm_duty[128];
static char         s_pwm_period[128];
static char         s_wav[64];              /* BEEP_AUDIO 用：自己生成的提示音 */
static int          s_beep_passive;         /* BEEP_GPIO 用：1 = 无源，要翻转出声 */

static pthread_t       s_tid;
static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_cv = PTHREAD_COND_INITIALIZER;
static int             s_req;               /* 有待播放的通知 */
static int             s_run;               /* 线程是否在跑 */
static int             s_stop_called;       /* 防止 atexit 和显式调用重复收尾 */

/* ============ 通用 sysfs 小工具 ============ */

/*
 * 一次性写一个值。用于 trigger / pwm 这些只写一两次的节点，
 * 不值得像 brightness 那样常驻一个 fd。
 */
static int write_str(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0)
        return -1;

    if (write(fd, val, strlen(val)) <= 0) {
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

/*
 * 读一个单值属性文件（brightness / max_brightness 这种）。
 * 读不出来就返回调用方给的默认值，不让探测流程因为一个读失败就整个断掉。
 */
static int read_int_file(const char *path, int dflt)
{
    int     fd;
    char    buf[32];
    ssize_t n;
    int     v;

    fd = open(path, O_RDONLY);

    if (fd < 0)
        return dflt;

    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);

    if (n <= 0)
        return dflt;

    buf[n] = '\0';
    v = atoi(buf);

    return v > 0 ? v : dflt;
}

/*
 * 由 brightness 路径推出同目录下的 max_brightness，并读出来。
 *
 * 为什么非要读这个：RK3568 上 max_brightness=255，写 "1" 只有 1/255 的亮度，
 * 肉眼基本看不见。以前就是写死的 "1"，所以"灯不亮"其实是"灯亮到看不见"。
 */
static int brightness_max(const char *bright_path)
{
    char        path[200];
    const char *tail = "brightness";
    size_t      len  = strlen(bright_path);
    size_t      tlen = strlen(tail);

    if (len <= tlen || strcmp(bright_path + len - tlen, tail) != 0)
        return 1;

    snprintf(path, sizeof(path), "%.*smax_brightness", (int)(len - tlen), bright_path);

    return read_int_file(path, 1);
}

/*
 * 灯节点经常被内核的 trigger 占着（heartbeat 那种自己会闪）。
 * 这时候写 brightness 是没用的 —— trigger 每秒钟都会把值覆盖回去。
 * 必须先写 trigger=none 把控制权抢过来，再写 brightness。
 * 抢不到（节点没有 trigger 文件、或者没权限）不算错，继续往下试。
 */
static void release_trigger(const char *bright_path)
{
    char        trig[200];
    const char *tail = "brightness";
    size_t      len  = strlen(bright_path);
    size_t      tlen = strlen(tail);

    if (len <= tlen || strcmp(bright_path + len - tlen, tail) != 0)
        return;

    snprintf(trig, sizeof(trig), "%.*strigger", (int)(len - tlen), bright_path);
    write_str(trig, "none");
}

/* ============ LED ============ */

/*
 * 节点名打分：小的优先，用来挑"能给人看"的灯。
 *
 * 为什么不能见到谁就抓谁：
 *   mmc0 是 SD 卡的读写指示灯，wlan0 是 WiFi 灯，这两个平时就在闪，
 *   拿来做"来消息了"的提示，用户根本分不清是消息还是卡在读写。
 *   所以系统灯排最后，真没别的灯才用它。
 */
static int name_score(const char *name)
{
    if (strstr(name, "beep") || strstr(name, "buzz"))
        return 3;                                   /* 蜂鸣器，不参与流水灯 */

    if (strstr(name, "mmc") || strstr(name, "sd")  ||
        strstr(name, "wlan") || strstr(name, "phy") ||
        strstr(name, "power") || strstr(name, "charge"))
        return 2;                                   /* 系统指示灯，将就用 */

    if (strstr(name, "sys") || strstr(name, "user") ||
        strstr(name, "work") || strstr(name, "run") ||
        strstr(name, "status") || strstr(name, "led"))
        return 0;                                   /* 最像"给人看的灯" */

    return 1;
}

static void led_set(int idx, int on)
{
    led_t  *l;
    ssize_t n;

    if (idx < 0 || idx >= s_led_cnt)
        return;

    l = &s_led[idx];

    if (l->fd < 0)
        return;

    /*
     * sysfs 的属性文件要求每次写都落在偏移 0。
     * fd 复用时不 lseek 回去，第二次写就会 EINVAL，
     * 表现是"第一个灯亮了一下，后面全不动" —— 很坑。
     */
    lseek(l->fd, 0, SEEK_SET);

    n = on ? write(l->fd, l->on, strlen(l->on)) : write(l->fd, "0", 1);

    if (n < 0) {
        /*
         * 写失败基本只有两种可能：节点被删了、权限变了。
         * 继续重试只会刷屏，干脆把这个 fd 关掉，后面不再碰它。
         * 这里必须留一行日志 —— 不然"灯不闪"就完全没有线索可查。
         */
        printf("[提示] %s 写不进去，已停用这个灯\n", l->name);
        fflush(stdout);

        close(l->fd);
        l->fd = -1;
    }
}

/*
 * 把一个 brightness 路径收进灯表。返回 0 表示收下了。
 */
static int led_add(const char *bright_path, const char *name)
{
    int fd;
    int max;

    if (s_led_cnt >= LED_MAX)
        return -1;

    release_trigger(bright_path);

    fd = open(bright_path, O_WRONLY);

    if (fd < 0)
        return -1;

    lseek(fd, 0, SEEK_SET);
    if (write(fd, "0", 1) < 0) {    /* 先灭掉，别一开机就亮 */
        close(fd);
        return -1;
    }

    max = brightness_max(bright_path);

    s_led[s_led_cnt].fd = fd;
    snprintf(s_led[s_led_cnt].name, sizeof(s_led[s_led_cnt].name), "%s", name);
    snprintf(s_led[s_led_cnt].on, sizeof(s_led[s_led_cnt].on), "%d", max);
    s_led_cnt++;

    return 0;
}

/*
 * GPIO 直连的灯：/sys/class/gpio/gpioN/value。
 *
 * RK3568 EVB 上 /sys/class/leds 里只有一个 mmc0（而且贴没贴片都难说），
 * 真正的四颗用户灯是裸 GPIO，靠 leds 子系统根本扫不到。
 * 所以这里单独走 GPIO 这条口子。
 *
 * 和 leds 节点的差别只有一处：得先写 direction=out 把引脚设成输出，
 * 否则 value 写不进去。剩下的 value 语义和 brightness 一样，写 1/0，
 * 所以直接复用 led_add —— 它读不到 max_brightness 会自动当成 1。
 */
static int led_add_gpio(int n)
{
    char base[80];
    char path[140];
    char num[16];

    if (s_led_cnt >= LED_MAX || n <= 0)
        return -1;

    snprintf(base, sizeof(base), "/sys/class/gpio/gpio%d", n);

    /* 没 export 过就先 export。已经 export 的（比如板厂或上次调试留下的）直接跳过 */
    if (access(base, F_OK) != 0) {
        snprintf(num, sizeof(num), "%d", n);

        if (write_str("/sys/class/gpio/export", num) != 0) {
            printf("[提示] GPIO%d export 失败：内核没开 gpio sysfs，或这个脚被别的驱动占了\n", n);
            return -1;
        }

        usleep(30000);      /* export 是异步建目录的 */

        if (access(base, F_OK) != 0) {
            printf("[提示] GPIO%d export 后目录没出来，跳过\n", n);
            return -1;
        }
    }

    /* 必须设成输出，否则 value 是只读的 */
    snprintf(path, sizeof(path), "%s/direction", base);

    if (write_str(path, "out") != 0) {
        printf("[提示] GPIO%d 设成输出失败，跳过\n", n);
        return -1;
    }

    snprintf(path, sizeof(path), "%s/value", base);

    {
        char name[32];

        snprintf(name, sizeof(name), "gpio%d", n);

        return led_add(path, name);
    }
}

/*
 * 把 "名字" 或 "完整路径" 统一成一个 brightness 路径。
 */
static void to_bright_path(const char *in, char *out, size_t out_sz)
{
    if (strchr(in, '/')) {
        size_t n;

        snprintf(out, out_sz, "%s", in);

        if (strstr(out, "brightness") != NULL)
            return;

        n = strlen(out);

        if (n > 0 && out[n - 1] == '/')
            snprintf(out + n, out_sz - n, "brightness");
        else
            snprintf(out + n, out_sz - n, "/brightness");
    } else {
        snprintf(out, out_sz, "%s/%s/brightness", LEDS_DIR, in);
    }
}

/*
 * 扫 /sys/class/leds/，按 name_score 排序，取前几个。
 * 返回候选个数（已排序，最多 max 个）。
 */
static int scan_leds(char (*names)[64], char (*paths)[200], int max)
{
    DIR           *d;
    struct dirent *de;
    int            cnt = 0;
    int            i, j;

    d = opendir(LEDS_DIR);

    if (d == NULL)
        return 0;

    while ((de = readdir(d)) != NULL && cnt < max) {
        char path[200];

        if (de->d_name[0] == '.')
            continue;

        snprintf(path, sizeof(path), "%s/%s/brightness", LEDS_DIR, de->d_name);

        if (access(path, W_OK) != 0)
            continue;               /* 不可写的节点直接跳过 */

        /*
         * >= 2 一律跳过：3 是蜂鸣器节点，2 是 SD / WiFi / 电源这些系统灯。
         * 系统灯平时自己就在闪，拿来当"来消息"提示没人分得清；
         * 板子上只有这种灯时宁可算没找到，交给下面的裸 GPIO 兜底。
         */
        if (name_score(de->d_name) >= 2)
            continue;

        snprintf(names[cnt], 64, "%s", de->d_name);
        snprintf(paths[cnt], 200, "%s", path);
        cnt++;
    }

    closedir(d);

    /* readdir 的顺序是文件系统给的，每次开机可能不一样。
     * 排一下序，保证"哪个灯是第一个"始终稳定，动画才不会看起来乱跳。 */
    for (i = 0; i < cnt; i++) {
        for (j = i + 1; j < cnt; j++) {
            int si   = name_score(names[i]);
            int sj   = name_score(names[j]);
            int swap = (sj < si) || (sj == si && strcmp(names[j], names[i]) < 0);

            if (swap) {
                char tn[64];
                char tp[200];

                snprintf(tn, sizeof(tn), "%s", names[i]);
                snprintf(tp, sizeof(tp), "%s", paths[i]);
                snprintf(names[i], 64, "%s", names[j]);
                snprintf(paths[i], 200, "%s", paths[j]);
                snprintf(names[j], 64, "%s", tn);
                snprintf(paths[j], 200, "%s", tp);
            }
        }
    }

    return cnt;
}

static void probe_leds(void)
{
    const char *env_gpio = getenv("BOARD_GPIO_LEDS");
    const char *env      = getenv("BOARD_LEDS");

    /*
     * GPIO 优先。板子上真能亮的灯就在这儿，
     * 而 leds 子系统里那个 mmc0 是 SD 卡读写灯，拿来提示消息会误导人。
     */
    if (env_gpio != NULL && env_gpio[0] != '\0') {
        char  buf[256];
        char *p;

        snprintf(buf, sizeof(buf), "%s", env_gpio);

        for (p = strtok(buf, ",;"); p != NULL; p = strtok(NULL, ",;")) {
            int n;

            while (*p == ' ')
                p++;

            if (*p == '\0')
                continue;

            n = atoi(p);

            if (n > 0)
                led_add_gpio(n);
        }

        return;
    }

    if (env != NULL && env[0] != '\0') {
        /* 环境变量指定：拆逗号，一个一个来 */
        char  buf[512];
        char *p;

        snprintf(buf, sizeof(buf), "%s", env);

        for (p = strtok(buf, ",;"); p != NULL; p = strtok(NULL, ",;")) {
            char path[200];

            while (*p == ' ')
                p++;

            if (*p == '\0')
                continue;

            to_bright_path(p, path, sizeof(path));
            led_add(path, p);
        }

        return;
    }

    {
        char names[LED_MAX][64];
        char paths[LED_MAX][200];
        int  cnt = scan_leds(names, paths, LED_MAX);
        int  i;

        for (i = 0; i < cnt; i++)
            led_add(paths[i], names[i]);
    }

    /*
     * 兜底：RK3568 EVB 上四颗用户灯是裸 GPIO（120/121/123/124），
     * leds 子系统里一个都扫不到，所以上面扫完还是空就得自己 export。
     *
     * 不写死路径的原因：export 失败就跳过，换块板子顶多是不亮，
     * 不会去驱动别的引脚 —— 这比"猜一个节点名然后写坏外设"安全得多。
     */
    if (s_led_cnt == 0) {
        static const int KNOWN[] = {120, 121, 123, 124};
        int k;

        for (k = 0; k < (int)(sizeof(KNOWN) / sizeof(KNOWN[0])); k++)
            led_add_gpio(KNOWN[k]);

        if (s_led_cnt > 0)
            printf("[提示] leds 里没有用户灯，改用裸 GPIO 120/121/123/124\n");
    }
}

/* ============ 音频提示音 ============ */

/*
 * 这块板子上其实没有蜂鸣器，只有扬声器：
 *   /sys/kernel/debug/gpio 里 gpio-98 标签是 spk-ctl（功放使能），
 *   它由音频驱动的 DAPM 自动管理，用户态根本 export 不了。
 * 所以"响一声"只能靠放音频，播的时候功放自己就被拉起来了。
 *
 * 不依赖外部音频文件：启动时自己生成一段 wav 放 /tmp。
 * 好处是拷到任何板子上都能用，不会因为 /usr/share/sounds 路径不同而失效。
 */

static void put_le16(unsigned char *p, int v)
{
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
}

static void put_le32(unsigned char *p, int v)
{
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

/*
 * 生成"滴 - 停 - 滴"的 wav：16bit 单声道 44.1kHz。
 *
 * 用方波不用正弦：一是听着更像蜂鸣器，二是不用链 libm，
 * 板子上省一个依赖，出问题的面就小一圈。
 * 首尾各加一小段淡入淡出，否则方波一刀切下去会有"啪"的爆音。
 */
static int gen_beep_wav(const char *path)
{
    const int     rate  = 44100;
    const int     on_n  = rate * 150 / 1000;    /* 响 150ms */
    const int     gap_n = rate * 70  / 1000;    /* 停 70ms */
    const int     half  = rate / 4000;          /* 2kHz 方波的半周期采样数 */
    const int     fade  = 32;                   /* 淡入淡出采样数 */
    const int     total = (on_n * 2 + gap_n) * 2;
    unsigned char hdr[44];
    FILE         *fp;
    int           i;

    fp = fopen(path, "wb");

    if (fp == NULL)
        return -1;

    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr + 0,  "RIFF", 4);
    put_le32(hdr + 4,  36 + total);
    memcpy(hdr + 8,  "WAVEfmt ", 8);
    put_le32(hdr + 16, 16);
    put_le16(hdr + 20, 1);                      /* PCM */
    put_le16(hdr + 22, 1);                      /* 单声道 */
    put_le32(hdr + 24, rate);
    put_le32(hdr + 28, rate * 2);               /* 字节率 */
    put_le16(hdr + 32, 2);                      /* 块对齐 */
    put_le16(hdr + 34, 16);                     /* 位深 */
    memcpy(hdr + 36, "data", 4);
    put_le32(hdr + 40, total);

    if (fwrite(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        return -1;
    }

    for (i = 0; i < on_n * 2 + gap_n; i++) {
        int in_gap = (i >= on_n && i < on_n + gap_n);
        int local  = (i < on_n) ? i : i - on_n - gap_n;
        int amp    = 8000;
        int v      = 0;
        short s;

        if (!in_gap) {
            /* 淡入淡出，避免爆音 */
            if (local < fade)
                amp = amp * local / fade;
            else if (local > on_n - fade)
                amp = amp * (on_n - local) / fade;

            v = ((i / half) % 2) ? amp : -amp;
        }

        s = (short)v;
        fputc(s & 0xff, fp);
        fputc((s >> 8) & 0xff, fp);
    }

    fclose(fp);

    return 0;
}

/*
 * 挑一个能播 wav 的命令，按"能不能出声"来判断，而不是"装没装 aplay"。
 *
 * 之前只认 aplay，板子 rootfs 是裁剪过的、没带 alsa-utils，
 * 于是探测直接判失败 —— 明明有喇叭、mplayer 也在，提示音却一声不响。
 * 这就是"蜂鸣器不工作"的真正原因，不是接线问题。
 */
static char s_player[128];      /* 选中的播放器路径，选一次就记住 */

static const char *audio_player(void)
{
    static const char *cands[] = {
        "/usr/bin/aplay", "/bin/aplay", "/usr/local/bin/aplay",
        "/usr/bin/mplayer", "/usr/local/bin/mplayer",
        "/opt/bin/mplayer", "/bin/mplayer"
    };
    int i;

    if (s_player[0] != '\0')
        return s_player;

    for (i = 0; i < (int)(sizeof(cands) / sizeof(cands[0])); i++) {
        if (access(cands[i], X_OK) == 0) {
            snprintf(s_player, sizeof(s_player), "%s", cands[i]);
            return s_player;
        }
    }

    return NULL;
}

/* mplayer 和 aplay 的参数完全不同，命令行要分开拼 */
static int player_is_mplayer(const char *bin)
{
    return strstr(bin, "mplayer") != NULL;
}

static int probe_beep_audio(void)
{
    const char *env  = getenv("BOARD_BEEP_AUDIO");
    const char *bin;

    /* 用户没明确要求、又没有声卡，就别白费劲生成文件 */
    if (env == NULL || env[0] != '1') {
        if (access("/dev/snd", F_OK) != 0)
            return -1;
    }

    bin = audio_player();

    if (bin == NULL) {
        printf("[提示] aplay 和 mplayer 都没有，提示音放不出来\n");
        return -1;
    }

    printf("[提示] 提示音用 %s 播放\n", bin);

    snprintf(s_wav, sizeof(s_wav), "/tmp/board_notify_beep.wav");

    if (gen_beep_wav(s_wav) != 0)
        return -1;

    s_beep_kind = BEEP_AUDIO;

    return 0;
}

/* ============ 蜂鸣器 ============ */

/*
 * PWM 蜂鸣器：给一个 /sys/class/pwm/pwmchipN/pwmM 目录。
 *
 * 分两种情形：
 *   1) 目录已经存在（内核已经 export 过），直接配；
 *   2) 只有 pwmchipN，pwmM 还没 export，得先往 export 写通道号。
 */
static int setup_pwm(const char *dir)
{
    char        chip[128];
    char        path[160];
    char        val[32];
    const char *slash;
    const char *p;

    snprintf(s_pwm_enable, sizeof(s_pwm_enable), "%s/enable", dir);

    if (access(s_pwm_enable, W_OK) != 0) {
        /* 目录还没 export，先找 pwmchipN 和通道号 */
        slash = strrchr(dir, '/');

        if (slash == NULL)
            return -1;

        p = slash + 1;

        if (strncmp(p, "pwm", 3) != 0)
            return -1;

        snprintf(chip, sizeof(chip), "%.*s", (int)(slash - dir), dir);
        snprintf(path, sizeof(path), "%s/export", chip);

        if (write_str(path, p + 3) != 0)
            return -1;

        usleep(20000);      /* export 是异步建目录的，等一下 */

        if (access(s_pwm_enable, W_OK) != 0)
            return -1;
    }

    snprintf(s_pwm_duty,   sizeof(s_pwm_duty),   "%s/duty_cycle", dir);
    snprintf(s_pwm_period, sizeof(s_pwm_period), "%s/period",     dir);

    /*
     * 顺序不能反：period 不能小于当前 duty_cycle，否则内核直接拒绝。
     * 所以先把 enable 关掉、duty 归零，再设 period，最后设 50% 占空比。
     */
    write_str(s_pwm_enable, "0");
    write_str(s_pwm_duty, "0");

    snprintf(val, sizeof(val), "%d", PWM_PERIOD_NS);
    write_str(s_pwm_period, val);

    snprintf(val, sizeof(val), "%d", PWM_DUTY_NS);
    write_str(s_pwm_duty, val);

    return 0;
}

/*
 * 蜂鸣器挂在 /sys/class/leds 下时，接管方式和普通灯完全一样：
 * 抢 trigger、灭掉、记住点亮值。三条探测路径都要用，抽出来避免抄三遍。
 */
static int beep_take_led(const char *bright_path)
{
    int fd;
    int max;

    release_trigger(bright_path);

    fd = open(bright_path, O_WRONLY);

    if (fd < 0)
        return -1;

    lseek(fd, 0, SEEK_SET);
    if (write(fd, "0", 1) < 0) {
        close(fd);
        return -1;
    }

    max = brightness_max(bright_path);
    snprintf(s_beep_on, sizeof(s_beep_on), "%d", max);

    s_beep_fd   = fd;
    s_beep_kind = BEEP_LED;

    return 0;
}

/* /sys/class/backlight 下有没有条目。有就说明有路 PWM 可能挂在屏上 */
static int has_backlight(void)
{
    DIR           *d;
    struct dirent *de;
    int            found = 0;

    d = opendir("/sys/class/backlight");

    if (d == NULL)
        return 0;

    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.') {
            found = 1;
            break;
        }
    }

    closedir(d);

    return found;
}

/*
 * 蜂鸣器直接挂在 GPIO 上：/sys/class/gpio/gpioN/value。
 *
 * 只认"有源蜂鸣器"——给高电平就自己振荡发声。这种最常见，
 * 一根线拉高就响，不需要方波。
 * 如果是无源的（压电片），拉高只会"哒"一下，得靠方波，
 * 这时给 BOARD_BEEP_GPIO_PASSIVE=1，代码会自己翻转。
 */
static int beep_add_gpio(int n)
{
    char base[80];
    char path[140];
    char num[16];

    if (n <= 0)
        return -1;

    snprintf(base, sizeof(base), "/sys/class/gpio/gpio%d", n);

    if (access(base, F_OK) != 0) {
        snprintf(num, sizeof(num), "%d", n);

        if (write_str("/sys/class/gpio/export", num) != 0)
            return -1;

        usleep(30000);

        if (access(base, F_OK) != 0)
            return -1;
    }

    snprintf(path, sizeof(path), "%s/direction", base);

    if (write_str(path, "out") != 0)
        return -1;

    snprintf(path, sizeof(path), "%s/value", base);

    s_beep_fd = open(path, O_WRONLY);

    if (s_beep_fd < 0)
        return -1;

    lseek(s_beep_fd, 0, SEEK_SET);
    write(s_beep_fd, "0", 1);       /* 先静音 */

    s_beep_kind = BEEP_GPIO;

    {
        const char *pv = getenv("BOARD_BEEP_GPIO_PASSIVE");

        s_beep_passive = (pv != NULL && pv[0] == '1');
    }

    return 0;
}

static int probe_beep(void)
{
    const char *env_pwm  = getenv("BOARD_BEEP_PWM");
    const char *env_led  = getenv("BOARD_BEEP");
    const char *env_gpio = getenv("BOARD_BEEP_GPIO");
    int         i;

    /* 0) GPIO 蜂鸣器：给了编号就优先用，这是最确定的一条 */
    if (env_gpio != NULL && env_gpio[0] != '\0') {
        if (beep_add_gpio(atoi(env_gpio)) == 0)
            return 0;

        printf("[提示] BOARD_BEEP_GPIO=%s 用不了，继续自动找\n", env_gpio);
    }

    /* 1) 环境变量优先，用户说了算 */
    if (env_pwm != NULL && env_pwm[0] != '\0') {
        if (setup_pwm(env_pwm) == 0) {
            s_beep_kind = BEEP_PWM;
            return 0;
        }

        printf("[提示] BOARD_BEEP_PWM=%s 用不了，继续自动找\n", env_pwm);
    }

    if (env_led != NULL && env_led[0] != '\0') {
        char path[200];

        to_bright_path(env_led, path, sizeof(path));

        if (beep_take_led(path) == 0)
            return 0;

        printf("[提示] BOARD_BEEP=%s 用不了，继续自动找\n", env_led);
    }

    /* 2) 常见节点名，命中率最高的一条 */
    {
        static const char *const COMMON[] = {
            "beep", "buzzer", "beep-led", "buzzer-led", "pwm-beep", "pwm-buzzer"
        };

        for (i = 0; i < (int)(sizeof(COMMON) / sizeof(COMMON[0])); i++) {
            char path[200];

            snprintf(path, sizeof(path), "%s/%s/brightness", LEDS_DIR, COMMON[i]);

            if (beep_take_led(path) == 0)
                return 0;
        }
    }

    /* 3) 扫一遍 /sys/class/leds，名字里带 beep / buzz 的都算 */
    {
        DIR           *d = opendir(LEDS_DIR);
        struct dirent *de;

        if (d != NULL) {
            while ((de = readdir(d)) != NULL) {
                char path[200];

                if (strstr(de->d_name, "beep") == NULL &&
                    strstr(de->d_name, "buzz") == NULL)
                    continue;

                snprintf(path, sizeof(path), "%s/%s/brightness", LEDS_DIR, de->d_name);

                if (beep_take_led(path) == 0) {
                    closedir(d);
                    return 0;
                }
            }

            closedir(d);
        }
    }

    if (s_beep_kind != BEEP_NONE)
        return 0;

    /*
     * 3.5) 裸 GPIO 蜂鸣器。
     *
     * RK3568 EVB 上蜂鸣器是 GPIO111，有源（拉高就自己振荡），
     * leds 子系统里没有对应节点，所以上面几步全都扫不到。
     * 和用户灯（120/121/123/124）是同一套路，必须自己 export。
     *
     * 放在 PWM 和扬声器前面：真蜂鸣器比喇叭"滴"一声更像提示音，
     * 而且不占音频通道，不会跟影音页抢设备。
     */
    if (beep_add_gpio(111) == 0) {
        printf("[提示] 蜂鸣器用裸 GPIO111（有源）\n");
        return 0;
    }

    /*
     * 4) 自动试 PWM —— 但只在板子上没有背光的时候才试。
     *
     * 背光就是 PWM 驱动的，这块 RK3568 EVB 上 /sys/class/backlight 里
     * 有两个条目，说明两路 PWM 都被屏吃了。这时候盲试 pwmchip0/pwm0，
     * 万一把屏的通道抢过来，来消息时屏会跟着闪，比不响严重得多。
     * 所以这种情况必须由人显式给 BOARD_BEEP_PWM，代码不猜。
     */
    if (!has_backlight()) {
        char dir[128];

        snprintf(dir, sizeof(dir), "%s/pwmchip0/pwm0", PWM_DIR);

        if (setup_pwm(dir) == 0) {
            s_beep_kind = BEEP_PWM;
            return 0;
        }
    }

    /*
     * 5) 全都没有，退到扬声器。
     * 这块 RK3568 EVB 就是这种情况：没有蜂鸣器节点，两路 PWM 都被背光占了，
     * 唯一能出声的就是喇叭。播放时 spk-ctl 由音频驱动自动使能，不用管。
     */
    if (probe_beep_audio() == 0)
        return 0;

    return -1;
}

static void beep_set(int on)
{
    if (s_beep_kind == BEEP_LED) {
        ssize_t n;

        if (s_beep_fd < 0)
            return;

        lseek(s_beep_fd, 0, SEEK_SET);

        n = on ? write(s_beep_fd, s_beep_on, strlen(s_beep_on)) : write(s_beep_fd, "0", 1);

        if (n < 0) {
            close(s_beep_fd);
            s_beep_fd = -1;
        }
    } else if (s_beep_kind == BEEP_PWM) {
        write_str(s_pwm_enable, on ? "1" : "0");
    } else if (s_beep_kind == BEEP_GPIO) {
        if (s_beep_fd < 0)
            return;

        if (on && s_beep_passive) {
            /*
             * 无源蜂鸣器：靠方波驱动。
             * 用户态 usleep 精度有限（实际抖动到几十微秒），
             * 所以频率不会很准，但足够听出"嘀"的一声。
             * 想要干净的声音还是得走 PWM 硬件。
             */
            int k;

            for (k = 0; k < 300; k++) {
                lseek(s_beep_fd, 0, SEEK_SET);
                write(s_beep_fd, "1", 1);
                usleep(250);
                lseek(s_beep_fd, 0, SEEK_SET);
                write(s_beep_fd, "0", 1);
                usleep(250);
            }

            return;
        }

        lseek(s_beep_fd, 0, SEEK_SET);

        if (write(s_beep_fd, on ? "1" : "0", 1) < 0) {
            close(s_beep_fd);
            s_beep_fd = -1;
        }
    } else if (s_beep_kind == BEEP_AUDIO) {
        /*
         * wav 里已经包含"滴-停-滴"两声，所以这里只负责播一次，不处理 on/off。
         * aplay 自己会阻塞到播完，正好当节拍器用。
         * system() 会起一个 shell，但只在提示音这一条路径上，
         * 而且是在后台线程里跑，不影响界面。
         */
        if (on) {
            const char *bin = audio_player();
            char        cmd[256];

            if (bin == NULL)
                return;

            /*
             * 输出全丢 /dev/null：mplayer 一启动就爱往终端刷版本信息，
             * 车机上那个控制台是调试用的，不能被提示音刷满。
             */
            if (player_is_mplayer(bin))
                snprintf(cmd, sizeof(cmd),
                         "%s -really-quiet -vo null -nolirc -nojoystick %s >/dev/null 2>&1",
                         bin, s_wav);
            else
                snprintf(cmd, sizeof(cmd), "%s -q %s >/dev/null 2>&1", bin, s_wav);

            system(cmd);
        }
    }
}

/* ============ 动画 ============ */

/*
 * 播一轮动画。这个函数会阻塞几百毫秒，只能在工作线程里调。
 */
static void play_pattern(void)
{
    if (s_led_cnt >= 2) {
        /*
         * 流水灯：从头扫到尾，再扫回来。
         * 每趟开始先全灭一下，否则两趟接缝处那一步是同一个灯亮着，
         * 看不出"回扫"的动作。
         */
        int pass;

        for (pass = 0; pass < 2; pass++) {
            int k;

            for (k = 0; k < s_led_cnt; k++)
                led_set(k, 0);

            usleep(40000);

            for (k = 0; k < s_led_cnt; k++) {
                int idx = (pass == 0) ? k : (s_led_cnt - 1 - k);
                int m;

                for (m = 0; m < s_led_cnt; m++)
                    led_set(m, m == idx);

                usleep(LED_STEP_US);
            }
        }

        {
            int k;

            for (k = 0; k < s_led_cnt; k++)
                led_set(k, 0);
        }
    } else if (s_led_cnt == 1) {
        /* 只有一个灯就闪三下，硬凑流水灯没意义 */
        int n;

        for (n = 0; n < 3; n++) {
            led_set(0, 1);
            usleep(90000);
            led_set(0, 0);
            usleep(90000);
        }
    }

    /*
     * 提示音放在灯之后，不和灯抢注意力。
     * 音频那条路 wav 里已经自带"滴-停-滴"，播一次就行，
     * 再套两层循环会变成"滴滴滴滴"，很吵。
     */
    if (s_beep_kind == BEEP_AUDIO) {
        beep_set(1);
    } else if (s_beep_kind != BEEP_NONE) {
        int n;

        for (n = 0; n < 2; n++) {
            beep_set(1);
            usleep(BEEP_ON_US);
            beep_set(0);
            usleep(BEEP_OFF_US);
        }
    }
}

static void *notify_worker(void *arg)
{
    (void)arg;

    while (1) {
        pthread_mutex_lock(&s_mu);

        while (s_run && s_req == 0)
            pthread_cond_wait(&s_cv, &s_mu);

        if (!s_run) {
            pthread_mutex_unlock(&s_mu);
            break;
        }

        /*
         * 一次性消费掉全部请求：这段时间内不管来了几条消息，
         * 都只播一轮。不然消息一多，灯会连闪几十秒。
         */
        s_req = 0;
        pthread_mutex_unlock(&s_mu);

        play_pattern();
    }

    return NULL;
}

/* ============ 对外接口 ============ */

void board_notify_init(void)
{
    const char *selftest;

    s_led_cnt       = 0;
    s_beep_kind     = BEEP_NONE;
    s_beep_fd       = -1;
    snprintf(s_beep_on, sizeof(s_beep_on), "1");
    s_pwm_enable[0] = '\0';
    s_pwm_duty[0]   = '\0';
    s_pwm_period[0] = '\0';
    s_req           = 0;
    s_run           = 0;
    s_stop_called   = 0;

    probe_leds();
    probe_beep();

    /*
     * 一个外设都没找到就别起线程了。
     * 在 PC 上跑 SDL 版本时必然走到这里 —— 桌面没有 /sys/class/leds，
     * 打印一句就过，不影响聊天功能。
     */
    if (s_led_cnt == 0 && s_beep_kind == BEEP_NONE) {
        printf("[提示] 没找到 LED 和蜂鸣器，来消息不会闪灯（PC 上正常）\n");
        printf("[提示] 板子上先看有什么：ls /sys/class/leds/ 和 cat /sys/kernel/debug/gpio\n");
        printf("[提示] 认出来之后可以这样指定：\n");
        printf("       BOARD_GPIO_LEDS=120,121,123,124 ./demo 192.168.1.10 8888\n");
        fflush(stdout);
        return;
    }

    {
        int i;

        printf("[提示] 提示外设就绪：LED %d 个", s_led_cnt);

        for (i = 0; i < s_led_cnt; i++)
            printf(" [%s]", s_led[i].name);

        printf("，蜂鸣器 %s\n",
               s_beep_kind == BEEP_LED   ? "有(led 节点)" :
               s_beep_kind == BEEP_PWM   ? "有(PWM)" :
               s_beep_kind == BEEP_AUDIO ? "有(扬声器 aplay)" :
               s_beep_kind == BEEP_GPIO  ? (s_beep_passive ? "有(GPIO 无源)" : "有(GPIO 有源)") :
                                           "无");
        fflush(stdout);
    }

    s_run = 1;

    if (pthread_create(&s_tid, NULL, notify_worker, NULL) != 0) {
        printf("[提示] 提示线程起不来，来消息不会闪灯\n");
        fflush(stdout);
        s_run = 0;
        return;
    }

    /*
     * 正常退出时把灯和蜂鸣器都关掉。
     * 不挂这个的话，程序被 Ctrl-C 杀掉时灯会一直亮着，
     * 演示完离开现场还亮着，很容易被当成"板子出问题了"。
     */
    atexit(board_notify_stop);

    /* 自检：先响一轮，让用户当场确认接线对不对 */
    selftest = getenv("BOARD_NOTIFY_SELFTEST");

    if (selftest != NULL && selftest[0] == '1') {
        printf("[提示] BOARD_NOTIFY_SELFTEST=1，马上播一轮\n");
        fflush(stdout);
        board_notify_message();
    }
}

void board_notify_message(void)
{
    if (!s_run)
        return;

    /*
     * 只置标志 + 唤醒线程，立刻返回。
     * 这个函数会在 LVGL 主线程（dispatch 里）被调用，
     * 绝不能在这里 usleep 或写文件 —— 那会直接卡住界面。
     */
    pthread_mutex_lock(&s_mu);
    s_req = 1;
    pthread_cond_signal(&s_cv);
    pthread_mutex_unlock(&s_mu);
}

void board_notify_stop(void)
{
    if (s_stop_called)
        return;

    s_stop_called = 1;

    if (s_run) {
        pthread_mutex_lock(&s_mu);
        s_run = 0;
        pthread_cond_signal(&s_cv);
        pthread_mutex_unlock(&s_mu);

        /*
         * 这里必须 join 而不是 detach：
         * 线程可能正卡在 play_pattern 的 usleep 里写 brightness，
         * 主线程这时候关 fd 就是 use-after-close，轻则写错灯，重则崩。
         * 等它自己退出再关，几百毫秒的事，退出路径上不值得省。
         */
        pthread_join(s_tid, NULL);
    }

    {
        int k;

        for (k = 0; k < s_led_cnt; k++) {
            if (s_led[k].fd >= 0) {
                led_set(k, 0);
                close(s_led[k].fd);
                s_led[k].fd = -1;
            }
        }
    }

    if ((s_beep_kind == BEEP_LED || s_beep_kind == BEEP_GPIO) && s_beep_fd >= 0) {
        beep_set(0);
        close(s_beep_fd);
        s_beep_fd = -1;
    } else if (s_beep_kind == BEEP_PWM) {
        write_str(s_pwm_enable, "0");
    }

    s_led_cnt = 0;
}