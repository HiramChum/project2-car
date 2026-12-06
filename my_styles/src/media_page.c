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
#include <stdint.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <time.h>
#include <linux/input.h>
#include <linux/fb.h>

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

/* ===== 进度条 ===== */
#define VBAR_PAD_X        48      /* 视频进度条左右留白 */
#define VBAR_BAND_H       48      /* 视频进度条底带高度 */
#define VBAR_TRACK_H      6       /* 轨道粗细 */
#define VBAR_IDLE_MS      3000    /* 多久没人碰就自动收起来 */
#define VBAR_LINGER_MS    600     /* 拖完手抬起后，进度条再停这么久，让人看清拖到哪儿 */
#define VBAR_REDRAW_MS    50      /* 暂停状态下隔多久补画一次（seek 后 mplayer 会重绘整帧） */
#define VBAR_SETTLE_MS    180     /* 刚发完 pause 等这么久再画，等 mplayer 把手里那几帧吐完 */
#define VBAR_CLOSE_W      64      /* 底带右侧退出键的宽度 */

/* 音乐进度条（LVGL 控件，摆在播放器卡片里） */
#define BAR_TRACK_Y       258     /* 轨道纵向位置 */
#define BAR_TRACK_H       6       /* 轨道粗细 */
#define BAR_KNOB_D        14      /* 圆点直径 */
#define BAR_KNOB_Y        254     /* 圆点纵向位置：轨道居中 */
#define BAR_HIT_Y         244     /* 透明热区上沿 */
#define BAR_HIT_H         32      /* 透明热区高度，手指好按 */

/* ===== 固定媒体目录 ===== */
/*
 * 播放器只认这一个目录，音视频丢进去就完事，不用管 U 盘挂在哪。
 * 想换地方就 export CAR_MEDIA_DIR=/xxx。
 * 目录不存在会自动建；文件系统只读建不了，就退回 /tmp/media。
 *
 * 写死 /media 的根：板上音视频都直接放这儿，扫一层就够，
 * 不再往下钻 —— 否则会钻进 /media/sdcard0、/media/udisk0 这些挂载点，
 * 把卡里的东西混进列表。
 */
#define MEDIA_FIXED_DIR   "/media"
#define MEDIA_FIXED_DEPTH 1
#define MEDIA_FIXED_BAK   "/tmp/media"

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
static media_child_t   s_dying[MEDIA_MAX_DYING];
static int             s_dying_n;
static int             s_touch_fd = -1;   /* 视频期间监听"点屏退出" */
static int             s_vol_sent = -1;   /* 上次发给 mplayer 的音量，避免每 200ms 重复发 */
static bool            s_exec_fail;
static char            s_hint[96] = "";   /* 临时提示，比如 mplayer 起不来 */

/*
 * ===== 视频全屏进度条 =====
 *
 * 全屏播放期间 LVGL 整个停摆（主循环跳过 lv_timer_handler），lv_obj 画不上去，
 * 只能自己 mmap /dev/fb0 直接写像素。写进去的东西 mplayer 下一帧会整片刷掉，
 * 所以主循环每轮都要补画一次。
 */
static int             s_fbv_fd = -1;
static uint8_t        *s_fbv_mem;         /* mmap 到的显存首地址 */
static size_t          s_fbv_size;        /* mmap 长度，munmap 要用 */
static int             s_fbv_w;
static int             s_fbv_h;
static int             s_fbv_bpp;         /* 16 / 24 / 32 */
static size_t          s_fbv_line;        /* 一行多少字节 */
static bool            s_vbar_on;         /* 进度条此刻是否在屏幕上 */
static uint32_t        s_vbar_hide_at;    /* 到这个时刻就自动收起来 */
static bool            s_vbar_drag;       /* 手指正压在进度条上拖 */
static double          s_vbar_drag_ratio; /* 拖动中的位置比例 0~1 */
static bool            s_vbar_exit;       /* 用户点了底带右侧 ✕，请求退出视频 */
static uint32_t        s_vbar_next_draw;  /* 下一次补画的时刻 */
static uint32_t        s_vbar_ready_at;   /* 到这个时刻才允许落笔（等 mplayer 停干净） */
static bool            s_vbar_paused;     /* 这次是进度条把视频按停的，收起来要恢复 */
static bool            s_vbar_seeked;     /* 进度条期间跳转过，底带备份已经对不上了 */
static bool            s_vbar_hold;       /* 手已经抬了，进度条先停在目标位置，退场时才真跳 */
static double          s_vbar_pend_ratio; /* 攒着的那一跳，退场时执行 */
static uint8_t        *s_vbar_bak;        /* 底带像素备份，收起来时还原 */
static bool            s_vbar_saved;      /* 备份是否有效 */

/* 这几个实现放在文件靠后，先声明一下，免得播放链路里提前调用时没有原型 */
static bool fbv_open(void);
static void fbv_close(void);
static void vbar_show(void);
static void vbar_hide(void);
static void vbar_draw(void);
static bool player_seek_ratio(double ratio);

/* ===== 视频期间的触摸 ===== */
static int             s_touch_x = -1;    /* 最近一次触摸坐标，已换算成屏幕像素 */
static int             s_touch_y = -1;
static bool            s_touch_down;
static bool            s_touch_pending;   /* 按下了但坐标还没到，等报上来再判定 */
static int             s_abs_x_min;       /* 触摸屏原始量程，用来做换算 */
static int             s_abs_x_max;
static int             s_abs_y_min;
static int             s_abs_y_max;

/*
 * ===== mplayer 的 stdout =====
 *
 * slave 模式下 mplayer 会把 ANS_ 开头的应答打到 stdout，
 * 其中 ANS_TIME_POSITION=12.34 就是当前播放位置（秒）。
 * 歌词要对上时间，只能靠它，所以 stdout 单独接一根管道，专线程读。
 */
static int              s_out_fd = -1;
static pthread_t        s_out_tid;
static volatile bool    s_out_run;      /* 读线程还活着 */
static volatile bool    s_out_thread;   /* 线程是否在跑（停的时候等它收尾） */
static pthread_mutex_t  s_pos_mtx = PTHREAD_MUTEX_INITIALIZER;
static double           s_pos_sec;      /* 当前播放位置，秒 */
static bool             s_pos_ok;       /* 至少收到过一次应答 */
static double           s_clk_sec;      /* 秒表兜底：mplayer 不应答时靠它走歌词 */
static double           s_dur_sec;      /* 总时长，秒；0 = 还不知道 */
static bool             s_dur_ok;       /* 总时长是否已经拿到 */
static bool             s_probe_busy;   /* 时长兜底探测线程是否在跑 */

/* ===== 歌词（.lrc） ===== */
#define LYR_MAX       160
#define LYR_TEXT_LEN  96

typedef struct {
    int  ms;                     /* 时间点，毫秒 */
    char text[LYR_TEXT_LEN];
} lyr_line_t;

static lyr_line_t s_lyr[LYR_MAX];
static int        s_lyr_n;      /* 0 = 这首歌没有歌词 */
static int        s_lyr_cur = -2;   /* 已经显示到第几句，-2 = 还没算过 */

/* ===== UI 控件 ===== */
static lv_font_t  s_font_cn;
static lv_style_t st_cn;

static lv_obj_t *g_status;      /* 右上角：播放中 / 已暂停 / 空闲 */
static lv_obj_t *g_cover_icon;  /* 封面大图标 */
static lv_obj_t *g_cover_name;  /* 封面文件名 */
static lv_obj_t *g_cover_meta;  /* 封面补充信息 */
static lv_obj_t *g_lyr_prev;    /* 歌词：上一句 */
static lv_obj_t *g_lyr_cur;     /* 歌词：当前句 */
static lv_obj_t *g_lyr_next;    /* 歌词：下一句 */
static lv_obj_t *g_elapsed;     /* 已播放 / 总时长 */
static int       s_len_try;     /* 已经问过几次 get_length */

/* ===== 播放进度条（音乐用，跟高亮歌词吃同一份位置数据） ===== */
static lv_obj_t *g_bar_track;   /* 轨道：一条灰线 */
static lv_obj_t *g_bar_fill;    /* 已播放：一段暖色 */
static lv_obj_t *g_bar_knob;    /* 圆点：当前位置 */
static lv_obj_t *g_bar_hit;     /* 透明热区：接按下/拖动/抬手 */
static bool      s_bar_drag;    /* 手指正压着进度条 */
static double    s_bar_ratio;   /* 拖动中的位置比例 0~1 */
static double    s_bar_last = -1.0;  /* 上次画的比例，没变就不重画 */
static int       s_lyr_press_x; /* 在歌词区按下时的横坐标，拖动算位移 */
static double    s_lyr_press_r; /* 按下那一刻的播放比例，拖动从这儿起算 */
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

/*
 * bmp 不走 LVGL 自带的解码器，自己把整幅图读进内存做成 lv_img_dsc_t。
 * 原因：lv_bmp 的 decoder 是逐行喂数据的（每行缓冲高度只有 1），
 * 而 lv_img 一旦设了 zoom 就要按整图采样（_lv_img_buf_transform 会用
 * src_h 做越界判断）。逐行模式下 src_h == 1，缩放后采样点全越界，
 * 全部被判成透明，界面就只剩黑底。给整图数据，缩放才成立。
 * png 没这问题，lodepng_decode32 本来就是整图解码。
 */
static uint8_t    *g_bmp_buf;
static lv_img_dsc_t g_bmp_dsc;

static void bmp_free(void);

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

/* 秒 -> mm:ss，超过一小时才补小时位，已播放标签用它 */
static void fmt_time(double sec, char *out, int len)
{
    long s = (long)(sec + 0.5);

    if (s < 0)
        s = 0;

    if (s >= 3600)
        snprintf(out, len, "%ld:%02ld:%02ld", s / 3600, (s / 60) % 60, s % 60);
    else
        snprintf(out, len, "%02ld:%02ld", s / 60, s % 60);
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
 * 固定媒体目录：拿到路径，顺手保证它存在。
 * 返回值一定指向 s_fixed_dir，UI 和扫描线程共用这一个字符串。
 */
static char s_fixed_dir[MEDIA_PATH_LEN];

static const char *media_fixed_dir(void)
{
    const char *env = getenv("CAR_MEDIA_DIR");
    struct stat st;

    if (env != NULL && env[0] != '\0')
        snprintf(s_fixed_dir, sizeof(s_fixed_dir), "%s", env);
    else
        snprintf(s_fixed_dir, sizeof(s_fixed_dir), "%s", MEDIA_FIXED_DIR);

    if (stat(s_fixed_dir, &st) == 0 && S_ISDIR(st.st_mode))
        return s_fixed_dir;

    if (mkdir(s_fixed_dir, 0755) == 0)
    {
        printf("[media] 新建媒体目录 %s，往里放音视频就行\n", s_fixed_dir);
        return s_fixed_dir;
    }

    /* 建不了（多半是文件系统只读），退到 tmp 让功能先跑起来 */
    if (env == NULL || env[0] == '\0')
    {
        snprintf(s_fixed_dir, sizeof(s_fixed_dir), "%s", MEDIA_FIXED_BAK);
        mkdir(s_fixed_dir, 0755);

        printf("[media] %s 建不了，改用 %s\n", MEDIA_FIXED_DIR, s_fixed_dir);
    }

    return s_fixed_dir;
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
    /* 兜底目录：板上常见的挂载点；cwd 也扫一遍，方便直接在目录里跑 */
    static const char  *defs[] = {
        "/mnt/udisk", "/mnt/usb", "/mnt/sdcard", "/mnt/media", "/media",
        "/opt/media", "/root", "/home/root", "/data", "/tmp", "."
    };
    char   hint[MEDIA_PATH_LEN] = "";
    int    nr = 0;
    int    n = 0;
    int    i;
    const char *env;

    (void)arg;

    /*
     * 固定目录优先：音视频丢进 /media 根就只扫这一层，
     * 不会钻进 sdcard0 / udisk0 这些挂载点，也不会把配置文件当媒体。
     * 固定目录里没东西，才退回去找 U 盘和常见挂载点。
     */
    {
        const char  *fixed = media_fixed_dir();
        struct stat  st;

        if (stat(fixed, &st) == 0 && S_ISDIR(st.st_mode))
            scan_dir(fixed, MEDIA_FIXED_DEPTH, buf, &n, MEDIA_MAX_FILES, hint);

        if (n > 0)
            goto done;
    }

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

done:
    qsort(buf, (size_t)n, sizeof(media_file_t), file_cmp);

    pthread_mutex_lock(&s_scan_mtx);

    memcpy(s_scan_buf, buf, sizeof(media_file_t) * (size_t)n);
    s_scan_count = n;
    snprintf(s_scan_root, sizeof(s_scan_root), "%s", hint);
    s_scan_ready = true;
    s_scan_busy = false;

    pthread_mutex_unlock(&s_scan_mtx);

    if (hint[0] != '\0')
        printf("[media] 扫描结束，共 %d 个文件，根目录 %s\n", n, hint);
    else
        printf("[media] 扫描结束，没找到文件，把音视频丢进 %s\n", media_fixed_dir());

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

/* ==================== mplayer stdout 读取 ==================== */

static void pos_store(double sec)
{
    pthread_mutex_lock(&s_pos_mtx);
    s_pos_sec = sec;
    s_pos_ok = true;
    pthread_mutex_unlock(&s_pos_mtx);
}

static void dur_store(double sec)
{
    if (sec <= 0.0)
        return;

    pthread_mutex_lock(&s_pos_mtx);
    s_dur_sec = sec;
    s_dur_ok = true;
    pthread_mutex_unlock(&s_pos_mtx);
}

/* 一次取回位置和总时长，省得界面那边反复加锁 */
static void pos_get(double *pos, double *dur)
{
    pthread_mutex_lock(&s_pos_mtx);
    *pos = s_pos_ok ? s_pos_sec : s_clk_sec;
    *dur = s_dur_ok ? s_dur_sec : 0.0;
    pthread_mutex_unlock(&s_pos_mtx);
}

/*
 * 兜底：mplayer 死活不回 ANS_LENGTH 时，另起一个进程把时长问出来。
 *   mplayer -identify -vo null -ao null -frames 0 <file>
 * 只解析文件头不真播，输出里的 ID_LENGTH= 就是秒数。
 * 丢在子线程里跑，主线程该画界面画界面，不卡这一下。
 */
static void *dur_probe_thread(void *arg)
{
    char  *path = (char *)arg;
    char   cmd[MEDIA_PATH_LEN + 128];
    char   line[512];
    FILE  *fp;
    double d = 0.0;

    snprintf(cmd, sizeof(cmd),
             "%s -identify -vo null -ao null -frames 0 '%s' 2>/dev/null",
             player_bin(), path);

    fp = popen(cmd, "r");

    if (fp != NULL)
    {
        while (fgets(line, sizeof(line), fp) != NULL)
        {
            const char *p = strstr(line, "ID_LENGTH=");

            if (p != NULL)
            {
                d = atof(p + 10);
                break;
            }
        }

        pclose(fp);
    }

    if (d > 0.0)
        dur_store(d);

    free(path);
    s_probe_busy = false;

    return NULL;
}

static void dur_probe_async(const char *path)
{
    pthread_t tid;
    char     *copy;

    if (s_probe_busy || path == NULL)
        return;

    copy = malloc(strlen(path) + 1);

    if (copy == NULL)
        return;

    strcpy(copy, path);
    s_probe_busy = true;

    if (pthread_create(&tid, NULL, dur_probe_thread, copy) == 0)
    {
        pthread_detach(tid);
    }
    else
    {
        s_probe_busy = false;
        free(copy);
    }
}

/* 一行应答：位置和总时长都在这儿收 */
static void out_parse_line(const char *line)
{
    const char *p = strstr(line, "ANS_TIME_POSITION=");

    if (p != NULL)
        pos_store(atof(p + 18));

    p = strstr(line, "ANS_LENGTH=");

    if (p != NULL)
        dur_store(atof(p + 11));

    p = strstr(line, "ID_LENGTH=");

    if (p != NULL)
        dur_store(atof(p + 10));
}

static void *mplayer_out_thread(void *arg)
{
    int     fd = (int)(intptr_t)arg;
    char    buf[512];
    char    line[512];
    int     ln = 0;
    size_t  i;
    ssize_t r;

    while (s_out_run)
    {
        struct pollfd pfd;
        int pr;

        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        /* 200ms 一次轮询，既能及时收应答，又能及时看到退出标志 */
        pr = poll(&pfd, 1, 200);

        if (pr <= 0)
            continue;

        r = read(fd, buf, sizeof(buf));

        if (r <= 0)
            break;      /* 子进程走了，管道那头关了 */

        for (i = 0; i < (size_t)r; i++)
        {
            char c = buf[i];

            if (c == '\n')
            {
                line[ln] = '\0';
                ln = 0;
                out_parse_line(line);
            }
            else if (ln < (int)sizeof(line) - 1)
            {
                line[ln++] = c;
            }
        }
    }

    if (fd >= 0)
        close(fd);

    if (s_out_fd == fd)
        s_out_fd = -1;

    s_out_thread = false;

    return NULL;
}

/*
 * 停读线程：把 s_out_run 置 false，等线程自己退出。
 *
 * 读线程的 poll 带 200ms 超时，每轮都会回来看一次 s_out_run，
 * 所以标志一置，最迟 200ms 线程就会自己走掉，这里等 300ms 留足余量。
 *
 * 注意别想着用 shutdown() 去"叫醒" poll —— 这个 fd 是 pipe() 造出来的
 * 管道读端，不是 socket，shutdown 会返回 ENOTSOCK 且什么也不做。
 *
 * fd 由线程自己 close：主线程要是抢先 close 了，新管道可能拿到同一个
 * fd 号，旧线程就会读到新播放器的输出。
 */
static void out_thread_stop(void)
{
    int i;

    if (!s_out_thread)
    {
        if (s_out_fd >= 0)
        {
            close(s_out_fd);
            s_out_fd = -1;
        }

        return;
    }

    s_out_run = false;

    for (i = 0; i < 300 && s_out_thread; i++)
        usleep(1000);
}

/* ==================== 歌词 ==================== */

/*
 * 解析一个 [mm:ss.xx] 时间标签，成功返回 true 并把指针推到 ']' 之后。
 * 分号写法 [mm:ss:xx] 也认，有些老 LRC 是这么存的。
 */
static bool lrc_tag(char **pp, int *ms)
{
    const char *p = *pp;
    int mm = 0;
    int ss = 0;
    int frac = 0;
    int fl = 0;

    if (*p != '[')
        return false;

    p++;

    if (!isdigit((unsigned char)*p))
        return false;

    while (isdigit((unsigned char)*p))
    {
        mm = mm * 10 + (*p - '0');
        p++;
    }

    if (*p != ':')
        return false;

    p++;

    while (isdigit((unsigned char)*p))
    {
        ss = ss * 10 + (*p - '0');
        p++;
    }

    if (*p == '.' || *p == ':')
    {
        p++;

        while (isdigit((unsigned char)*p) && fl < 3)
        {
            frac = frac * 10 + (*p - '0');
            p++;
            fl++;
        }

        /* ".5" 是十分之五秒，".12" 是百分之十二秒，统一补到毫秒 */
        while (fl < 3)
        {
            frac *= 10;
            fl++;
        }
    }

    if (*p != ']')
        return false;

    p++;

    *ms = ((mm * 60) + ss) * 1000 + frac;
    *pp = p;

    return true;
}

static int lrc_cmp(const void *a, const void *b)
{
    const lyr_line_t *x = (const lyr_line_t *)a;
    const lyr_line_t *y = (const lyr_line_t *)b;

    return x->ms - y->ms;
}

static void lyric_apply(bool on);

static void lyric_clear(void)
{
    s_lyr_n = 0;
    s_lyr_cur = -2;
}

/*
 * 读同名 .lrc：把媒体文件扩展名换成 .lrc 再打开。
 * 找不到就保持"无歌词"，界面上还是原来的封面。
 */
static void lyric_load(const char *media)
{
    char  path[MEDIA_PATH_LEN + 8];
    FILE *fp = NULL;
    char  line[512];
    int   n = 0;
    int   base;

    lyric_clear();

    {
        const char *dot = strrchr(media, '.');

        base = (dot != NULL) ? (int)(dot - media) : (int)strlen(media);
    }

    if (base <= 0 || base >= MEDIA_PATH_LEN)
        return;

    snprintf(path, sizeof(path), "%.*s.lrc", base, media);
    fp = fopen(path, "r");

    if (fp == NULL)
    {
        snprintf(path, sizeof(path), "%.*s.LRC", base, media);
        fp = fopen(path, "r");
    }

    if (fp == NULL)
        return;

    while (n < LYR_MAX && fgets(line, sizeof(line), fp) != NULL)
    {
        char *p = line;
        int   stamp[16];
        int   ns = 0;
        char  text[LYR_TEXT_LEN];
        char *q;
        char *e;
        int   k;

        /* 有些文件带 BOM，第一个字符会被吃掉，时间标签就认不出来了 */
        if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB &&
            (unsigned char)p[2] == 0xBF)
            p += 3;

        while (ns < 16 && lrc_tag(&p, &stamp[ns]))
            ns++;

        if (ns == 0)
            continue;   /* [ti:] [ar:] [by:] 这些元信息直接跳过 */

        q = p;

        while (*q == ' ' || *q == '\t')
            q++;

        e = q + strlen(q);

        while (e > q && (e[-1] == '\n' || e[-1] == '\r' ||
                         e[-1] == ' '  || e[-1] == '\t'))
            e--;

        *e = '\0';

        if (*q == '\0')
            continue;   /* 空行 = 间奏，不显示 */

        snprintf(text, sizeof(text), "%s", q);

        /*
         * 一行挂多个时间戳（副歌重复出现），每个都要单独存一条，
         * 不然副歌只在第一次出现的地方显示。
         */
        for (k = 0; k < ns && n < LYR_MAX; k++)
        {
            s_lyr[n].ms = stamp[k];
            snprintf(s_lyr[n].text, LYR_TEXT_LEN, "%s", text);
            n++;
        }
    }

    fclose(fp);

    if (n <= 0)
        return;

    qsort(s_lyr, (size_t)n, sizeof(lyr_line_t), lrc_cmp);
    s_lyr_n = n;

    printf("[media] 加载歌词 %s，共 %d 句\n", path, n);
}

/* 有歌词：藏起封面图标，把三行歌词露出来；没歌词：恢复封面 */
static void lyric_apply(bool on)
{
    if (g_lyr_cur == NULL)
        return;

    if (on)
    {
        lv_obj_add_flag(g_cover_icon, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_cover_meta, LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(g_cover_name, LV_ALIGN_TOP_MID, 0, 6);

        lv_obj_clear_flag(g_lyr_prev, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(g_lyr_cur, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(g_lyr_next, LV_OBJ_FLAG_HIDDEN);
    }
    else
    {
        lv_obj_clear_flag(g_cover_icon, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(g_cover_meta, LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(g_cover_name, LV_ALIGN_CENTER, 0, 16);

        lv_obj_add_flag(g_lyr_prev, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_lyr_cur, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_lyr_next, LV_OBJ_FLAG_HIDDEN);
    }
}

static void lyric_show(int idx)
{
    char prev[LYR_TEXT_LEN] = "";
    char next[LYR_TEXT_LEN] = "";

    s_lyr_cur = idx;

    if (idx >= 0 && idx < s_lyr_n)
    {
        if (idx > 0)
            snprintf(prev, sizeof(prev), "%s", s_lyr[idx - 1].text);

        if (idx + 1 < s_lyr_n)
            snprintf(next, sizeof(next), "%s", s_lyr[idx + 1].text);

        label_set_if(g_lyr_cur, s_lyr[idx].text);
    }
    else
    {
        label_set_if(g_lyr_cur, "♪");
    }

    label_set_if(g_lyr_prev, prev);
    label_set_if(g_lyr_next, next);
}

/* 每轮 UI 同步调一次：按当前播放位置算该显示第几句 */
static void lyric_tick(void)
{
    double pos;
    int    i;
    int    idx = -1;

    if (s_lyr_n <= 0)
        return;

    if (s_pid <= 0)
    {
        if (s_lyr_cur != -2)
            lyric_show(-1);

        return;
    }

    pthread_mutex_lock(&s_pos_mtx);

    /*
     * 优先用 mplayer 应答的位置；它要是压根不回答（-really-quiet 下
     * 有些版本会把 ANS_ 也吞掉），就退回秒表估算 —— 歌词宁可差半秒，
     * 也不能整首歌停在第一句。
     */
    pos = (s_pos_ok ? s_pos_sec : s_clk_sec) * 1000.0;
    pthread_mutex_unlock(&s_pos_mtx);

    for (i = 0; i < s_lyr_n; i++)
    {
        if ((double)s_lyr[i].ms <= pos)
            idx = i;
        else
            break;
    }

    if (idx != s_lyr_cur)
        lyric_show(idx);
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

    out_thread_stop();

    child_push_dying(s_pid, s_video_live);

    s_pid = -1;
    s_paused = false;
    s_playing = -1;
    s_stop_req = false;

    pthread_mutex_lock(&s_pos_mtx);
    s_dur_sec = 0.0;
    s_dur_ok  = false;
    pthread_mutex_unlock(&s_pos_mtx);

    lyric_clear();
    lyric_apply(false);

    /* 视频的进度条和触摸监听一起收掉，别把 mmap 和 input 设备攥着 */
    fbv_close();
    touch_end();

    /* 视频进程还占着屏幕，s_video_live 保持到它真正退出（见 child_reap_dying） */
    printf("[media] 停止播放\n");
}

static void player_start(int idx)
{
    media_file_t *f;
    int   pfd[2];      /* stdin：发 slave 命令 */
    int   ofd[2];      /* stdout：收 ANS_TIME_POSITION 应答 */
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

    if (pipe(ofd) != 0)
    {
        close(pfd[0]);
        close(pfd[1]);
        printf("[media] 管道创建失败: %s\n", strerror(errno));
        snprintf(s_hint, sizeof(s_hint), "管道创建失败");
        return;
    }

    pid = fork();

    if (pid < 0)
    {
        close(pfd[0]);
        close(pfd[1]);
        close(ofd[0]);
        close(ofd[1]);
        printf("[media] fork 失败: %s\n", strerror(errno));
        snprintf(s_hint, sizeof(s_hint), "fork 失败");
        return;
    }

    if (pid == 0)
    {
        /*
         * 子进程：
         *   stdin 接管道（slave 模式从这里收 pause/quit/get_time_pos 命令）
         *   stdout 接另一根管道（ANS_ 应答要读出来对歌词，不能丢 /dev/null）
         *   stderr 默认丢 /dev/null，可用 MEDIA_MPLAYER_LOG 改成写文件
         * 参数表在 fork 之后填，栈上是本进程的副本，execv 之前都有效。
         */
        const char *argv[24];
        char vol[16];
        int  n = 0;

        dup2(pfd[0], 0);
        dup2(ofd[1], 1);

        /*
         * stderr 默认丢 /dev/null，不然 mplayer 的告警会把串口刷满。
         * 但放不出声/黑屏时，唯一的线索就在它上面，所以留个开关：
         *   MEDIA_MPLAYER_LOG=/tmp/mplayer.log ./demo ...
         * 设了就写文件，跑完 cat 一下就能看到"打不开 fb0""不支持的编码"这类真话。
         */
        {
            const char *log = getenv("MEDIA_MPLAYER_LOG");
            int err_fd = -1;

            if (log != NULL && log[0] != '\0')
                err_fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);

            if (err_fd < 0)
                err_fd = open("/dev/null", O_WRONLY);

            if (err_fd >= 0)
            {
                dup2(err_fd, 2);
                close(err_fd);
            }
        }

        close(pfd[0]);
        close(pfd[1]);
        close(ofd[0]);
        close(ofd[1]);

        argv[n++] = player_bin();
        argv[n++] = "-slave";
        argv[n++] = "-really-quiet";
        argv[n++] = "-nojoystick";
        argv[n++] = "-nolirc";
        /* 顺手把文件头信息打到 stdout：ID_LENGTH 就是总时长，时长标签要用 */
        argv[n++] = "-identify";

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

            /* 全屏时 mplayer 独占 /dev/fb0、LVGL 不刷新 —— 进度条得自己写显存（见 vbar_*） */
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
    close(ofd[1]);

    s_in_fd    = pfd[1];
    s_out_fd   = ofd[0];
    s_out_run  = true;

    pthread_mutex_lock(&s_pos_mtx);
    s_pos_sec = 0.0;
    s_pos_ok  = false;
    s_clk_sec = 0.0;
    s_dur_sec = 0.0;
    s_dur_ok  = false;
    pthread_mutex_unlock(&s_pos_mtx);

    s_len_try   = 0;

    s_out_thread = true;

    if (pthread_create(&s_out_tid, NULL, mplayer_out_thread,
                       (void *)(intptr_t)ofd[0]) == 0)
    {
        pthread_detach(s_out_tid);
    }
    else
    {
        printf("[media] 读应答线程创建失败，歌词不会跟拍\n");
        s_out_thread = false;
        close(ofd[0]);
        s_out_fd = -1;
    }

    s_pid      = pid;
    s_paused   = false;
    s_stop_req = false;
    s_exec_fail = false;
    s_playing  = idx;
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

        /*
         * 顺手把 /dev/fb0 映射进来，用来在视频上叠进度条。
         * 映射失败不影响播放，只是没进度条。
         * 这里故意不弹进度条：视频正在放的时候弹出来，mplayer 每一帧都会
         * 把它刷掉，看着就是"进度条和视频打架"。等用户点一下画面（那一
         * 下会顺手暂停），画面定格了再把进度条画上去。
         */
        s_vbar_paused = false;
        s_vbar_seeked = false;

        fbv_open();
    }

    /* 同名 .lrc 存在就切到歌词显示，没有就还是封面 */
    lyric_load(f->path);
    lyric_apply(s_lyr_n > 0);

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

/* 把播放器摆到指定的播放/暂停状态；已经就是这个状态就一个字节都不发 */
static bool player_set_paused(bool want)
{
    if (s_pid <= 0 || s_in_fd < 0)
        return false;

    if (s_paused == want)
        return true;

    if (write(s_in_fd, "pause\n", 6) < 0)
        return false;

    s_paused = want;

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

        /* 视频自己放完了，进度条的 mmap 和触摸设备也一起放掉 */
        fbv_close();
        touch_end();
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

/* ==================== 视频进度条：直写帧缓冲 ==================== */
/*
 * 同学给的思路：进度条动画浮在全屏视频上，底下铺一条深色控制带，手指按
 * 在带上就是拖进度。因为视频期间 LVGL 不刷新，这里只能绕过 LVGL 直接
 * 往显存里写像素 —— mplayer 的 fbdev2 和我们映射的是同一块 /dev/fb0。
 *
 * 淡色/半透明在裸写显存里做不出来（没有 alpha 混合），所以用"深色底带
 * + 低亮度轨道 + 暖色进度"来接近车机那种不刺眼的效果。
 */

static uint16_t fbv_rgb565(uint32_t c)
{
    return (uint16_t)((((c >> 19) & 0x1F) << 11) |
                      (((c >> 10) & 0x3F) << 5)  |
                      ((c >>  3) & 0x1F));
}

static bool fbv_open(void)
{
    struct fb_fix_screeninfo finfo;
    struct fb_var_screeninfo vinfo;

    if (s_fbv_mem != NULL)
        return true;

    s_fbv_fd = open("/dev/fb0", O_RDWR);

    if (s_fbv_fd < 0)
    {
        printf("[media] 打不开 /dev/fb0，视频进度条不显示\n");
        return false;
    }

    if (ioctl(s_fbv_fd, FBIOGET_FSCREENINFO, &finfo) < 0 ||
        ioctl(s_fbv_fd, FBIOGET_VSCREENINFO, &vinfo) < 0)
    {
        printf("[media] 读屏参失败，视频进度条不显示\n");
        close(s_fbv_fd);
        s_fbv_fd = -1;
        return false;
    }

    s_fbv_w    = (int)vinfo.xres;
    s_fbv_h    = (int)vinfo.yres;
    s_fbv_bpp  = (int)vinfo.bits_per_pixel;
    s_fbv_line = (size_t)finfo.line_length;
    s_fbv_size = (size_t)finfo.smem_len;

    if (s_fbv_bpp != 16 && s_fbv_bpp != 24 && s_fbv_bpp != 32)
    {
        printf("[media] 屏是 %dbpp，进度条只认 16/24/32\n", s_fbv_bpp);
        close(s_fbv_fd);
        s_fbv_fd = -1;
        return false;
    }

    s_fbv_mem = (uint8_t *)mmap(NULL, s_fbv_size, PROT_READ | PROT_WRITE,
                                MAP_SHARED, s_fbv_fd, 0);

    if (s_fbv_mem == MAP_FAILED)
    {
        s_fbv_mem = NULL;
        close(s_fbv_fd);
        s_fbv_fd = -1;
        printf("[media] mmap /dev/fb0 失败，视频进度条不显示\n");
        return false;
    }

    printf("[media] 视频进度条接管帧缓冲 %dx%d %dbpp\n",
           s_fbv_w, s_fbv_h, s_fbv_bpp);

    return true;
}

static void fbv_close(void)
{
    s_vbar_on     = false;
    s_vbar_drag   = false;
    s_vbar_hold   = false;
    s_vbar_saved  = false;
    s_vbar_paused = false;
    s_vbar_seeked = false;
    s_vbar_pend_ratio = 0.0;
    s_vbar_ready_at = 0;

    if (s_vbar_bak != NULL)
    {
        free(s_vbar_bak);
        s_vbar_bak = NULL;
    }

    if (s_fbv_mem != NULL)
    {
        munmap(s_fbv_mem, s_fbv_size);
        s_fbv_mem = NULL;
    }

    if (s_fbv_fd >= 0)
    {
        close(s_fbv_fd);
        s_fbv_fd = -1;
    }
}

/* 画一个实心矩形。32bpp 走逐行循环，别一个像素一个像素 memcpy */
static void fbv_rect(int x, int y, int w, int h, uint32_t c)
{
    int j;

    if (s_fbv_mem == NULL || w <= 0 || h <= 0)
        return;

    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > s_fbv_w) w = s_fbv_w - x;
    if (y + h > s_fbv_h) h = s_fbv_h - y;

    if (w <= 0 || h <= 0)
        return;

    if (s_fbv_bpp == 32)
    {
        uint32_t *base   = (uint32_t *)s_fbv_mem;
        size_t    stride = s_fbv_line / sizeof(uint32_t);

        for (j = 0; j < h; j++)
        {
            uint32_t *row = base + (size_t)(y + j) * stride + (size_t)x;
            int       i;

            for (i = 0; i < w; i++)
                row[i] = c;
        }
    }
    else if (s_fbv_bpp == 16)
    {
        uint16_t *base   = (uint16_t *)s_fbv_mem;
        uint16_t  v      = fbv_rgb565(c);
        size_t    stride = s_fbv_line / sizeof(uint16_t);

        for (j = 0; j < h; j++)
        {
            uint16_t *row = base + (size_t)(y + j) * stride + (size_t)x;
            int       i;

            for (i = 0; i < w; i++)
                row[i] = v;
        }
    }
    else
    {
        for (j = 0; j < h; j++)
        {
            uint8_t *row = s_fbv_mem + (size_t)(y + j) * s_fbv_line +
                           (size_t)x * 3;
            int      i;

            for (i = 0; i < w; i++)
            {
                row[i * 3 + 0] = (uint8_t)(c & 0xFF);
                row[i * 3 + 1] = (uint8_t)((c >> 8) & 0xFF);
                row[i * 3 + 2] = (uint8_t)((c >> 16) & 0xFF);
            }
        }
    }
}

/* 滑块那个小圆点 */
static void fbv_disc(int cx, int cy, int r, uint32_t c)
{
    int x, y;

    for (y = -r; y <= r; y++)
        for (x = -r; x <= r; x++)
            if (x * x + y * y <= r * r)
                fbv_rect(cx + x, cy + y, 1, 1, c);
}

/* 显存里没有字体，退出键那个 ✕ 只能用像素堆出来：两条 45° 的短线 */
static void fbv_x(int cx, int cy, int r, uint32_t c)
{
    int i;

    for (i = -r; i <= r; i++)
    {
        fbv_rect(cx + i, cy + i, 2, 2, c);
        fbv_rect(cx + i, cy - i, 2, 2, c);
    }
}

/* 底带会被进度条盖住，先整条存下来，收起来时按需还原 */
static bool vbar_backup(void)
{
    size_t row = (size_t)s_fbv_w * (size_t)(s_fbv_bpp / 8);
    int    y0  = s_fbv_h - VBAR_BAND_H;
    int    j;

    if (s_fbv_mem == NULL || s_vbar_saved)
        return true;

    if (s_vbar_bak == NULL)
    {
        s_vbar_bak = (uint8_t *)malloc(row * (size_t)VBAR_BAND_H);

        if (s_vbar_bak == NULL)
            return false;
    }

    for (j = 0; j < VBAR_BAND_H; j++)
        memcpy(s_vbar_bak + (size_t)j * row,
               s_fbv_mem + (size_t)(y0 + j) * s_fbv_line,
               row);

    s_vbar_saved = true;

    return true;
}

static void vbar_restore(void)
{
    size_t row = (size_t)s_fbv_w * (size_t)(s_fbv_bpp / 8);
    int    y0  = s_fbv_h - VBAR_BAND_H;
    int    j;

    if (!s_vbar_saved || s_vbar_bak == NULL || s_fbv_mem == NULL)
        return;

    for (j = 0; j < VBAR_BAND_H; j++)
        memcpy(s_fbv_mem + (size_t)(y0 + j) * s_fbv_line,
               s_vbar_bak + (size_t)j * row,
               row);

    s_vbar_saved = false;
}

/* 屏幕横坐标 -> 进度比例 */
static double vbar_ratio_at(int x)
{
    int    tw = s_fbv_w - VBAR_PAD_X * 2;
    double r;

    if (tw <= 0)
        return 0.0;

    r = (double)(x - VBAR_PAD_X) / (double)tw;

    if (r < 0.0) r = 0.0;
    if (r > 1.0) r = 1.0;

    return r;
}

static void vbar_draw(void)
{
    int    y0 = s_fbv_h - VBAR_BAND_H;
    int    tw = s_fbv_w - VBAR_PAD_X * 2;
    int    ty = y0 + VBAR_BAND_H - 20;   /* 轨道竖向位置 */
    int    fw;
    double ratio = 0.0;

    if (s_fbv_mem == NULL || !s_vbar_on || tw <= 0)
        return;

    /* 还没到落笔时刻：mplayer 正在吐最后几帧，这时候画上去只会被盖掉 */
    if ((int32_t)(lv_tick_get() - s_vbar_ready_at) < 0)
        return;

    /* 底带：跟主页同一套米白配色，不刺眼 */
    fbv_rect(0, y0, s_fbv_w, VBAR_BAND_H, 0xF4F2EF);

    /* 轨道 */
    fbv_rect(VBAR_PAD_X, ty, tw, VBAR_TRACK_H, 0xE3DED8);

    if (s_vbar_drag || s_vbar_hold)
    {
        ratio = s_vbar_drag_ratio;   /* 拖着的时候跟着手指，抬手后停在目标位置 */
    }
    else
    {
        double pos, dur;

        pos_get(&pos, &dur);

        if (dur > 0.0)
            ratio = pos / dur;
    }

    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;

    fw = (int)((double)tw * ratio);

    if (fw > 0)
        fbv_rect(VBAR_PAD_X, ty, fw, VBAR_TRACK_H, 0xC08A3E);

    /* 圆点：外圈琥珀、内芯白，压在米白底带和琥珀填充上都看得见 */
    fbv_disc(VBAR_PAD_X + fw, ty + VBAR_TRACK_H / 2, 9, 0xC08A3E);
    fbv_disc(VBAR_PAD_X + fw, ty + VBAR_TRACK_H / 2, 6, 0xFFFFFF);

    /*
     * 右侧单独留一格 ✕ 当退出键。
     * 全屏视频没有别的出口，第二下点画面已经改成"收起进度条继续放"了，
     * 想退出只能点这个明确位置，不容易误触。
     */
    fbv_x(s_fbv_w - VBAR_CLOSE_W / 2, ty + VBAR_TRACK_H / 2, 9, 0x8A8580);
}

static void vbar_show(void)
{
    if (s_fbv_mem == NULL || s_pid <= 0)
        return;

    if (!s_vbar_on)
    {
        /*
         * 关键一步：先把画面按停，再把进度条画上去。
         * 视频在放的时候 mplayer 每帧都把整块 /dev/fb0 刷一遍，我们写进去的
         * 像素活不过一帧 —— 这就是"进度条和视频打架"的根。暂停之后 mplayer
         * 不再刷屏，进度条才能稳稳浮在画面上。
         */
        s_vbar_paused = !s_paused;

        if (s_vbar_paused)
            player_set_paused(true);

        /*
         * 刚把 pause 发出去，mplayer 手里还压着一两帧没吐完，这会儿落笔
         * 立刻会被它盖掉，看着就是"刚弹出来闪一下"。等它彻底停了再画，
         * 只差一百多毫秒，手感上就是"视频定格 → 进度条浮上来"。
         */
        s_vbar_ready_at = lv_tick_get() +
                          (s_vbar_paused ? VBAR_SETTLE_MS : 0);

        vbar_backup();

        s_vbar_seeked = false;
        s_vbar_on     = true;
    }

    s_vbar_hide_at   = lv_tick_get() + VBAR_IDLE_MS;
    s_vbar_next_draw = s_vbar_ready_at;

    vbar_draw();
}

/*
 * 收起来。如果这次是进度条把视频按停的，就顺手恢复播放 ——
 * mplayer 一开画就把底带刷干净了，不用我们自己还原像素。
 */
static void vbar_hide(void)
{
    bool   pend  = s_vbar_hold;
    double ratio = s_vbar_pend_ratio;

    if (!s_vbar_on)
        return;

    s_vbar_on         = false;
    s_vbar_drag       = false;
    s_vbar_hold       = false;
    s_vbar_pend_ratio = 0.0;

    if (pend)
    {
        /*
         * 拖完攒下的那一跳在这儿执行，顺序是"先恢复播放、再 seek"。
         * 暂停状态下 seek，有的 mplayer 会自己把 pause 摘掉开始放，我们这边
         * 还记着"暂停"，退场时再补一发 toggle 反而把它按死了 —— 表现就是
         * "进度条消失，视频也停了"。先 resume 再 seek，播放状态全程确定。
         */
        if (s_vbar_paused && s_pid > 0)
        {
            s_vbar_paused = false;
            player_set_paused(false);
        }

        if (player_seek_ratio(ratio))
            s_vbar_seeked = true;

        /* 跳完 mplayer 会把新的一帧画上去，底带自然被刷干净，备份作废 */
        s_vbar_saved  = false;
        s_vbar_seeked = false;

        return;
    }

    if (s_vbar_paused && s_pid > 0)
    {
        s_vbar_paused = false;
        player_set_paused(false);
    }
    else if (s_pid > 0 && s_paused)
    {
        /*
         * 用户本来就是暂停着看的：mplayer 不会再整帧重绘。
         * 刚 seek 过的话它已经把新的一帧画上去了，底带是干净的，什么都不用做；
         * 没 seek 过就得把备份的像素贴回去。
         */
        if (s_vbar_seeked)
            s_vbar_saved = false;
        else
            vbar_restore();
    }
    else
    {
        s_vbar_saved = false;   /* 马上要恢复播放，下一帧 mplayer 自己会刷掉 */
    }

    s_vbar_seeked = false;
}

/* 跳到整段的 ratio 处。seek 之后本地位置立刻改过去，歌词才不会慢半拍 */
static bool player_seek_ratio(double ratio)
{
    char   cmd[64];
    double pos, dur, target;

    if (s_pid <= 0 || s_in_fd < 0)
        return false;

    pos_get(&pos, &dur);

    if (dur <= 0.0)
        return false;

    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;

    target = ratio * dur;

    snprintf(cmd, sizeof(cmd), "seek %.2f 2\n", target);

    if (write(s_in_fd, cmd, strlen(cmd)) < 0)
        return false;

    pthread_mutex_lock(&s_pos_mtx);
    s_pos_sec = target;
    s_pos_ok  = true;
    s_clk_sec = target;
    pthread_mutex_unlock(&s_pos_mtx);

    printf("[media] 跳转到 %.1f 秒\n", target);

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

/* 读出触摸屏原始量程，后面要把原始坐标换算成屏幕像素 */
static void touch_read_abs(int fd)
{
    struct input_absinfo ai;

    s_abs_x_min = s_abs_x_max = 0;
    s_abs_y_min = s_abs_y_max = 0;

    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ai) == 0)
    {
        s_abs_x_min = ai.minimum;
        s_abs_x_max = ai.maximum;
    }

    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ai) == 0)
    {
        s_abs_y_min = ai.minimum;
        s_abs_y_max = ai.maximum;
    }

    if (s_abs_x_max <= s_abs_x_min &&
        ioctl(fd, EVIOCGABS(ABS_X), &ai) == 0)
    {
        s_abs_x_min = ai.minimum;
        s_abs_x_max = ai.maximum;
    }

    if (s_abs_y_max <= s_abs_y_min &&
        ioctl(fd, EVIOCGABS(ABS_Y), &ai) == 0)
    {
        s_abs_y_min = ai.minimum;
        s_abs_y_max = ai.maximum;
    }
}

static int touch_map_x(int raw)
{
    if (s_fbv_w <= 0)
        return raw;

    if (s_abs_x_max > s_abs_x_min)
        return (int)((long)(raw - s_abs_x_min) * (s_fbv_w - 1) /
                     (s_abs_x_max - s_abs_x_min));

    return raw;
}

static int touch_map_y(int raw)
{
    if (s_fbv_h <= 0)
        return raw;

    if (s_abs_y_max > s_abs_y_min)
        return (int)((long)(raw - s_abs_y_min) * (s_fbv_h - 1) /
                     (s_abs_y_max - s_abs_y_min));

    return raw;
}

static void touch_begin(void)
{
    s_touch_fd = touch_open_dev();

    if (s_touch_fd < 0)
        return;

    touch_read_abs(s_touch_fd);
    touch_drain();

    s_touch_x      = -1;
    s_touch_y      = -1;
    s_touch_down   = false;
    s_vbar_exit    = false;
}

static void touch_end(void)
{
    if (s_touch_fd >= 0)
    {
        close(s_touch_fd);
        s_touch_fd = -1;
    }

    s_touch_down = false;
    s_touch_pending = false;
    s_vbar_drag  = false;
    s_vbar_hold  = false;
    s_vbar_pend_ratio = 0.0;
}

/* 按下之后要等坐标到手才知道按在哪儿：有的触摸屏先报 BTN_TOUCH 再报坐标 */
static void vbar_touch_decide(void)
{
    int y0 = s_fbv_h - VBAR_BAND_H;

    if (!s_touch_pending)
        return;

    if (s_touch_x < 0 || s_touch_y < 0)
        return;

    s_touch_pending = false;

    if (s_touch_y >= y0 && s_touch_y <= s_fbv_h)
    {
        /* 底带最右边那一格是 ✕ 退出键，别当拖动 */
        if (s_vbar_on && s_touch_x >= s_fbv_w - VBAR_CLOSE_W)
        {
            s_vbar_exit = true;
            return;
        }

        s_vbar_drag       = true;
        s_vbar_drag_ratio = vbar_ratio_at(s_touch_x);
        vbar_show();
    }
    else if (!s_vbar_on)
    {
        vbar_show();     /* 第一下：暂停 + 叫出进度条，画面定格了就不打架 */
    }
    else
    {
        vbar_hide();     /* 第二下：收起进度条，继续播放 */
    }
}

/* 按下：落在底带上 = 拖进度；落在画面上 = 暂停并显示进度条 / 再点收起继续 */
static void vbar_touch_down(void)
{
    if (s_touch_down)
        return;

    s_touch_down    = true;
    s_touch_pending = true;

    vbar_touch_decide();      /* 坐标已经先到的驱动，这一下就直接判定 */
}

/* 抬手：拖过的位置先停在那儿给人看，过一会儿再收条并跳过去 */
static void vbar_touch_up(void)
{
    if (!s_touch_down)
        return;

    s_touch_down    = false;
    s_touch_pending = false;

    if (s_vbar_drag)
    {
        s_vbar_drag = false;

        /*
         * 手一抬就收条太快了，眼睛还没跟上就没了。这里先不跳也不收：
         * 进度条停在目标位置上待 VBAR_LINGER_MS，画面还定格着（暂停没解除），
         * 所以这段时间不会跟 mplayer 抢显存。真正的 seek 挪到退场时执行，
         * 顺序也就能保持"先 resume 再 seek"那个确定状态。
         */
        s_vbar_hold       = true;
        s_vbar_pend_ratio = s_vbar_drag_ratio;
        s_vbar_hide_at    = lv_tick_get() + VBAR_LINGER_MS;
        s_vbar_next_draw  = lv_tick_get() + VBAR_REDRAW_MS;

        vbar_draw();
    }

    /* 抬手之后把坐标作废，免得下一根手指按下来时拿着上一次的位置误判 */
    s_touch_x = -1;
    s_touch_y = -1;
}

/*
 * 视频在放的时候轮询触摸：
 *   底带 -> 拖进度；画面 -> 第一下叫出进度条，第二下退出。
 * 原来"点一下就退"改成两下，是为了给进度条留个入口 —— 不然一碰就退，
 * 根本没机会拖。
 */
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
        if (ev.type == EV_ABS)
        {
            if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X)
                s_touch_x = touch_map_x(ev.value);
            else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y)
                s_touch_y = touch_map_y(ev.value);
            else if (ev.code == ABS_MT_TRACKING_ID)
            {
                if (ev.value >= 0)
                    vbar_touch_down();
                else
                    vbar_touch_up();
            }

            /* 坐标到了就把刚才那次按下补判定一下 */
            vbar_touch_decide();
        }
        else if (ev.type == EV_KEY && ev.code == BTN_TOUCH)
        {
            if (ev.value == 1)
                vbar_touch_down();
            else if (ev.value == 0)
                vbar_touch_up();
        }
    }

    if (s_vbar_exit)
    {
        s_vbar_exit = false;

        printf("[media] 点屏退出视频\n");

        player_stop();
        touch_end();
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

    bmp_free();

    if (g_img_scrim != NULL)
        lv_obj_add_flag(g_img_scrim, LV_OBJ_FLAG_HIDDEN);
}

static void bmp_free(void)
{
    if (g_bmp_buf != NULL)
    {
        free(g_bmp_buf);
        g_bmp_buf = NULL;
    }

    g_bmp_dsc.data = NULL;
    g_bmp_dsc.data_size = 0;
}

/*
 * 把 bmp 整幅读进内存，转成 LVGL 的 32 位真彩（内存里是 B,G,R,A 字节序）。
 * 只接受 24 / 32 位、不压缩的 bmp —— 也就是画图工具导出的标准格式。
 * 返回 false 时 g_bmp_buf 一定是空的，调用方可以安全地走错误提示。
 */
static bool bmp_load(const char *path, int *out_w, int *out_h)
{
    FILE    *fp;
    uint8_t  hdr[54];
    uint32_t off;
    int32_t  w;
    int32_t  h;
    uint16_t bpp;
    uint32_t comp;
    int      top_down;
    int      step;
    int      row_size;
    int      x;
    int      y;
    uint8_t *row;
    uint32_t *dst;

    bmp_free();

    fp = fopen(path, "rb");
    if (fp == NULL)
        return false;

    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || hdr[0] != 'B' || hdr[1] != 'M')
    {
        fclose(fp);
        return false;
    }

    memcpy(&off,  hdr + 10, 4);
    memcpy(&w,    hdr + 18, 4);
    memcpy(&h,    hdr + 22, 4);
    memcpy(&bpp,  hdr + 28, 2);
    memcpy(&comp, hdr + 30, 4);

    /* 高度为负表示自上而下存储 */
    top_down = (h < 0);
    if (h < 0)
        h = -h;

    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || comp != 0 || (bpp != 24 && bpp != 32))
    {
        fclose(fp);
        return false;
    }

    step     = bpp / 8;
    row_size = ((bpp * w + 31) / 32) * 4;    /* 每行按 4 字节对齐 */

    g_bmp_buf = (uint8_t *)malloc((size_t)w * h * 4);
    row       = (uint8_t *)malloc((size_t)row_size);

    if (g_bmp_buf == NULL || row == NULL)
    {
        free(row);
        bmp_free();
        fclose(fp);
        return false;
    }

    if (fseek(fp, (long)off, SEEK_SET) != 0)
    {
        free(row);
        bmp_free();
        fclose(fp);
        return false;
    }

    for (y = 0; y < h; y++)
    {
        int src_row = top_down ? y : (h - 1 - y);   /* bmp 默认自下而上 */

        dst = (uint32_t *)g_bmp_buf + (size_t)src_row * w;

        if (fread(row, 1, (size_t)row_size, fp) != (size_t)row_size)
            break;

        for (x = 0; x < w; x++)
        {
            uint8_t b = row[x * step];
            uint8_t g = row[x * step + 1];
            uint8_t r = row[x * step + 2];
            uint8_t a = (step == 4) ? row[x * step + 3] : 0xFF;

            /* lv_color32_t 在内存里就是 B,G,R,A 四个字节 */
            dst[x] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        }
    }

    free(row);
    fclose(fp);

    g_bmp_dsc.header.always_zero = 0;
    g_bmp_dsc.header.cf          = LV_IMG_CF_TRUE_COLOR;
    g_bmp_dsc.header.w           = (uint16_t)w;
    g_bmp_dsc.header.h           = (uint16_t)h;
    g_bmp_dsc.data_size          = (uint32_t)w * (uint32_t)h * 4U;
    g_bmp_dsc.data               = g_bmp_buf;

    *out_w = w;
    *out_h = h;

    return true;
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

    /*
     * bmp 单独处理：自己读进内存给整图数据。
     * 走 lv_bmp 解码器的话是逐行的，一设 zoom 就全透明（见 bmp_load 上方注释）。
     */
    if (strstr(path, ".bmp") != NULL || strstr(path, ".BMP") != NULL)
    {
        int       bmp_w = 0;
        int       bmp_h = 0;
        int       avail_w = 864;      /* 1024 - 左右各 80 */
        int       avail_h = 440;      /* 600 - 上下各 80 */
        uint16_t  zoom = LV_IMG_ZOOM_NONE;
        lv_obj_t *img;

        if (!bmp_load(path, &bmp_w, &bmp_h))
        {
            lv_obj_t *tip = cn_label(g_img_scrim,
                                     "这张图解不了\n"
                                     "bmp 只支持 24 / 32 位未压缩格式", lv_color_hex(0xE0A08A));
            lv_obj_set_style_text_align(tip, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_align(tip, LV_ALIGN_CENTER, 0, 0);
            g_img_obj = tip;

            lv_obj_add_flag(g_img_scrim, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_clear_flag(g_img_scrim, LV_OBJ_FLAG_HIDDEN);
            printf("[media] 解码失败: %s\n", path);
            return;
        }

        img = lv_img_create(g_img_scrim);

        lv_img_set_size_mode(img, LV_IMG_SIZE_MODE_REAL);
        lv_img_set_src(img, &g_bmp_dsc);

        if (bmp_w > avail_w)
            zoom = (uint16_t)((avail_w * LV_IMG_ZOOM_NONE) / bmp_w);

        if ((bmp_h * (int)zoom) / LV_IMG_ZOOM_NONE > avail_h)
            zoom = (uint16_t)((avail_h * LV_IMG_ZOOM_NONE) / bmp_h);

        if (zoom < 8)
            zoom = 8;

        lv_img_set_zoom(img, zoom);
        lv_obj_align(img, LV_ALIGN_CENTER, 0, 8);

        g_img_obj = img;
        printf("[media] bmp %dx%d zoom=%u\n", bmp_w, bmp_h, (unsigned)zoom);

        lv_obj_add_flag(g_img_scrim, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(g_img_scrim, LV_OBJ_FLAG_HIDDEN);
        return;
    }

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
        lv_obj_t *l;
        char      empty[160];

        snprintf(empty, sizeof(empty),
                 "还没扫到文件\n"
                 "把 mp3 / mp4 / png / bmp 丢进\n"
                 "%s\n"
                 "再点「重新扫描」",
                 media_fixed_dir());

        l = cn_label(g_list, empty, COLOR_TEXT_DIM);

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

/* ==================== 播放进度条（音乐） ==================== */
/*
 * 位置数据直接吃 pos_get，跟高亮歌词是同一份 —— 所以进度条走到哪儿，
 * 歌词就高亮到哪儿；拖动跳转后本地位置立刻更新，两边一起跳。
 * 比例没变就不动控件，免得每 200ms 白刷一遍屏幕。
 */

static void bar_show(double ratio)
{
    int    w;
    int    fw;
    double d;

    if (g_bar_track == NULL || g_bar_fill == NULL || g_bar_knob == NULL)
        return;

    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;

    d = ratio - s_bar_last;

    if (d < 0.0005 && d > -0.0005)
        return;

    s_bar_last = ratio;

    w  = lv_obj_get_width(g_bar_track);
    fw = (int)((double)w * ratio);

    if (fw < 0) fw = 0;
    if (fw > w) fw = w;

    lv_obj_set_width(g_bar_fill, fw);
    lv_obj_set_pos(g_bar_knob, fw - BAR_KNOB_D / 2, BAR_KNOB_Y);
}

/* 拖动时把时长标签改成"跳到 mm:ss"，抬手后 ui_sync 会自己改回来 */
static void bar_drag_label(double r)
{
    char   t[16];
    char   buf[64];
    double pos, dur;

    if (g_elapsed == NULL)
        return;

    pos_get(&pos, &dur);

    if (dur <= 0.0)
        return;

    fmt_time(r * dur, t, sizeof(t));
    snprintf(buf, sizeof(buf), "拖动中 → %s", t);
    label_set_if(g_elapsed, buf);
}

/*
 * 在封面/歌词区横向拖动 = 拖进度。
 * 按下先记起点和当前位置，往右拖往后跳、往左拖往前跳，拖满整个封面区
 * 大约走完整首歌；抬手才真正发 seek，拖动过程只动界面。
 *
 * 这里用的是"相对位移"而不是"按在哪就跳哪"，免得只是想滑一下歌词
 * 结果一按下去歌就跳走了。
 */
static void lyr_cb(lv_event_t *e)
{
    lv_event_code_t code  = lv_event_get_code(e);
    lv_indev_t     *indev = lv_indev_get_act();
    lv_obj_t       *obj   = lv_event_get_current_target(e);
    lv_point_t      p;
    lv_area_t       a;
    double          pos, dur, r;

    if (obj == NULL || indev == NULL || s_pid <= 0)
        return;

    lv_indev_get_point(indev, &p);
    lv_obj_get_coords(obj, &a);

    if (a.x2 <= a.x1)
        return;

    if (code == LV_EVENT_PRESSED)
    {
        pos_get(&pos, &dur);

        s_lyr_press_x = p.x;
        s_lyr_press_r = (dur > 0.0) ? pos / dur : 0.0;

        s_bar_drag  = true;
        s_bar_ratio = s_lyr_press_r;

        bar_show(s_bar_ratio);
    }
    else if (code == LV_EVENT_PRESSING)
    {
        if (!s_bar_drag)
            return;

        r = s_lyr_press_r + (double)(p.x - s_lyr_press_x) /
                            (double)(a.x2 - a.x1);

        if (r < 0.0) r = 0.0;
        if (r > 1.0) r = 1.0;

        s_bar_ratio = r;

        bar_show(r);
        bar_drag_label(r);
    }
    else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST)
    {
        if (!s_bar_drag)
            return;

        s_bar_drag = false;

        if (code == LV_EVENT_RELEASED && player_seek_ratio(s_bar_ratio))
            printf("[media] 歌词拖动跳转\n");

        s_bar_last = -1.0;      /* 强制重画一次，跳到新位置 */
        bar_show(s_bar_ratio);
    }
}

/* 按下/拖动只动界面，抬手才真的发 seek —— 不然拖动过程中会疯狂跳 */
static void bar_cb(lv_event_t *e)
{
    lv_event_code_t code  = lv_event_get_code(e);
    lv_indev_t     *indev = lv_indev_get_act();
    lv_point_t      p;
    lv_area_t       a;
    double          r;

    if (indev == NULL || g_bar_track == NULL)
        return;

    lv_indev_get_point(indev, &p);
    lv_obj_get_coords(g_bar_track, &a);

    if (a.x2 <= a.x1)
        return;

    r = (double)(p.x - a.x1) / (double)(a.x2 - a.x1);

    if (r < 0.0) r = 0.0;
    if (r > 1.0) r = 1.0;

    if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING)
    {
        s_bar_drag  = true;
        s_bar_ratio = r;

        bar_show(r);
    }
    else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST)
    {
        if (!s_bar_drag)
            return;

        s_bar_drag = false;

        player_seek_ratio(r);

        s_bar_last = -1.0;      /* 强制重画一次，跳到新位置 */
        bar_show(r);
    }
}

/* ==================== 状态同步 ==================== */

static void ui_sync(void)
{
    char   buf[160];
    double pos = 0.0;
    double dur = 0.0;

    if (g_status == NULL)
        return;

    pos_get(&pos, &dur);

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

    /* 已播放 / 总时长 */
    if (s_pid > 0)
    {
        char t1[16];
        char t2[16];

        fmt_time(pos, t1, sizeof(t1));

        if (dur > 0.0)
            fmt_time(dur, t2, sizeof(t2));
        else
            snprintf(t2, sizeof(t2), "--:--");

        snprintf(buf, sizeof(buf), "已播放 %s / %s", t1, t2);
    }
    else
    {
        snprintf(buf, sizeof(buf), "已播放 --:--");
    }

    label_set_if(g_elapsed, buf);

    /* 手指正压着（进度条或歌词）时，把时长标签换成目标时间 */
    if (s_bar_drag)
        bar_drag_label(s_bar_ratio);

    /*
     * 进度条：拖动中听手指的，其余时间跟播放位置走。
     * pos 和 dur 就是上面那份，跟高亮歌词同源，所以永远对得上。
     */
    if (s_bar_drag)
        bar_show(s_bar_ratio);
    else if (s_pid > 0 && dur > 0.0)
        bar_show(pos / dur);
    else if (s_pid <= 0)
        bar_show(0.0);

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

        /* 每 200ms 问一次播放位置：歌词和已播放时间都吃这个应答 */
        {
            const char *q = "get_time_pos\n";

            if (write(s_in_fd, q, strlen(q)) < 0)
            {
                /* 管道没了说明子进程已经退，下一轮 player_reap 会收掉 */
            }
        }

        /*
         * 总时长：开局前 1 秒问 3 次 get_length，mplayer 回 ANS_LENGTH 就有数了。
         * 要是它一直装死不回，约 2.4 秒后另起进程用 -identify 探一次底。
         */
        if (dur <= 0.0 && s_playing >= 0)
        {
            s_len_try++;

            if (s_len_try <= 6 && (s_len_try % 2) == 1)
            {
                const char *q = "get_length\n";

                if (write(s_in_fd, q, strlen(q)) < 0)
                {
                    /* 同上，子进程没了，交给 player_reap */
                }
            }
            else if (s_len_try == 12 || s_len_try == 36)
            {
                dur_probe_async(s_files[s_playing].path);
            }
        }

        /* 秒表兜底同步走：暂停时不涨，保证和真实播放进度一致 */
        if (!s_paused)
        {
            pthread_mutex_lock(&s_pos_mtx);
            s_clk_sec += 0.2;
            pthread_mutex_unlock(&s_pos_mtx);
        }
    }

    lyric_tick();

    if (g_root_hint != NULL)
    {
        if (s_scan_root[0] != '\0')
            snprintf(buf, sizeof(buf), "扫描目录 %s", s_scan_root);
        else
            snprintf(buf, sizeof(buf), "放文件到 %s", media_fixed_dir());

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
    /*
     * 这块既是封面也是歌词区，手指横着拖就是拖进度。
     * 必须掐掉横向滚动链，不然这一拖会把整个页面翻到下一页去。
     */
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_add_event_cb(panel, lyr_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(panel, lyr_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(panel, lyr_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(panel, lyr_cb, LV_EVENT_PRESS_LOST, NULL);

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

    /*
     * 歌词三行：上一句（暗）/ 当前句（琥珀）/ 下一句（暗）。
     * 默认全藏起来，等 player_start 发现同名 .lrc 才切出来。
     * 放在封面区里，不占别的位置 —— 没歌词时界面和原来一模一样。
     */
    g_lyr_prev = cn_label(panel, "", COLOR_TEXT_DIM);
    lv_obj_set_width(g_lyr_prev, inner_w - 32);
    lv_label_set_long_mode(g_lyr_prev, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(g_lyr_prev, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_lyr_prev, LV_ALIGN_TOP_MID, 0, 48);
    lv_obj_add_flag(g_lyr_prev, LV_OBJ_FLAG_HIDDEN);

    g_lyr_cur = cn_label(panel, "", COLOR_ACCENT);
    lv_obj_set_width(g_lyr_cur, inner_w - 32);
    lv_label_set_long_mode(g_lyr_cur, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(g_lyr_cur, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_lyr_cur, LV_ALIGN_TOP_MID, 0, 92);
    lv_obj_add_flag(g_lyr_cur, LV_OBJ_FLAG_HIDDEN);

    g_lyr_next = cn_label(panel, "", COLOR_TEXT_DIM);
    lv_obj_set_width(g_lyr_next, inner_w - 32);
    lv_label_set_long_mode(g_lyr_next, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(g_lyr_next, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_lyr_next, LV_ALIGN_TOP_MID, 0, 136);
    lv_obj_add_flag(g_lyr_next, LV_OBJ_FLAG_HIDDEN);

    /* 已播放 / 总时长 */
    g_elapsed = cn_label(card, "已播放 --:--", COLOR_TEXT_DIM);
    lv_obj_align(g_elapsed, LV_ALIGN_TOP_LEFT, 2, 230);

    /*
     * 进度条：轨道 + 已播放段 + 圆点，最后再盖一块透明热区接拖动。
     * 热区不画任何东西（OPA_TRANSP），但能接按下/拖动/抬手 —— 就是同学
     * 说的"透明滑块"：看得见的是上面那层，真正接手指的是这块透明的。
     */
    g_bar_track = lv_obj_create(card);
    lv_obj_set_pos(g_bar_track, 0, BAR_TRACK_Y);
    lv_obj_set_size(g_bar_track, inner_w, BAR_TRACK_H);
    lv_obj_set_style_bg_color(g_bar_track, COLOR_LINE, 0);
    lv_obj_set_style_bg_opa(g_bar_track, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_bar_track, BAR_TRACK_H / 2, 0);
    lv_obj_set_style_border_width(g_bar_track, 0, 0);
    lv_obj_set_style_pad_all(g_bar_track, 0, 0);
    lv_obj_clear_flag(g_bar_track, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(g_bar_track, LV_OBJ_FLAG_CLICKABLE);

    g_bar_fill = lv_obj_create(card);
    lv_obj_set_pos(g_bar_fill, 0, BAR_TRACK_Y);
    lv_obj_set_size(g_bar_fill, 0, BAR_TRACK_H);
    lv_obj_set_style_bg_color(g_bar_fill, COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(g_bar_fill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_bar_fill, BAR_TRACK_H / 2, 0);
    lv_obj_set_style_border_width(g_bar_fill, 0, 0);
    lv_obj_set_style_pad_all(g_bar_fill, 0, 0);
    lv_obj_clear_flag(g_bar_fill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(g_bar_fill, LV_OBJ_FLAG_CLICKABLE);

    g_bar_knob = lv_obj_create(card);
    lv_obj_set_size(g_bar_knob, BAR_KNOB_D, BAR_KNOB_D);
    lv_obj_set_pos(g_bar_knob, -BAR_KNOB_D / 2, BAR_KNOB_Y);
    lv_obj_set_style_radius(g_bar_knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(g_bar_knob, COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(g_bar_knob, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_bar_knob, 0, 0);
    lv_obj_set_style_pad_all(g_bar_knob, 0, 0);
    lv_obj_clear_flag(g_bar_knob, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(g_bar_knob, LV_OBJ_FLAG_CLICKABLE);

    g_bar_hit = lv_obj_create(card);
    lv_obj_set_pos(g_bar_hit, 0, BAR_HIT_Y);
    lv_obj_set_size(g_bar_hit, inner_w, BAR_HIT_H);
    lv_obj_set_style_bg_opa(g_bar_hit, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_bar_hit, 0, 0);
    lv_obj_set_style_pad_all(g_bar_hit, 0, 0);
    lv_obj_clear_flag(g_bar_hit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(g_bar_hit, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_add_flag(g_bar_hit, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_bar_hit, bar_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(g_bar_hit, bar_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(g_bar_hit, bar_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(g_bar_hit, bar_cb, LV_EVENT_PRESS_LOST, NULL);

    /* 控制键：上一首 / 播放暂停 / 下一首 / 停止，四个 96 宽等距铺开 */
    {
        int gap = (inner_w - 4 * 96) / 3;

        ctrl_btn(card, 0,                 284, LV_SYMBOL_PREV, 0, false);
        ctrl_btn(card, 96 + gap,          284, LV_SYMBOL_PLAY, 1, true);
        ctrl_btn(card, 2 * (96 + gap),    284, LV_SYMBOL_NEXT, 2, false);
        ctrl_btn(card, 3 * (96 + gap),    284, LV_SYMBOL_STOP, 3, false);
    }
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

    {
        char hint[160];

        snprintf(hint, sizeof(hint), "放文件到 %s", media_fixed_dir());
        g_root_hint = cn_label(card, hint, COLOR_TEXT_DIM);
    }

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
    {
        touch_poll_video();

        /*
         * 进度条只在画面暂停时才留在屏幕上（点一下就暂停），所以不用每轮硬补画。
         * 拖动时跟着手指走；其余时间按 20Hz 补画一次 —— 万一 mplayer 因为 seek
         * 又重绘了一帧，最多 50ms 就被我们压回去。这就是"打架"的解法：不是跟它
         * 抢帧率，而是先让它停下来，再按需补画。
         */
        if (s_vbar_on)
        {
            if (s_vbar_drag)
            {
                vbar_draw();
            }
            else if ((int32_t)(lv_tick_get() - s_vbar_next_draw) >= 0)
            {
                vbar_draw();
                s_vbar_next_draw = lv_tick_get() + VBAR_REDRAW_MS;
            }

            /*
             * 到点了就收起来。两个时刻会落到这儿：
             *   拖完抬手的 linger（900ms，让人看清拖到哪儿，收条时才真跳）
             *   一直没人碰的 idle（3 秒）
             */
            if (!s_vbar_drag && (int32_t)(lv_tick_get() - s_vbar_hide_at) >= 0)
                vbar_hide();
        }
    }
    else
    {
        touch_end();
    }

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