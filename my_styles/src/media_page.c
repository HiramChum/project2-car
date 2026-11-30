/*
 * 影音页实现（LVGL 8.2）
 *
 * 三块功能：
 *   1. 本地文件扫描 —— 后台线程遍历目录，主线程只取结果，UI 不会因为 U 盘里
 *      几千个文件卡住；扫到 mp3/wav/mp4/avi/png/bmp/gif 才收进列表。
 *   2. 音视频播放 —— fork/exec 拉起板载 mplayer，视频走 fbdev2 直接写 /dev/fb0。
 *   3. 看图 —— 交给 LVGL 自己的解码器（png/bmp/gif），全屏浮层里翻页看。
 *
 * 为什么视频要"接管屏幕"：
 *   mplayer 的 fbdev2 输出和 LVGL 的 fbdev 驱动写的是同一块 /dev/fb0。
 *   两个进程同时往一块显存里刷，画面必然撕裂。所以视频期间主循环跳过
 *   lv_timer_handler()（见 media_video_takeover），播完再整屏重画一次。
 *
 * 线程模型：所有 LVGL 调用都只在主线程；扫描线程只碰自己的静态缓冲，
 * 用一把锁交接给主线程，跟 ai_chat.c / chat_client.c 是同一套路子。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <linux/input.h>

#include "media_page.h"
#include "car_ui.h"

LV_FONT_DECLARE(SourceHanSansCN_Light_14);

/* ===== 车机配色（与 car_ui.c 保持一致） ===== */
#define COLOR_CARD      lv_color_hex(0xFFFFFF)
#define COLOR_CARD2     lv_color_hex(0xF7F3EC)
#define COLOR_LINE      lv_color_hex(0xE3DED8)
#define COLOR_TEXT      lv_color_hex(0x2B2B2B)
#define COLOR_TEXT_DIM  lv_color_hex(0x8A8580)
#define COLOR_ACCENT    lv_color_hex(0xC08A3E)
#define COLOR_AUDIO     0xC08A3E   /* 音频图标：琥珀 */
#define COLOR_VIDEO     0x5A7D5A   /* 视频图标：墨绿 */
#define COLOR_IMAGE     0x4A6E8A   /* 图片图标：靛蓝 */
#define COLOR_DARK      lv_color_hex(0x1E1E1E)

/* ===== 容量与节奏 ===== */
#define MEDIA_MAX_FILES   256     /* 列表上限，超了就不再收，避免一次画几千行 */
/*
 * 路径长度别贪多：lv_fs_stdio.c 的 fs_open 里是 char buf[256] + sprintf，
 * 路径比这长就是栈溢出。留出 "A:" 两个字符的余量，这里取 240。
 */
#define MEDIA_PATH_LEN    240
#define MEDIA_NAME_LEN    128
#define MEDIA_SCAN_DEPTH  3       /* 从根目录往下最多挖 3 层 */
#define MEDIA_TICK_MS     200     /* UI 轮询节奏 */
#define MEDIA_MAX_DYING   4       /* 已经喊过 quit、还没咽气的子进程 */

/* ===== 数据结构 ===== */

typedef enum {
    MK_AUDIO = 0,
    MK_VIDEO,
    MK_IMAGE
} media_kind_t;

typedef struct {
    char         path[MEDIA_PATH_LEN];   /* 绝对路径，mplayer 和 LVGL 都用它 */
    char         name[MEDIA_NAME_LEN];   /* 只留文件名，列表上显示短 */
    media_kind_t kind;
    long         size;
} media_file_t;

typedef struct {
    pid_t pid;
    bool  video;      /* 这个子进程当时是不是在占屏幕 */
} media_child_t;

/* ===== 文件表（主线程读写） ===== */
static media_file_t s_files[MEDIA_MAX_FILES];
static int          s_count;
static int          s_img_of[MEDIA_MAX_FILES];   /* 第 i 张图片在 s_files 里的下标 */
static int          s_img_count;

/* ===== 扫描线程与主线程的交接区 ===== */
static pthread_mutex_t s_scan_mtx = PTHREAD_MUTEX_INITIALIZER;
static media_file_t    s_scan_buf[MEDIA_MAX_FILES];
static int             s_scan_count;
static bool            s_scan_busy;
static bool            s_scan_ready;
static char            s_scan_root[MEDIA_PATH_LEN];  /* 实际扫到文件的目录，显示用 */

/* ===== mplayer 子进程 ===== */
static pid_t           s_pid = -1;        /* 当前播放的子进程，-1 表示没在播 */
static int             s_in_fd = -1;      /* 子进程的 stdin 管道，slave 模式发命令用 */
static bool            s_paused;
static bool            s_video_live;      /* 视频正占着 /dev/fb0 */
static bool            s_repaint;         /* 视频结束后请求整屏重画 */
static bool            s_stop_req;        /* 已经喊过 quit，别再重复喊 */
static int             s_playing = -1;    /* 正在播的文件下标 */
static time_t          s_started;
static media_child_t   s_dying[MEDIA_MAX_DYING];
static int             s_dying_n;
static int             s_touch_fd = -1;   /* 视频期间监听"点屏退出" */
static int             s_vol_sent = -1;   /* 上次发给 mplayer 的音量，避免每 200ms 重复发 */
static bool            s_exec_fail;
static char            s_hint[96] = "";   /* 临时提示，比如 mplayer 起不来 */

/* ===== UI 控件 ===== */
static lv_font_t  s_font_cn;
static lv_style_t st_cn;

static lv_obj_t *g_status;      /* 右上角：播放中 / 已暂停 / 空闲 */
static lv_obj_t *g_cover_icon;  /* 封面大图标 */
static lv_obj_t *g_cover_name;  /* 封面文件名 */
static lv_obj_t *g_cover_meta;  /* 封面补充信息 */
static lv_obj_t *g_elapsed;     /* 已播放时长 */
static lv_obj_t *g_play_icon;   /* 播放键上的三角/暂停符号 */
static lv_obj_t *g_list;        /* 右侧文件列表容器 */
static lv_obj_t *g_count;       /* 列表标题右边的数量 */
static lv_obj_t *g_root_hint;   /* 列表标题下面那行"扫的哪个目录" */
static char      s_status_last[64];

/* ===== 看图浮层 ===== */
static lv_obj_t *g_img_scrim;   /* 全屏黑底遮罩 */
static lv_obj_t *g_img_obj;     /* lv_img 或 lv_gif */
static lv_obj_t *g_img_title;   /* 顶部文件名 */
static lv_obj_t *g_img_index;   /* 底部 "3 / 12" */
static int       g_img_pos;     /* 当前在第几张 */

/* ==================== 小工具 ==================== */

/* 标签文字去重：LVGL 每次都 set 会走一遍重绘流程，没必要一秒刷五遍 */
static void label_set_if(lv_obj_t *l, const char *txt)
{
    const char *old;

    if (l == NULL || txt == NULL)
        return;

    old = lv_label_get_text(l);

    if (old != NULL && strcmp(old, txt) == 0)
        return;

    lv_label_set_text(l, txt);
}

static lv_obj_t *cn_label(lv_obj_t *parent, const char *txt, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);

    lv_obj_add_style(l, &st_cn, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, txt);

    return l;
}

/* 图标标签：LV_SYMBOL_* 这些符号在 montserrat 里，不走中文字体 */
static lv_obj_t *icon_label(lv_obj_t *parent, const char *txt,
                            const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);

    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, txt);

    return l;
}

static void fmt_size(long sz, char *out, int len)
{
    if (sz < 1024)
        snprintf(out, len, "%ldB", sz);
    else if (sz < 1024L * 1024L)
        snprintf(out, len, "%ldKB", sz / 1024);
    else
        snprintf(out, len, "%ldMB", sz / (1024L * 1024L));
}

/* 扩展名大写，列表右侧那列显示 "MP3 1.2MB" */
static void ext_upper(const char *name, char *out, int len)
{
    const char *dot = strrchr(name, '.');
    int i = 0;

    if (dot == NULL || dot[1] == '\0')
    {
        snprintf(out, len, "--");
        return;
    }

    for (dot++; *dot != '\0' && i < len - 1; dot++, i++)
        out[i] = (char)toupper((unsigned char)*dot);

    out[i] = '\0';
}

static lv_color_t kind_color(media_kind_t k)
{
    if (k == MK_VIDEO)
        return lv_color_hex(COLOR_VIDEO);

    if (k == MK_IMAGE)
        return lv_color_hex(COLOR_IMAGE);

    return lv_color_hex(COLOR_AUDIO);
}

static const char *kind_symbol(media_kind_t k)
{
    if (k == MK_VIDEO)
        return LV_SYMBOL_VIDEO;

    if (k == MK_IMAGE)
        return LV_SYMBOL_IMAGE;

    return LV_SYMBOL_AUDIO;
}

/* ==================== 文件扫描 ==================== */

static bool kind_of(const char *name, media_kind_t *out)
{
    static const struct
    {
        const char  *ext;
        media_kind_t kind;
    } tab[] = {
        { "mp3",  MK_AUDIO }, { "wav",  MK_AUDIO }, { "flac", MK_AUDIO },
        { "aac",  MK_AUDIO }, { "ogg",  MK_AUDIO }, { "m4a",  MK_AUDIO },
        { "mp4",  MK_VIDEO }, { "avi",  MK_VIDEO }, { "mkv",  MK_VIDEO },
        { "mov",  MK_VIDEO }, { "flv",  MK_VIDEO }, { "webm", MK_VIDEO },
        { "png",  MK_IMAGE }, { "bmp",  MK_IMAGE }, { "gif",  MK_IMAGE },
        /* jpg 收进来，但 LVGL 内置解码器只认 sjpg 格式的 jpeg，
         * 普通 jpg 会在打开时提示解码失败 —— 留着总比"文件凭空消失"好解释 */
        { "jpg",  MK_IMAGE }, { "jpeg", MK_IMAGE },
    };
    const char *dot;
    char ext[8];
    int i;
    int n = 0;

    if (name == NULL || name[0] == '\0')
        return false;

    dot = strrchr(name, '.');

    if (dot == NULL || dot[1] == '\0')
        return false;

    for (dot++; *dot != '\0' && n < (int)sizeof(ext) - 1; dot++, n++)
        ext[n] = (char)tolower((unsigned char)*dot);

    ext[n] = '\0';

    for (i = 0; i < (int)(sizeof(tab) / sizeof(tab[0])); i++)
    {
        if (strcmp(tab[i].ext, ext) == 0)
        {
            *out = tab[i].kind;
            return true;
        }
    }

    return false;
}

static int file_cmp(const void *a, const void *b)
{
    const media_file_t *x = (const media_file_t *)a;
    const media_file_t *y = (const media_file_t *)b;

    if (x->kind != y->kind)
        return (int)x->kind - (int)y->kind;

    return strcmp(x->name, y->name);
}

/*
 * 递归扫一个目录。
 * 只收普通文件，跳过隐藏文件（顺带把 "." ".." 也跳掉了）；
 * 符号链接交给 stat 去跟，深度上限保证不会被环套住。
 */
static void scan_dir(const char *dir, int depth,
                     media_file_t *out, int *n, int max, char *hint)
{
    DIR           *d;
    struct dirent *de;

    d = opendir(dir);

    if (d == NULL)
        return;

    while ((de = readdir(d)) != NULL)
    {
        char        p[MEDIA_PATH_LEN];
        struct stat st;
        media_kind_t k;
        size_t      need;

        if (*n >= max)
            break;

        if (de->d_name[0] == '.')
            continue;

        need = strlen(dir) + strlen(de->d_name) + 2;

        if (need > sizeof(p))
            continue;

        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);

        if (stat(p, &st) != 0)
            continue;

        if (S_ISDIR(st.st_mode))
        {
            if (depth > 0)
                scan_dir(p, depth - 1, out, n, max, hint);

            continue;
        }

        if (!S_ISREG(st.st_mode))
            continue;

        if (!kind_of(de->d_name, &k))
            continue;

        snprintf(out[*n].path, MEDIA_PATH_LEN, "%s", p);
        snprintf(out[*n].name, MEDIA_NAME_LEN, "%s", de->d_name);
        out[*n].kind = k;
        out[*n].size = (long)st.st_size;
        (*n)++;

        if (hint[0] == '\0')
            snprintf(hint, MEDIA_PATH_LEN, "%s", dir);
    }

    closedir(d);
}

/*
 * 扫描线程。
 * 结果先攒在 s_scan_buf 里，全部扫完再一次性挂个"就绪"标志，
 * 主线程 200ms 取一次 —— 不会出现"扫到一半列表在跳"的观感。
 */
static void *scan_worker(void *arg)
{
    static media_file_t buf[MEDIA_MAX_FILES];
    static char         envbuf[512];
    static const char  *roots[16];
    char   hint[MEDIA_PATH_LEN] = "";
    int    nr = 0;
    int    n = 0;
    int    i;
    const char *env;

    (void)arg;

    /* 默认找板上常见的那几个挂载点；cwd 也扫一遍，方便直接在目录里跑 */
    static const char *defs[] = {
        "/mnt/udisk", "/mnt/usb", "/mnt/sdcard", "/mnt/media", "/media",
        "/opt/media", "/root", "/home/root", "/data", "/tmp", "."
    };

    env = getenv("CAR_MEDIA_DIRS");

    if (env != NULL && env[0] != '\0')
    {
        /* 环境变量优先，冒号分隔，比如 CAR_MEDIA_DIRS=/root:/mnt/udisk */
        char *save = NULL;
        char *tok;

        snprintf(envbuf, sizeof(envbuf), "%s", env);
        tok = strtok_r(envbuf, ":", &save);

        while (tok != NULL && nr < (int)(sizeof(roots) / sizeof(roots[0])))
        {
            roots[nr++] = tok;
            tok = strtok_r(NULL, ":", &save);
        }
    }
    else
    {
        int max = (int)(sizeof(roots) / sizeof(roots[0]));

        for (i = 0; i < (int)(sizeof(defs) / sizeof(defs[0])) && nr < max; i++)
            roots[nr++] = defs[i];
    }

    for (i = 0; i < nr; i++)
    {
        struct stat st;

        if (stat(roots[i], &st) != 0 || !S_ISDIR(st.st_mode))
            continue;

        scan_dir(roots[i], MEDIA_SCAN_DEPTH, buf, &n, MEDIA_MAX_FILES, hint);

        if (n >= MEDIA_MAX_FILES)
            break;
    }

    qsort(buf, (size_t)n, sizeof(media_file_t), file_cmp);

    pthread_mutex_lock(&s_scan_mtx);

    memcpy(s_scan_buf, buf, sizeof(media_file_t) * (size_t)n);
    s_scan_count = n;
    snprintf(s_scan_root, sizeof(s_scan_root), "%s", hint);
    s_scan_ready = true;
    s_scan_busy = false;

    pthread_mutex_unlock(&s_scan_mtx);

    printf("[media] 扫描结束，共 %d 个文件，根目录 %s\n", n, hint[0] ? hint : "(无)");

    return NULL;
}

static void scan_start(void)
{
    pthread_t th;

    pthread_mutex_lock(&s_scan_mtx);

    if (s_scan_busy)
    {
        pthread_mutex_unlock(&s_scan_mtx);
        return;
    }

    s_scan_busy = true;
    s_scan_ready = false;

    pthread_mutex_unlock(&s_scan_mtx);

    if (pthread_create(&th, NULL, scan_worker, NULL) == 0)
    {
        pthread_detach(th);
    }
    else
    {
        pthread_mutex_lock(&s_scan_mtx);
        s_scan_busy = false;
        pthread_mutex_unlock(&s_scan_mtx);
        printf("[media] 扫描线程起不来\n");
    }
}

static bool scan_busy(void)
{
    bool b;

    pthread_mutex_lock(&s_scan_mtx);
    b = s_scan_busy;
    pthread_mutex_unlock(&s_scan_mtx);

    return b;
}

/* 主线程：把扫描结果搬进来，顺便重建图片索引 */
static bool scan_pickup(void)
{
    bool ready = false;

    pthread_mutex_lock(&s_scan_mtx);

    if (s_scan_ready)
    {
        s_count = s_scan_count;
        memcpy(s_files, s_scan_buf, sizeof(media_file_t) * (size_t)s_count);
        s_scan_ready = false;
        ready = true;
    }

    pthread_mutex_unlock(&s_scan_mtx);

    return ready;
}

/* ==================== mplayer 子进程 ==================== */

/* 触摸设备的开关在下面"视频期间的点屏退出"一节里实现，这里先声明 */
static void touch_begin(void);
static void touch_end(void);
static void touch_poll_video(void);

static const char *player_bin(void)
{
    static const char *cands[] = {
        "/usr/bin/mplayer", "/usr/local/bin/mplayer",
        "/opt/bin/mplayer", "/bin/mplayer", "/usr/sbin/mplayer"
    };
    const char *env = getenv("CAR_MPLAYER");
    int i;

    if (env != NULL && env[0] != '\0')
        return env;

    for (i = 0; i < (int)(sizeof(cands) / sizeof(cands[0])); i++)
    {
        if (access(cands[i], X_OK) == 0)
            return cands[i];
    }

    /* 都没有就交给 PATH 去碰运气，起不来会打印在控制台 */
    return "mplayer";
}

static int media_volume(void)
{
    const char *env = getenv("CAR_MEDIA_VOLUME");
    int v;

    if (env == NULL || env[0] == '\0')
    {
        /*
         * 没显式指定就跟板载音量旋钮走。
         * car_ui 里那个 ADC 条一直在采旋钮，这里直接读它算好的百分比，
         * 旋钮拧到哪，播放器就从哪开始 —— 不用再多一套音量逻辑。
         */
        v = car_ui_volume_get();
    }
    else
    {
        v = atoi(env);
    }

    if (v < 0)
        v = 0;

    if (v > 100)
        v = 100;

    return v;
}

static void child_push_dying(pid_t pid, bool video)
{
    if (s_dying_n >= MEDIA_MAX_DYING)
        return;   /* 极端情况下放弃收尸，最多留个僵尸，不影响功能 */

    s_dying[s_dying_n].pid = pid;
    s_dying[s_dying_n].video = video;
    s_dying_n++;
}

/* 把所有喊过 quit 的子进程挨个 waitpid 一下，WNOHANG 不会阻塞 */
static void child_reap_dying(void)
{
    int i = 0;

    while (i < s_dying_n)
    {
        int st;

        if (waitpid(s_dying[i].pid, &st, WNOHANG) == s_dying[i].pid)
        {
            if (s_dying[i].video && s_pid <= 0)
            {
                s_video_live = false;
                s_repaint = true;
            }

            s_dying[i] = s_dying[s_dying_n - 1];
            s_dying_n--;
        }
        else
        {
            i++;
        }
    }
}

static void player_stop(void)
{
    if (s_pid <= 0)
        return;

    if (s_in_fd >= 0 && !s_stop_req)
    {
        /* slave 模式收到 quit 就会自己退，比 kill 干净：能正常关掉 ao/vo */
        const char *q = "quit\n";

        if (write(s_in_fd, q, 5) < 0)
            printf("[media] 发 quit 失败: %s\n", strerror(errno));

        s_stop_req = true;
    }

    if (s_in_fd >= 0)
    {
        close(s_in_fd);
        s_in_fd = -1;
    }

    child_push_dying(s_pid, s_video_live);

    s_pid = -1;
    s_paused = false;
    s_playing = -1;
    s_stop_req = false;

    /* 视频进程还占着屏幕，s_video_live 保持到它真正退出（见 child_reap_dying） */
    printf("[media] 停止播放\n");
}

static void player_start(int idx)
{
    media_file_t *f;
    int   pfd[2];
    pid_t pid;

    if (idx < 0 || idx >= s_count)
        return;

    f = &s_files[idx];

    if (f->kind == MK_IMAGE)
        return;

    /* 先把上一个收了，再起新的 */
    player_stop();
    child_reap_dying();

    if (pipe(pfd) != 0)
    {
        printf("[media] 管道创建失败: %s\n", strerror(errno));
        snprintf(s_hint, sizeof(s_hint), "管道创建失败");
        return;
    }

    pid = fork();

    if (pid < 0)
    {
        close(pfd[0]);
        close(pfd[1]);
        printf("[media] fork 失败: %s\n", strerror(errno));
        snprintf(s_hint, sizeof(s_hint), "fork 失败");
        return;
    }

    if (pid == 0)
    {
        /*
         * 子进程：
         *   stdin 接管道（slave 模式从这里收 pause/quit 命令）
         *   stdout/stderr 丢 /dev/null —— mplayer 话太多，别把终端刷满
         * 参数表在 fork 之后填，栈上是本进程的副本，execv 之前都有效。
         */
        const char *argv[24];
        char vol[16];
        int  n = 0;
        int  nul;

        dup2(pfd[0], 0);

        nul = open("/dev/null", O_WRONLY);

        if (nul >= 0)
        {
            dup2(nul, 1);
            dup2(nul, 2);
            close(nul);
        }

        close(pfd[0]);
        close(pfd[1]);

        argv[n++] = player_bin();
        argv[n++] = "-slave";
        argv[n++] = "-really-quiet";
        argv[n++] = "-nojoystick";
        argv[n++] = "-nolirc";

        if (f->kind == MK_VIDEO)
        {
            /* 板子上就按你给的这条命令走：fbdev2 直出 + 缩放铺满 1024x600 */
            argv[n++] = "-vo";
            argv[n++] = "fbdev2";
            argv[n++] = "-zoom";
            argv[n++] = "-vf";
            argv[n++] = "scale=1024:600";
            /* 软解 720p 会掉帧，让它主动丢帧保音画同步 */
            argv[n++] = "-framedrop";
        }

        snprintf(vol, sizeof(vol), "%d", media_volume());
        argv[n++] = "-volume";
        argv[n++] = vol;
        argv[n++] = f->path;
        argv[n] = NULL;

        execv(argv[0], (char *const *)argv);

        _exit(127);   /* exec 失败才会走到这 */
    }

    close(pfd[0]);

    s_in_fd    = pfd[1];
    s_pid      = pid;
    s_paused   = false;
    s_stop_req = false;
    s_exec_fail = false;
    s_playing  = idx;
    s_started  = time(NULL);
    s_vol_sent = media_volume();   /* -volume 已经带上去了，别在下一轮又重发一遍 */
    s_hint[0]  = '\0';

    if (f->kind == MK_VIDEO)
    {
        s_video_live = true;

        /*
         * 视频一开就接管触摸设备，并先把队列里堆着的旧事件倒空。
         * 不倒空的话，"点列表开始播放"那一下会被当成"点屏退出"，
         * 视频刚起一帧就自己关了。
         */
        touch_begin();
    }

    printf("[media] 播放 %s\n", f->path);
}

/* 播放/暂停切换，返回 true 表示命令已发出 */
static bool player_toggle_pause(void)
{
    if (s_pid <= 0 || s_in_fd < 0)
        return false;

    if (write(s_in_fd, "pause\n", 6) < 0)
        return false;

    s_paused = !s_paused;

    return true;
}

/*
 * 主循环每轮调一次：回收子进程。
 * 播放器自己退（放完了 / 解码失败 / exec 失败）都在这里被发现。
 */
static bool player_reap(void)
{
    int   st;
    pid_t r;

    child_reap_dying();

    if (s_pid <= 0)
        return false;

    r = waitpid(s_pid, &st, WNOHANG);

    if (r != s_pid)
        return false;

    s_pid = -1;
    s_paused = false;
    s_playing = -1;

    if (s_in_fd >= 0)
    {
        close(s_in_fd);
        s_in_fd = -1;
    }

    if (s_video_live)
    {
        s_video_live = false;
        s_repaint = true;      /* 屏幕上还是视频最后一帧，整屏重画一遍 */
    }

    if (WIFEXITED(st) && WEXITSTATUS(st) == 127)
    {
        s_exec_fail = true;
        snprintf(s_hint, sizeof(s_hint),
                 "mplayer 起不来，检查 CAR_MPLAYER 路径");
        printf("[media] exec 失败，mplayer 不在 %s\n", player_bin());
    }
    else if (WIFEXITED(st))
    {
        printf("[media] 播放器退出，code=%d\n", WEXITSTATUS(st));
    }

    return true;
}

/* ==================== 视频期间的点屏退出 ==================== */

static int touch_open_dev(void)
{
    const char *env = getenv("CAR_TOUCH_DEV");
    DIR           *d;
    struct dirent *de;

    if (env != NULL && env[0] != '\0')
        return open(env, O_RDONLY | O_NONBLOCK);

    d = opendir("/dev/input");

    if (d == NULL)
        return -1;

    while ((de = readdir(d)) != NULL)
    {
        char p[128];
        char name[96] = "";
        int  fd;

        if (strncmp(de->d_name, "event", 5) != 0)
            continue;

        snprintf(p, sizeof(p), "/dev/input/%s", de->d_name);

        fd = open(p, O_RDONLY | O_NONBLOCK);

        if (fd < 0)
            continue;

        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0)
            name[0] = '\0';

        if (strstr(name, "Touch") || strstr(name, "touch") ||
            strstr(name, "Goodix") || strstr(name, "gt9")  ||
            strstr(name, "fts"))
        {
            closedir(d);
            printf("[media] 视频退出监听接在 %s (%s)\n", p, name);
            return fd;
        }

        close(fd);
    }

    closedir(d);

    return -1;
}

/* 把队列里已经堆着的旧事件读空，避免"刚点播放就被当成点屏退出" */
static void touch_drain(void)
{
    struct input_event ev;

    if (s_touch_fd < 0)
        return;

    while (read(s_touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
    {
        /* 只为了清空队列 */
    }
}

static void touch_begin(void)
{
    s_touch_fd = touch_open_dev();
    touch_drain();
}

static void touch_end(void)
{
    if (s_touch_fd >= 0)
    {
        close(s_touch_fd);
        s_touch_fd = -1;
    }
}

/* 视频在放的时候，点一下屏幕就退出 —— 不然全屏之后没有别的入口能回到界面 */
static void touch_poll_video(void)
{
    struct input_event ev;

    /* 兜底：视频真的起来了但设备还没打开，这里补开一次 */
    if (s_touch_fd < 0)
        touch_begin();

    if (s_touch_fd < 0)
        return;

    while (read(s_touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
    {
        if (ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 1)
        {
            printf("[media] 点屏退出视频\n");
            player_stop();
            touch_end();
            break;
        }
    }
}

/* ==================== 看图浮层 ==================== */

static void image_show(int pos);
static void image_close(void);

static void image_btn_cb(lv_event_t *e)
{
    int step = (int)(lv_uintptr_t)lv_event_get_user_data(e);

    if (step == 0)
    {
        image_close();
        return;
    }

    image_show(g_img_pos + step);
}

static void image_build_overlay(void)
{
    lv_obj_t *scrim;
    lv_obj_t *btn;
    lv_obj_t *lab;

    scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(scrim, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(scrim, COLOR_DARK, 0);
    lv_obj_set_style_bg_opa(scrim, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(scrim, 0, 0);
    lv_obj_set_style_radius(scrim, 0, 0);
    lv_obj_set_style_pad_all(scrim, 0, 0);
    lv_obj_clear_flag(scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);   /* 吃掉点击，别透到下面的页面 */
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_HIDDEN);

    g_img_scrim = scrim;

    g_img_title = cn_label(scrim, "", lv_color_hex(0xF2EFE9));
    lv_obj_set_width(g_img_title, 760);
    lv_label_set_long_mode(g_img_title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(g_img_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_img_title, LV_ALIGN_TOP_MID, 0, 18);

    /* 关闭 */
    btn = lv_obj_create(scrim);
    lv_obj_set_size(btn, 48, 48);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x2B2B2B), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_80, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, -18, 16);
    lv_obj_add_event_cb(btn, image_btn_cb, LV_EVENT_CLICKED, (void *)(lv_uintptr_t)0);

    lab = icon_label(btn, LV_SYMBOL_CLOSE, &lv_font_montserrat_28, lv_color_hex(0xFFFFFF));
    lv_obj_center(lab);

    /* 上一张 */
    btn = lv_obj_create(scrim);
    lv_obj_set_size(btn, 56, 56);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x2B2B2B), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_70, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(btn, LV_ALIGN_LEFT_MID, 16, 0);
    lv_obj_add_event_cb(btn, image_btn_cb, LV_EVENT_CLICKED, (void *)(lv_uintptr_t)(-1));

    lab = icon_label(btn, LV_SYMBOL_LEFT, &lv_font_montserrat_28, lv_color_hex(0xFFFFFF));
    lv_obj_center(lab);

    /* 下一张 */
    btn = lv_obj_create(scrim);
    lv_obj_set_size(btn, 56, 56);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x2B2B2B), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_70, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(btn, LV_ALIGN_RIGHT_MID, -16, 0);
    lv_obj_add_event_cb(btn, image_btn_cb, LV_EVENT_CLICKED, (void *)(lv_uintptr_t)1);

    lab = icon_label(btn, LV_SYMBOL_RIGHT, &lv_font_montserrat_28, lv_color_hex(0xFFFFFF));
    lv_obj_center(lab);

    /* 底部 "3 / 12" */
    g_img_index = icon_label(scrim, "", &lv_font_montserrat_14, lv_color_hex(0x9A968F));
    lv_obj_align(g_img_index, LV_ALIGN_BOTTOM_MID, 0, -18);
}

static void image_close(void)
{
    if (g_img_obj != NULL)
    {
        lv_obj_del(g_img_obj);
        g_img_obj = NULL;
    }

    if (g_img_scrim != NULL)
        lv_obj_add_flag(g_img_scrim, LV_OBJ_FLAG_HIDDEN);
}

/*
 * 显示第 pos 张（越界就循环）。
 * 每次换图都重建控件：lv_img 换了 src 之后 zoom 要重算，
 * gif 和静态图的控件类型还不一样，删了重建比原地改干净。
 */
static void image_show(int pos)
{
    char        lvpath[MEDIA_PATH_LEN + 8];
    const char *path;
    char        buf[64];

    if (s_img_count <= 0)
        return;

    if (pos < 0)
        pos = s_img_count - 1;

    if (pos >= s_img_count)
        pos = 0;

    g_img_pos = pos;
    path = s_files[s_img_of[pos]].path;

    /* LVGL 的文件系统接口要带盘符，lv_conf.h 里 STDIO 配的是 'A' */
    snprintf(lvpath, sizeof(lvpath), "A:%s", path);

    label_set_if(g_img_title, s_files[s_img_of[pos]].name);

    snprintf(buf, sizeof(buf), "%d / %d", pos + 1, s_img_count);
    label_set_if(g_img_index, buf);

    if (g_img_obj != NULL)
    {
        lv_obj_del(g_img_obj);
        g_img_obj = NULL;
    }

#if LV_USE_GIF
    if (strstr(path, ".gif") != NULL || strstr(path, ".GIF") != NULL)
    {
        /* gif 有自己的动画控件，不走 lv_img 的缩放 */
        lv_obj_t *gif = lv_gif_create(g_img_scrim);

        lv_gif_set_src(gif, lvpath);
        lv_obj_align(gif, LV_ALIGN_CENTER, 0, 8);
        g_img_obj = gif;

        lv_obj_add_flag(g_img_scrim, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(g_img_scrim, LV_OBJ_FLAG_HIDDEN);
        return;
    }
#endif

    {
        lv_img_header_t hdr;
        int      avail_w = 864;      /* 1024 - 左右各 80 */
        int      avail_h = 440;      /* 600 - 上下各 80 */
        uint16_t zoom = LV_IMG_ZOOM_NONE;
        lv_obj_t *img;

        if (lv_img_decoder_get_info(lvpath, &hdr) != LV_RES_OK)
        {
            /* 内置解码器只认 png / bmp / sjpg；普通 jpg 会走到这里 */
            lv_obj_t *tip = cn_label(g_img_scrim,
                                     "这张图解不了\n"
                                     "LVGL 内置解码器只支持 png / bmp / gif\n"
                                     "jpg 请先转成 png", lv_color_hex(0xE0A08A));
            lv_obj_set_style_text_align(tip, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_align(tip, LV_ALIGN_CENTER, 0, 0);
            g_img_obj = tip;

            lv_obj_add_flag(g_img_scrim, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_clear_flag(g_img_scrim, LV_OBJ_FLAG_HIDDEN);
            printf("[media] 解码失败: %s\n", path);
            return;
        }

        img = lv_img_create(g_img_scrim);

        /* REAL 模式让控件尺寸跟着 zoom 走，lv_obj_align(CENTER) 才能真的居中 */
        lv_img_set_size_mode(img, LV_IMG_SIZE_MODE_REAL);
        lv_img_set_src(img, lvpath);

        if (hdr.w > avail_w)
            zoom = (uint16_t)((avail_w * LV_IMG_ZOOM_NONE) / hdr.w);

        if ((hdr.h * (int)zoom) / LV_IMG_ZOOM_NONE > avail_h)
            zoom = (uint16_t)((avail_h * LV_IMG_ZOOM_NONE) / hdr.h);

        if (zoom < 8)
            zoom = 8;

        lv_img_set_zoom(img, zoom);
        lv_obj_align(img, LV_ALIGN_CENTER, 0, 8);

        g_img_obj = img;
    }

    lv_obj_add_flag(g_img_scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(g_img_scrim, LV_OBJ_FLAG_HIDDEN);
}

/* ==================== 列表与封面 ==================== */

static void row_click_cb(lv_event_t *e)
{
    int idx = (int)(lv_uintptr_t)lv_event_get_user_data(e);
    int i;

    if (idx < 0 || idx >= s_count)
        return;

    if (s_files[idx].kind == MK_IMAGE)
    {
        /* 列表下标 -> 图片序号，换算完再开浮层定位到这张 */
        for (i = 0; i < s_img_count; i++)
        {
            if (s_img_of[i] == idx)
            {
                image_show(i);
                return;
            }
        }

        return;
    }

    player_start(idx);
}

static void rescan_cb(lv_event_t *e)
{
    (void)e;

    snprintf(s_hint, sizeof(s_hint), "正在扫描…");
    scan_start();
}

static void row_create(int idx)
{
    media_file_t *f = &s_files[idx];
    char          meta[32];
    char          ext[8];
    lv_obj_t     *row;
    lv_obj_t     *lab;

    row = lv_obj_create(g_list);
    lv_obj_set_size(row, lv_pct(100), 52);
    lv_obj_set_style_bg_color(row, COLOR_CARD2, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, row_click_cb, LV_EVENT_CLICKED, (void *)(lv_uintptr_t)idx);

    lab = icon_label(row, kind_symbol(f->kind), &lv_font_montserrat_28,
                     kind_color(f->kind));
    lv_obj_align(lab, LV_ALIGN_LEFT_MID, 12, 0);

    lab = cn_label(row, f->name, COLOR_TEXT);
    lv_obj_set_width(lab, 200);
    lv_label_set_long_mode(lab, LV_LABEL_LONG_DOT);
    lv_obj_align(lab, LV_ALIGN_LEFT_MID, 48, 0);

    ext_upper(f->name, ext, sizeof(ext));
    {
        char sz[24];

        fmt_size(f->size, sz, sizeof(sz));
        snprintf(meta, sizeof(meta), "%s %s", ext, sz);
    }

    lab = icon_label(row, meta, &lv_font_montserrat_14, COLOR_TEXT_DIM);
    lv_obj_align(lab, LV_ALIGN_RIGHT_MID, -10, 0);
}

static void list_rebuild(void)
{
    int i;

    if (g_list == NULL)
        return;

    lv_obj_clean(g_list);

    if (s_count == 0)
    {
        lv_obj_t *l = cn_label(g_list,
                               "没扫到文件\n"
                               "把 mp3 / mp4 / png / bmp 放到\n"
                               "/mnt/udisk 或 /root 下，再点「重新扫描」",
                               COLOR_TEXT_DIM);

        lv_obj_set_width(l, lv_pct(100));
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        return;
    }

    for (i = 0; i < s_count; i++)
        row_create(i);
}

/* 扫描结果落地后重建图片索引，看图翻页要用 */
static void image_index_build(void)
{
    int i;

    s_img_count = 0;

    for (i = 0; i < s_count; i++)
    {
        if (s_files[i].kind == MK_IMAGE)
        {
            s_img_of[s_img_count] = i;
            s_img_count++;
        }
    }
}

/* ==================== 播放控制 ==================== */

/* 在当前文件后面找下一个能播的（跳过图片），dir = -1 往前找 */
static void play_neighbor(int dir)
{
    int i;
    int start = (s_playing >= 0) ? s_playing : 0;

    if (s_count <= 0)
        return;

    for (i = 1; i <= s_count; i++)
    {
        int k = start + dir * i;

        if (k < 0)
            k += s_count;

        if (k >= s_count)
            k -= s_count;

        if (s_files[k].kind != MK_IMAGE)
        {
            player_start(k);
            return;
        }
    }
}

static void ctrl_cb(lv_event_t *e)
{
    int act = (int)(lv_uintptr_t)lv_event_get_user_data(e);

    if (act == 0)
    {
        play_neighbor(-1);
    }
    else if (act == 1)
    {
        if (s_pid > 0)
        {
            player_toggle_pause();
        }
        else if (s_playing >= 0 && s_files[s_playing].kind != MK_IMAGE)
        {
            player_start(s_playing);
        }
        else
        {
            play_neighbor(1);
        }
    }
    else if (act == 2)
    {
        play_neighbor(1);
    }
    else
    {
        player_stop();
    }
}

/* ==================== 状态同步 ==================== */

static void ui_sync(void)
{
    char buf[160];

    if (g_status == NULL)
        return;

    /* 右上角状态 */
    if (scan_busy())
        snprintf(buf, sizeof(buf), "扫描中");
    else if (s_pid > 0)
        snprintf(buf, sizeof(buf), s_paused ? "已暂停" : "播放中");
    else if (s_exec_fail)
        snprintf(buf, sizeof(buf), "启动失败");
    else
        snprintf(buf, sizeof(buf), "空闲");

    if (strcmp(buf, s_status_last) != 0)
    {
        label_set_if(g_status, buf);
        snprintf(s_status_last, sizeof(s_status_last), "%s", buf);
    }

    /* 封面 */
    if (s_playing >= 0)
    {
        char sz[24];

        fmt_size(s_files[s_playing].size, sz, sizeof(sz));
        label_set_if(g_cover_name, s_files[s_playing].name);
        snprintf(buf, sizeof(buf), "%s · %s",
                 s_files[s_playing].kind == MK_VIDEO ? "视频" : "音频", sz);
        label_set_if(g_cover_meta, buf);
        label_set_if(g_cover_icon,
                     s_files[s_playing].kind == MK_VIDEO ? LV_SYMBOL_VIDEO
                                                         : LV_SYMBOL_AUDIO);
    }
    else
    {
        label_set_if(g_cover_name, "未选择文件");
        label_set_if(g_cover_meta, s_hint[0] ? s_hint : "点右边列表里的文件开始播放");
        label_set_if(g_cover_icon, LV_SYMBOL_PLAY);
    }

    /* 播放键图标 */
    label_set_if(g_play_icon,
                 (s_pid > 0 && !s_paused) ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);

    /* 已播放时长 */
    if (s_pid > 0)
    {
        time_t now = time(NULL);
        long   d = (long)(now - s_started);

        if (d < 0)
            d = 0;

        snprintf(buf, sizeof(buf), "已播放 %02ld:%02ld", d / 60, d % 60);
    }
    else
    {
        snprintf(buf, sizeof(buf), "已播放 --:--");
    }

    label_set_if(g_elapsed, buf);

    /* 列表数量 */
    snprintf(buf, sizeof(buf), "共 %d 个", s_count);
    label_set_if(g_count, buf);

    /*
     * 播放中跟随音量旋钮。
     * mplayer 的 slave 命令 "volume <0~100> 1" 是绝对值模式（末尾的 1），
     * 只在不等于上次发过的值时才写管道，旋钮不动就一个字节都不发。
     */
    if (s_pid > 0 && s_in_fd >= 0)
    {
        int v = media_volume();

        if (v != s_vol_sent)
        {
            char cmd[32];

            snprintf(cmd, sizeof(cmd), "volume %d 1\n", v);

            if (write(s_in_fd, cmd, strlen(cmd)) >= 0)
                s_vol_sent = v;
        }
    }

    if (g_root_hint != NULL)
    {
        if (s_scan_root[0] != '\0')
            snprintf(buf, sizeof(buf), "扫描目录 %s", s_scan_root);
        else
            snprintf(buf, sizeof(buf), "扫描目录 --");

        label_set_if(g_root_hint, buf);
    }
}

static void media_timer_cb(lv_timer_t *t)
{
    (void)t;

    if (scan_pickup())
    {
        image_index_build();
        list_rebuild();
    }

    ui_sync();
}

/* ==================== 页面构建 ==================== */

static lv_obj_t *card_new(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *c = lv_obj_create(parent);

    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_color(c, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 18, 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_border_color(c, COLOR_LINE, 0);
    lv_obj_set_style_pad_all(c, 16, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);

    return c;
}

static lv_obj_t *ctrl_btn(lv_obj_t *parent, int x, int y, const char *sym,
                          int act, bool accent)
{
    lv_obj_t *b = lv_obj_create(parent);
    lv_obj_t *l;

    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, 96, 64);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_bg_color(b, accent ? lv_color_hex(0xF6EEDF) : COLOR_CARD2, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, accent ? COLOR_ACCENT : COLOR_LINE, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(b, ctrl_cb, LV_EVENT_CLICKED, (void *)(lv_uintptr_t)act);

    l = icon_label(b, sym, &lv_font_montserrat_28,
                   accent ? COLOR_ACCENT : COLOR_TEXT);
    lv_obj_center(l);

    if (act == 1)
        g_play_icon = l;

    return b;
}

static void build_player_card(lv_obj_t *page, int x, int y, int w, int h)
{
    lv_obj_t *card = card_new(page, x, y, w, h);
    lv_obj_t *panel;
    lv_obj_t *lab;
    int inner_w = w - 32;

    lab = cn_label(card, "影音中心", COLOR_TEXT);
    lv_obj_align(lab, LV_ALIGN_TOP_LEFT, 0, 0);

    g_status = cn_label(card, "空闲", COLOR_TEXT_DIM);
    lv_obj_align(g_status, LV_ALIGN_TOP_RIGHT, 0, 0);

    /* 封面：播放时当"现在在放什么"的看板 */
    panel = lv_obj_create(card);
    lv_obj_set_pos(panel, 0, 36);
    lv_obj_set_size(panel, inner_w, 190);
    lv_obj_set_style_bg_color(panel, COLOR_CARD2, 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 16, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    g_cover_icon = icon_label(panel, LV_SYMBOL_PLAY, &lv_font_montserrat_42,
                              lv_color_hex(0xB9B2A8));
    lv_obj_align(g_cover_icon, LV_ALIGN_CENTER, 0, -44);

    g_cover_name = cn_label(panel, "未选择文件", COLOR_TEXT);
    lv_obj_set_width(g_cover_name, inner_w - 48);
    lv_label_set_long_mode(g_cover_name, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(g_cover_name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_cover_name, LV_ALIGN_CENTER, 0, 16);

    g_cover_meta = cn_label(panel, "点右边列表里的文件开始播放", COLOR_TEXT_DIM);
    lv_obj_set_width(g_cover_meta, inner_w - 48);
    lv_label_set_long_mode(g_cover_meta, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(g_cover_meta, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_cover_meta, LV_ALIGN_CENTER, 0, 46);

    /* 已播放时长 */
    g_elapsed = cn_label(card, "已播放 --:--", COLOR_TEXT_DIM);
    lv_obj_align(g_elapsed, LV_ALIGN_TOP_LEFT, 2, 236);

    /* 控制键：上一首 / 播放暂停 / 下一首 / 停止，四个 96 宽等距铺开 */
    {
        int gap = (inner_w - 4 * 96) / 3;

        ctrl_btn(card, 0,                 272, LV_SYMBOL_PREV, 0, false);
        ctrl_btn(card, 96 + gap,          272, LV_SYMBOL_PLAY, 1, true);
        ctrl_btn(card, 2 * (96 + gap),    272, LV_SYMBOL_NEXT, 2, false);
        ctrl_btn(card, 3 * (96 + gap),    272, LV_SYMBOL_STOP, 3, false);
    }

    lab = cn_label(card, "视频全屏播放，点一下屏幕就退出；音频走板载声卡",
                   COLOR_TEXT_DIM);
    lv_obj_set_width(lab, inner_w);
    lv_label_set_long_mode(lab, LV_LABEL_LONG_DOT);
    lv_obj_align(lab, LV_ALIGN_TOP_LEFT, 2, 352);
}

static void build_list_card(lv_obj_t *page, int x, int y, int w, int h)
{
    lv_obj_t *card = card_new(page, x, y, w, h);
    lv_obj_t *lab;
    lv_obj_t *btn;
    int inner_w = w - 32;

    lab = cn_label(card, "本地文件", COLOR_TEXT);
    lv_obj_align(lab, LV_ALIGN_TOP_LEFT, 0, 0);

    g_count = cn_label(card, "共 0 个", COLOR_TEXT_DIM);
    lv_obj_align(g_count, LV_ALIGN_TOP_RIGHT, 0, 0);

    g_root_hint = cn_label(card, "扫描目录 --", COLOR_TEXT_DIM);
    lv_obj_set_width(g_root_hint, inner_w);
    lv_label_set_long_mode(g_root_hint, LV_LABEL_LONG_DOT);
    lv_obj_align(g_root_hint, LV_ALIGN_TOP_LEFT, 0, 26);

    g_list = lv_obj_create(card);
    lv_obj_set_pos(g_list, 0, 50);
    lv_obj_set_size(g_list, inner_w, 306);
    lv_obj_set_style_bg_opa(g_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_list, 0, 0);
    lv_obj_set_style_pad_all(g_list, 0, 0);
    lv_obj_set_style_pad_row(g_list, 8, 0);
    lv_obj_set_style_pad_column(g_list, 0, 0);
    lv_obj_set_flex_flow(g_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(g_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_list, LV_SCROLLBAR_MODE_AUTO);

    btn = lv_obj_create(card);
    lv_obj_set_pos(btn, 0, 362);
    lv_obj_set_size(btn, inner_w, 38);
    lv_obj_set_style_bg_color(btn, COLOR_CARD2, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, COLOR_LINE, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(btn, rescan_cb, LV_EVENT_CLICKED, NULL);

    lab = icon_label(btn, LV_SYMBOL_REFRESH, &lv_font_montserrat_14, COLOR_TEXT);
    lv_obj_align(lab, LV_ALIGN_LEFT_MID, 14, 0);

    lab = cn_label(btn, "重新扫描", COLOR_TEXT);
    lv_obj_align(lab, LV_ALIGN_CENTER, 0, 0);
}

void media_page_build(lv_obj_t *parent)
{
    if (parent == NULL)
        return;

    s_font_cn = SourceHanSansCN_Light_14;
    s_font_cn.fallback = &lv_font_montserrat_14;

    lv_style_init(&st_cn);
    lv_style_set_text_font(&st_cn, &s_font_cn);

    /* 左边播放器，右边文件列表 */
    build_player_card(parent, 24, 20, 560, 432);
    build_list_card(parent, 600, 20, 400, 432);

    image_build_overlay();

    lv_timer_create(media_timer_cb, MEDIA_TICK_MS, NULL);

    /* 进页面就先扫一遍，省得用户还得点一次 */
    snprintf(s_hint, sizeof(s_hint), "正在扫描…");
    scan_start();

    ui_sync();
}

/* ==================== 主循环接口 ==================== */

void media_pump(void)
{
    if (player_reap())
    {
        if (s_video_live == false)
            touch_end();
    }

    if (s_video_live)
        touch_poll_video();
    else
        touch_end();

    if (s_repaint)
    {
        s_repaint = false;

        /* 屏幕上还是视频最后一帧，整屏标脏让 LVGL 重画 */
        lv_obj_invalidate(lv_scr_act());
    }
}

bool media_video_takeover(void)
{
    return s_video_live;
}