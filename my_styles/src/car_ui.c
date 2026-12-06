#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <netdb.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "cJSON.h"
#include "car_ui.h"
#include "ai_page.h"
#include "chat_page.h"
#include "contacts_page.h"
#include "game_page.h"
#include "media_page.h"
#include "mpu6050.h"

/* 中文字体（只有 14px 这一个） */
LV_FONT_DECLARE(SourceHanSansCN_Light_14);

/*
 * 这份中文字体是 lv_font_conv 按固定 unicode 区间裁出来的，
 * 只有 32-127 / 中日韩 / 图标私用区，不含 °(U+00B0)。
 * 中文标签里直接写 "26°C" 的话 ° 会丢字形（LVGL 只打一条 WARN 就不画了）。
 * 这里复制一份字体描述，把 fallback 指向 montserrat_14，
 * 中文标签缺的字形（° 之类）就自动回落到英文字体。
 */
static lv_font_t s_font_cn;

/* ===== 车机配色（浅色系） ===== */
#define COLOR_BG        lv_color_hex(0xF4F2EF)   /* 米白背景 */
#define COLOR_CARD      lv_color_hex(0xFFFFFF)   /* 纯白卡片 */
#define COLOR_LINE      lv_color_hex(0xE3DED8)   /* 分隔线 浅暖灰 */
#define COLOR_TEXT      lv_color_hex(0x2B2B2B)   /* 主文字 近黑 */
#define COLOR_TEXT_DIM  lv_color_hex(0x8A8580)   /* 次要文字 暖灰 */
#define COLOR_ACCENT    lv_color_hex(0xC08A3E)   /* 强调色 琥珀金 */
#define COLOR_WARN      lv_color_hex(0xB5533B)   /* 告警色 砖红 */

/* ===== 布局尺寸 ===== */
#define TOP_BAR_H   56
#define TAB_BAR_H   72

/* ===== 全局对象 ===== */
static lv_obj_t *g_page[CAR_PAGE_COUNT];      /* 每个页面对应的容器（主页/聊天/联系人/游戏/AI/影音/弹球） */
static lv_obj_t *g_content;                   /* 承载所有页面的横向滚动容器 */
static lv_obj_t *g_tab_label[CAR_PAGE_COUNT]; /* 底部标签文字 */
static lv_obj_t *g_tab_high[CAR_PAGE_COUNT];  /* 底部选中高亮条 */
static lv_obj_t *g_label_clock;
static lv_obj_t *g_label_date;

/* 通知栏 */
static lv_obj_t *g_notif_scrim;   /* 全屏遮罩 */
static lv_obj_t *g_notif_panel;   /* 顶部下拉面板 */
static lv_obj_t *g_notif_clock;   /* 面板里的大时间 */
static lv_obj_t *g_notif_date;    /* 面板里的日期 */
static bool g_notif_visible;
static lv_obj_t *g_notif_sys;      /* 面板里系统那一行 */

static car_page_t g_cur_page = CAR_PAGE_HOME;

static const char *g_tab_name[CAR_PAGE_COUNT] = {"主页", "聊天", "联系人", "游戏", "AI", "影音"};

static lv_style_t st_cn;    /* 中文 14px */
static lv_style_t st_card;  /* 圆角卡片 */

/* ===== 性能监视器（FPS/CPU + 内存 frag）===== */
static bool g_mon_on = true;   /* 默认显示，长按状态栏也可切换 */

/* ==================== 基础工具 ==================== */

static void ui_styles_init(void)
{
    s_font_cn = SourceHanSansCN_Light_14;
    s_font_cn.fallback = &lv_font_montserrat_14;

    lv_style_init(&st_cn);
    lv_style_set_text_font(&st_cn, &s_font_cn);

    lv_style_init(&st_card);
    lv_style_set_bg_color(&st_card, COLOR_CARD);
    lv_style_set_bg_opa(&st_card, LV_OPA_COVER);
    lv_style_set_radius(&st_card, 18);
    /* 浅色系下白卡片和米白底对比太弱，加 1px 描边撑出层次 */
    lv_style_set_border_width(&st_card, 1);
    lv_style_set_border_color(&st_card, COLOR_LINE);
    lv_style_set_pad_all(&st_card, 16);
}

/* 创建一个中文标签 */
static lv_obj_t *ui_cn_label(lv_obj_t *parent, const char *txt, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_add_style(l, &st_cn, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, txt);
    return l;
}

/* 创建一个数字/英文标签（可指定字号） */
static lv_obj_t *ui_num_label(lv_obj_t *parent, const char *txt,
                              const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, txt);
    return l;
}

/* 创建一张圆角卡片 */
static lv_obj_t *ui_card(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_add_style(c, &st_card, 0);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

/*
 * 创建一页容器。宽度必须给绝对值：父容器是横向 N 屏宽，
 * 用百分比会跟着父容器一起被撑成 N 屏宽，横向滑动就全乱了。
 */
static lv_obj_t *ui_page(lv_obj_t *parent, int w, int h)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_set_size(p, w, h);
    lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(p, 0, 0);
    lv_obj_set_style_pad_all(p, 0, 0);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    return p;
}

/* 一条 1px 分隔线 */
static lv_obj_t *ui_hline(lv_obj_t *parent, int x, int y, int w)
{
    lv_obj_t *l = lv_obj_create(parent);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_size(l, w, 1);
    lv_obj_set_style_bg_color(l, COLOR_LINE, 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(l, 0, 0);
    lv_obj_set_style_radius(l, 0, 0);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_SCROLLABLE);
    return l;
}

/* 卡片内部的浅底小面板，用来把内容再切分区（无描边，弱对比） */
static lv_obj_t *ui_sub_panel(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_set_pos(p, x, y);
    lv_obj_set_size(p, w, h);
    lv_obj_set_style_bg_color(p, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(p, 12, 0);
    lv_obj_set_style_border_width(p, 0, 0);
    lv_obj_set_style_pad_all(p, 12, 0);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    return p;
}

/* 细长进度条（水温 / 油量这类百分比量用） */
static lv_obj_t *ui_bar(lv_obj_t *parent, int x, int y, int w, int h, int val)
{
    lv_obj_t *b = lv_bar_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_bar_set_range(b, 0, 100);
    lv_bar_set_value(b, val, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(b, COLOR_LINE, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(b, h / 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(b, COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_radius(b, h / 2, LV_PART_INDICATOR);
    return b;
}

/* ==================== 时间源：HTTP Date 对时 ==================== */

/*
 * 板子没有电池 RTC，一断电 time(NULL) 就回到 1970，
 * 主页时间会显示成 1970-01-01 08:00，很难看。
 *
 * 这里不改系统时钟（要 root，还会影响别的进程），
 * 只从天气请求的 HTTP 响应头里取 Date 字段
 * （形如 Sun, 30 Nov 2025 12:34:56 GMT，服务器给的永远是 UTC），
 * 算出真实时间与本机时间的偏移，之后所有显示都用 time(NULL)+偏移。
 */
#define CAR_TZ_DEFAULT_HOURS 8

static time_t s_time_off;        /* 真实时间 - 本机时间（秒） */
static bool   s_time_synced;     /* 有没有成功对过时 */
static int    s_tz_off_h = CAR_TZ_DEFAULT_HOURS;

static void tz_init(void)
{
    const char *env = getenv("CAR_TZ_OFFSET_HOURS");

    if (env != NULL && env[0] != '\0')
        s_tz_off_h = atoi(env);
}

/* 公历 -> 距 1970-01-01 的天数（Howard Hinnant 的 days_from_civil） */
static long days_from_civil(int y, int m, int d)
{
    long era, yoe, doy, doe;

    y -= (m <= 2);

    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

    return era * 146097 + doe - 719468;
}

static int month_from_name(const char *s)
{
    static const char *mon[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };

    for (int i = 0; i < 12; i++)
    {
        if (strncmp(s, mon[i], 3) == 0)
            return i + 1;
    }

    return 0;
}

/*
 * 从 HTTP 响应头里找 Date，算出本机时间要加多少。
 * 每次天气刷新都会重新校正一次，顺手把时钟漂移也抹掉。
 */
static void time_sync_from_headers(const char *raw)
{
    const char *p = strstr(raw, "\r\nDate: ");
    char wd[8] = {0};
    char mon[8] = {0};
    int day = 0, y = 0, hh = 0, mm = 0, ss = 0, m;
    long epoch;
    time_t local;

    if (p == NULL)
        return;

    p += 8;   /* 跳过 "\r\nDate: " */

    if (sscanf(p, "%3s, %d %3s %d %d:%d:%d",
               wd, &day, mon, &y, &hh, &mm, &ss) != 7)
        return;

    m = month_from_name(mon);
    if (m == 0 || day < 1 || day > 31 || y < 2000)
        return;

    epoch = days_from_civil(y, m, day) * 86400L + hh * 3600 + mm * 60 + ss;
    local = time(NULL);
    if (local <= 0)
        return;

    s_time_off = (time_t)epoch - local;
    s_time_synced = true;

    printf("[time] 已用 HTTP Date 对时：UTC %04d-%02d-%02d %02d:%02d:%02d，"
           "偏移 %+ld 秒\n",
           y, m, day, hh, mm, ss, (long)s_time_off);
}

/* 当前墙上时间（已对时 + 已加时区），取出来的是 UTC 结构体但数值是本地时间 */
static void wall_now(struct tm **out)
{
    time_t t = time(NULL) + s_time_off + (time_t)s_tz_off_h * 3600;

    *out = gmtime(&t);
}

/* ==================== 背光：光线传感器自动亮度 ==================== */

/*
 * 亮度走 Linux 的 backlight 类：/sys/class/backlight/<名字>/brightness，
 * 上限在同目录的 max_brightness。
 * 光线值走 IIO（内核通用传感器子系统）的 illuminance 通道，单位 lux。
 * 设备名各板不同，所以两者都支持环境变量覆盖：
 *   export CAR_BL_PATH=/sys/class/backlight/backlight/brightness
 *   export CAR_LUX=/sys/bus/iio/devices/iio:device2/in_illuminance_raw
 * 不设就自动扫描；扫不到只打印一次提示，不影响其它功能。
 */
#define BL_PERIOD_MS  500

static char s_bl_path[160];
static int  s_bl_max = 255;
static int  s_bl_cur = -1;          /* 最近一次写进 brightness 的原始值 */
static char s_lux_path[160];
static bool s_auto_bl = true;
static bool s_bl_warned;
static bool s_lux_warned;
/*
 * 反相 PWM：有些屏的背光管脚在设备树里配成 active-low，
 * 结果是 brightness 写满反而全黑、写小才是最亮。
 * 极性写在设备树里，sysfs 读不出来，只能靠默认值 + 环境变量：
 *   export CAR_BL_INVERT=0   正常极性（数值越大越亮）
 *   export CAR_BL_INVERT=1   反相
 * 这块 RK3568 板实测是反相的（echo 255 直接黑屏），所以默认按反相处理，
 * 换成正常极性的屏时用 CAR_BL_INVERT=0 改回来。
 */
static bool s_bl_invert = true;

static lv_obj_t *g_bl_slider;       /* 通知栏里的亮度滑块 */
static lv_obj_t *g_bl_val;          /* 亮度百分比文字 */
static int  g_bl_pct = 100;         /* 当前亮度百分比 1~100 */
static bool s_bl_ui_lock;           /* 程序回写滑块时，别再触发滑块事件 */

/* 读一个只含整数的 sysfs 文件，失败返回 -1 */
static int read_int_file(const char *path)
{
    FILE *f = fopen(path, "r");
    int v = -1, ok;

    if (f == NULL)
        return -1;

    ok = fscanf(f, "%d", &v);
    fclose(f);

    return (ok == 1) ? v : -1;
}

/* 读一个浮点数的 sysfs 文件（scale 这类属性是 0.833333 形式） */
static double read_double_file(const char *path)
{
    FILE *f = fopen(path, "r");
    double v = 0.0;
    int ok;

    if (f == NULL)
        return 0.0;

    ok = fscanf(f, "%lf", &v);
    fclose(f);

    return (ok == 1) ? v : 0.0;
}

/* 在目录里找一个存在的文件，找到就把完整路径写进 out */
static bool find_file_in(const char *dir, const char *name, char *out, size_t cap)
{
    char p[224];

    snprintf(p, sizeof(p), "%s/%s", dir, name);
    if (access(p, F_OK) != 0)
        return false;

    snprintf(out, cap, "%s", p);
    return true;
}

/* 由 brightness 路径推出同目录的 max_brightness 值 */
static int max_of(const char *bright_path)
{
    char *slash = strrchr(bright_path, '/');
    char p[192];

    if (slash == NULL)
        return -1;

    snprintf(p, sizeof(p), "%.*s/max_brightness",
             (int)(slash - bright_path), bright_path);

    return read_int_file(p);
}

/*
 * 定位背光节点。
 * 板上有多个 backlight 时全都打印出来，方便一眼看出该用哪个 ——
 * 有些 BSP 会同时注册两路，光看文件名分不出来，只能靠实际写一下看屏幕反应。
 */
static bool bl_locate(void)
{
    const char *env = getenv("CAR_BL_PATH");
    DIR *d;
    struct dirent *de;
    int cand = 0;

    if (env != NULL && env[0] != '\0')
    {
        snprintf(s_bl_path, sizeof(s_bl_path), "%s", env);
        return access(s_bl_path, F_OK) == 0;
    }

    d = opendir("/sys/class/backlight");
    if (d == NULL)
        return false;

    while ((de = readdir(d)) != NULL)
    {
        char dir[192];
        char tmp[192];

        if (de->d_name[0] == '.')
            continue;

        snprintf(dir, sizeof(dir), "/sys/class/backlight/%s", de->d_name);
        if (!find_file_in(dir, "brightness", tmp, sizeof(tmp)))
            continue;

        cand++;
        if (cand == 1)
            snprintf(s_bl_path, sizeof(s_bl_path), "%s", tmp);

        printf("[backlight] 候选 %s  brightness=%d max=%d\n",
               tmp, read_int_file(tmp), max_of(tmp));
    }

    closedir(d);

    if (cand > 1)
        printf("[backlight] 上面有 %d 个候选，若屏没跟着变，用 CAR_BL_PATH "
               "指定另一个节点的 brightness\n", cand);

    return cand > 0;
}

static void bl_probe(void)
{
    const char *inv;
    int m;

    if (!bl_locate())
    {
        printf("[backlight] 没找到可写的背光节点，自动亮度停用"
               "（可用 CAR_BL_PATH 指定 brightness 路径）\n");
        s_bl_path[0] = '\0';
        return;
    }

    m = max_of(s_bl_path);
    if (m > 0)
        s_bl_max = m;

    inv = getenv("CAR_BL_INVERT");
    if (inv != NULL && inv[0] != '\0')
        s_bl_invert = (atoi(inv) != 0);

    printf("[backlight] 背光节点 %s，max_brightness=%d，当前=%d%s\n",
           s_bl_path, s_bl_max, read_int_file(s_bl_path),
           s_bl_invert ? "（反相）" : "");

    printf("[backlight] 亮度极性按%s处理；若屏幕亮度反了，用 CAR_BL_INVERT 取反\n",
           s_bl_invert ? "反相" : "正常");
}

static bool lux_locate(void)
{
    const char *env = getenv("CAR_LUX");
    static const char *names[2] = {
        "in_illuminance_raw",     /* bh1750 这类：原始码值 + scale */
        "in_illuminance_input"    /* 内核已经换算好，直接是 lux */
    };
    DIR *d;
    struct dirent *de;
    bool found = false;

    if (env != NULL && env[0] != '\0')
    {
        snprintf(s_lux_path, sizeof(s_lux_path), "%s", env);
        return access(s_lux_path, F_OK) == 0;
    }

    d = opendir("/sys/bus/iio/devices");
    if (d == NULL)
        return false;

    while ((de = readdir(d)) != NULL && !found)
    {
        char dir[192];

        if (strncmp(de->d_name, "iio:device", 10) != 0)
            continue;

        snprintf(dir, sizeof(dir), "/sys/bus/iio/devices/%s", de->d_name);

        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        {
            if (find_file_in(dir, names[i], s_lux_path, sizeof(s_lux_path)))
            {
                found = true;
                break;
            }
        }
    }

    closedir(d);

    return found;
}

static void lux_probe(void)
{
    if (lux_locate())
        printf("[backlight] 光线传感器 %s\n", s_lux_path);
    else
    {
        printf("[backlight] 没找到 illuminance 通道，自动亮度先按 100%%"
               "（可用 CAR_LUX 指定）\n");
        s_lux_path[0] = '\0';
    }
}

/* lux -> 目标亮度百分比：暗处别太黑、亮处直接拉满，中间几档过渡 */
static int lux_to_pct(int lux)
{
    if (lux <= 5)   return 18;
    if (lux <= 20)  return 28;
    if (lux <= 60)  return 40;
    if (lux <= 150) return 55;
    if (lux <= 400) return 70;
    if (lux <= 900) return 85;
    return 100;
}

/* 把亮度百分比同步到通知栏的滑块和文字 */
static void bl_ui_apply(int pct)
{
    if (pct < 1)
        pct = 1;
    if (pct > 100)
        pct = 100;

    if (pct == g_bl_pct)
        return;

    g_bl_pct = pct;

    if (g_bl_slider != NULL)
    {
        s_bl_ui_lock = true;
        lv_slider_set_value(g_bl_slider, pct, LV_ANIM_OFF);
        s_bl_ui_lock = false;
    }

    if (g_bl_val != NULL)
        lv_label_set_text_fmt(g_bl_val, "%d%%", pct);
}

static void bl_apply(int pct)
{
    int raw, thr;
    FILE *f;

    if (pct < 1)
        pct = 1;
    if (pct > 100)
        pct = 100;

    /* 界面先跟着走：没有背光节点时滑块也照样能拖，只是不影响屏幕 */
    bl_ui_apply(pct);

    if (s_bl_path[0] == '\0')
        return;

    raw = (pct * s_bl_max + 50) / 100;
    if (raw < 1)
        raw = 1;

    /*
     * 反相时取反：pct=100 -> raw 接近 0（最亮），pct=1 -> raw≈max（最暗）。
     * 但绝不能真写 0 —— 不少背光驱动把 brightness==0 当成关屏，
     * 那样最亮档反而黑屏。所以反相后夹到 1。
     */
    if (s_bl_invert)
    {
        raw = s_bl_max - raw;
        if (raw < 1)
            raw = 1;
    }

    /* 自动亮度是离散跳档，变化不到 3% 不写；手动拖滑块要跟手，降到 1% */
    thr = s_auto_bl ? 3 : 1;
    if (s_bl_cur >= 0 && abs(raw - s_bl_cur) * 100 < s_bl_max * thr)
        return;

    f = fopen(s_bl_path, "w");
    if (f == NULL)
    {
        if (!s_bl_warned)
        {
            s_bl_warned = true;
            printf("[backlight] 写 %s 失败（%s），这个节点需要 root\n",
                   s_bl_path, strerror(errno));
        }
        return;
    }

    fprintf(f, "%d", raw);
    fclose(f);

    s_bl_cur = raw;
}

/* 拖动亮度滑块：手动模式，自动亮度同时让位 */
static void bl_slider_cb(lv_event_t *e)
{
    int v;

    if (s_bl_ui_lock)
        return;

    v = (int)lv_slider_get_value(lv_event_get_target(e));
    if (v < 1)
        v = 1;

    /*
     * 手动拖一下就把自动亮度关掉，否则 500ms 后光线一变
     * 就把用户刚拖好的值覆盖回去，手感上像拖不动。
     */
    s_auto_bl = false;
    bl_apply(v);
}

static void bl_timer_cb(lv_timer_t *t)
{
    int raw;
    double lux;

    (void)t;

    if (!s_auto_bl)
        return;

    if (s_lux_path[0] == '\0')
    {
        if (!s_lux_warned)
        {
            s_lux_warned = true;
            printf("[backlight] 没有光线传感器，自动亮度按 100%% 处理\n");
        }
        bl_apply(100);
        return;
    }

    raw = read_int_file(s_lux_path);
    if (raw < 0)
        return;

    /*
     * bh1750 这类传感器的 raw 不是 lux，要乘同目录的 in_illuminance_scale
     * 才是真实照度（这块板子上 scale 是 0.8333，也就是 raw/1.2）。
     * 如果找到的是 in_illuminance_input，内核已经算好了，直接就是 lux。
     */
    lux = (double)raw;

    if (strstr(s_lux_path, "_raw") != NULL)
    {
        char sp[192];
        const char *suf = strstr(s_lux_path, "_raw");
        double sc;

        snprintf(sp, sizeof(sp), "%.*s_scale",
                 (int)(suf - s_lux_path), s_lux_path);

        sc = read_double_file(sp);
        if (sc > 0.0)
            lux = (double)raw * sc;
    }

    bl_apply(lux_to_pct((int)lux));
}

static bool car_ui_auto_bl_get(void)
{
    return s_auto_bl;
}

static void car_ui_auto_bl_set(bool on)
{
    s_auto_bl = on;

    /*
     * 打开时立刻按当前光线调一次，不用等下一个 500ms；
     * 关闭时保持当前亮度不动，用户接着拖滑块就行。
     */
    if (on)
        bl_timer_cb(NULL);
}

/* ==================== 车门锁：板载按键联动 ==================== */

/*
 * 三种按键源，按优先级自动选：
 *   1. CAR_DOOR_KEY=/sys/class/gpio/gpioNN/value     GPIO 按键（按下为 0）
 *   2. CAR_ADC_KEY=/sys/bus/iio/.../in_voltageN_raw  ADC 按键（低于阈值算按下）
 *   3. 都没设：扫 /dev/input/eventX 收 EV_KEY 按下事件（跳过触摸屏）
 *
 * 这块 RK3568 板子的两个 IO 键被内核 gpio_keys_polled 驱动占着
 * （/sys/kernel/debug/gpio 里能看到 GPIO Key UP / DOWN），
 * sysfs 里 export 不到，所以实际走的是第 3 种：event0。
 *
 * 按一下切换 已锁 / 未锁，主页和下拉通知栏同步更新。
 * 没有按键也能演示：直接点主页车门那一行。
 */
#define DOOR_KEY_MS      40
#define DOOR_KEY_STABLE  3

static bool      g_door_locked = true;
static lv_obj_t *g_door_val;        /* 主页车门那行的状态文字 */

static int  s_door_src;             /* 0 没接 1 evdev 2 gpio 3 adc */
static int  s_door_fd = -1;
static char s_door_path[160];
static int  s_door_adc_low = 200;   /* ADC 按键的按下阈值 */
static int  s_door_stable = 1;      /* 1 松开 0 按下（已消抖） */
static int  s_door_cnt;
static bool s_door_warned;

static void door_apply_ui(void)
{
    if (g_door_val != NULL)
    {
        lv_label_set_text(g_door_val, g_door_locked ? "已锁" : "未锁");
        lv_obj_set_style_text_color(g_door_val,
                                    g_door_locked ? COLOR_ACCENT : COLOR_WARN, 0);
    }

    if (g_notif_sys != NULL)
        lv_label_set_text(g_notif_sys,
                          g_door_locked ? "系统  车辆已锁，剩余油量 62%"
                                        : "系统  车辆未锁，剩余油量 62%");
}

static void door_toggle(void)
{
    g_door_locked = !g_door_locked;
    door_apply_ui();
    printf("[door] 按键触发 -> %s\n", g_door_locked ? "已锁" : "未锁");
}

/* 点主页车门那一行也能切，按键接不上时的兜底 */
static void door_panel_cb(lv_event_t *e)
{
    (void)e;
    door_toggle();
}

/*
 * 找一个能收按键的输入设备。
 * 优先名字里带 gpio_keys / adc-keys / pwrkey 的（板载实体按键），
 * 跳过触摸屏和 HDMI 这类不是按键的设备。
 */
static int door_open_evdev(void)
{
    DIR *d;
    struct dirent *de;
    char pick[96] = "";
    char pick_name[96] = "";
    char first[96] = "";
    char first_name[96] = "";
    int fd;

    d = opendir("/dev/input");
    if (d == NULL)
        return -1;

    while ((de = readdir(d)) != NULL)
    {
        char p[128];
        char name[96] = "";
        int tfd;

        if (strncmp(de->d_name, "event", 5) != 0)
            continue;

        snprintf(p, sizeof(p), "/dev/input/%s", de->d_name);

        tfd = open(p, O_RDONLY | O_NONBLOCK);
        if (tfd < 0)
            continue;

        if (ioctl(tfd, EVIOCGNAME(sizeof(name) - 1), name) < 0)
            name[0] = '\0';
        close(tfd);

        if (strstr(name, "Touch") || strstr(name, "touch") ||
            strstr(name, "Goodix") || strstr(name, "hdmi"))
            continue;

        if (first[0] == '\0')
        {
            snprintf(first, sizeof(first), "%s", p);
            snprintf(first_name, sizeof(first_name), "%s", name);
        }

        if (strstr(name, "gpio_keys") || strstr(name, "gpio-keys") ||
            strstr(name, "adc-keys") || strstr(name, "adc_keys") ||
            strstr(name, "pwrkey"))
        {
            snprintf(pick, sizeof(pick), "%s", p);
            snprintf(pick_name, sizeof(pick_name), "%s", name);
            break;
        }
    }

    closedir(d);

    if (pick[0] == '\0' && first[0] != '\0')
    {
        snprintf(pick, sizeof(pick), "%s", first);
        snprintf(pick_name, sizeof(pick_name), "%s", first_name);
    }

    if (pick[0] == '\0')
        return -1;

    fd = open(pick, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return -1;

    printf("[door] 输入设备 %s（%s）\n", pick, pick_name);
    return fd;
}

static void door_probe(void)
{
    const char *gk = getenv("CAR_DOOR_KEY");
    const char *ak = getenv("CAR_ADC_KEY");

    if (gk != NULL && gk[0] != '\0')
    {
        snprintf(s_door_path, sizeof(s_door_path), "%s", gk);
        s_door_src = 2;
        s_door_stable = (read_int_file(s_door_path) == 0) ? 0 : 1;
        printf("[door] GPIO 按键 %s\n", s_door_path);
        return;
    }

    if (ak != NULL && ak[0] != '\0')
    {
        const char *low = getenv("CAR_ADC_KEY_LOW");

        if (low != NULL && low[0] != '\0')
            s_door_adc_low = atoi(low);

        snprintf(s_door_path, sizeof(s_door_path), "%s", ak);
        s_door_src = 3;
        printf("[door] ADC 按键 %s，按下阈值 %d\n", s_door_path, s_door_adc_low);
        return;
    }

    s_door_fd = door_open_evdev();
    if (s_door_fd >= 0)
    {
        s_door_src = 1;
        return;
    }

    s_door_src = 0;
    printf("[door] 没找到按键设备，车门改成点击主页车门那一行切换\n");
}

/* GPIO 按键按下为 0；ADC 按键低于阈值算按下 */
static int door_key_sample(void)
{
    int v;

    if (s_door_src == 2)
    {
        v = read_int_file(s_door_path);
        return (v < 0) ? -1 : ((v == 0) ? 0 : 1);
    }

    if (s_door_src == 3)
    {
        v = read_int_file(s_door_path);
        return (v < 0) ? -1 : ((v < s_door_adc_low) ? 0 : 1);
    }

    return -1;
}

static void door_key_poll_cb(lv_timer_t *t)
{
    (void)t;

    if (s_door_src == 1)
    {
        struct input_event ev;

        while (read(s_door_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
        {
            if (ev.type != EV_KEY || ev.value != 1)
                continue;
            if (ev.code == BTN_TOUCH || ev.code == BTN_TOOL_FINGER)
                continue;

            door_toggle();
            break;
        }
        return;
    }

    if (s_door_src != 2 && s_door_src != 3)
        return;

    {
        int lvl = door_key_sample();

        if (lvl < 0)
        {
            if (!s_door_warned)
            {
                s_door_warned = true;
                printf("[door] 按键读取失败 %s（%s）\n",
                       s_door_path, strerror(errno));
            }
            return;
        }

        if (lvl == s_door_stable)
        {
            s_door_cnt = 0;
            return;
        }

        /* 连续 DOOR_KEY_STABLE 次采样都和当前状态不同，才算真的按下 */
        if (++s_door_cnt < DOOR_KEY_STABLE)
            return;

        s_door_cnt = 0;
        s_door_stable = lvl;

        if (lvl == 0)
            door_toggle();
    }
}
/* ==================== 性能监视器（自建） ==================== */

/*
 * 为什么不用 lvgl 内置的那两个面板？
 *
 * 因为 lv_refr.c 里那段是硬编码的：它自己 lv_label_create 到 lv_layer_sys()，
 * 指针是 static，没有任何对外接口，而且每 300ms 无条件 set_text。
 * 从外面"藏"它，等于跟库对着干 —— 对象不在我们手上，
 * 任何一次 align / layout 重算都可能把我们的 translate 覆盖回去。
 *
 * 所以走编译期路线：lv_conf.h 里 LV_USE_PERF_MONITOR / LV_USE_MEM_MONITOR
 * 都设成 0，那段代码根本不进二进制，屏幕上从根上就不会出现它。
 * 然后自己画一个同信息量的面板 —— 对象是我们自己的，
 * HIDDEN 一加就干净了，没有残留、没有闪烁，也不用人再去找指针。
 *
 * 数据来源：
 *   FPS / CPU —— 显示驱动的 monitor_cb 统计帧数与渲染耗时，再折算 FPS；
 *                CPU 用 100 - lv_timer_get_idle()（空闲占比的补数）。
 *   内存      —— lv_mem_monitor() 直接给出已用大小与碎片率。
 */
#define MON_PANEL_W   196
#define MON_PANEL_H   54
#define MON_MARGIN    16

static lv_obj_t *g_mon_panel;
static lv_obj_t *g_mon_lbl_fps;
static lv_obj_t *g_mon_lbl_mem;

/* monitor_cb 里累计的帧统计 */
static uint32_t s_mon_frames;
static uint32_t s_mon_elaps;

/*
 * 显示驱动的每帧回调。px 太小的帧（只刷了几百像素）不计入，
 * 否则一次小重绘就能把 FPS 拉到虚高，跟内置监视器的口径保持一致。
 */
static void mon_monitor_cb(lv_disp_drv_t *drv, uint32_t time_till_flush, uint32_t px)
{
    (void)drv;
    if (px > 5000)
    {
        s_mon_frames++;
        s_mon_elaps += time_till_flush;
    }
}

static bool mon_alive(void)
{
    return g_mon_panel != NULL && lv_obj_is_valid(g_mon_panel);
}

static void mon_build(void)
{
    if (mon_alive())
        return;

    /* 挂在系统层：压在所有页面之上，切页也不会消失 */
    g_mon_panel = lv_obj_create(lv_layer_sys());
    lv_obj_set_size(g_mon_panel, MON_PANEL_W, MON_PANEL_H);
    lv_obj_align(g_mon_panel, LV_ALIGN_BOTTOM_RIGHT, -MON_MARGIN, -(TAB_BAR_H + MON_MARGIN));
    lv_obj_set_style_bg_color(g_mon_panel, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(g_mon_panel, LV_OPA_80, 0);
    lv_obj_set_style_radius(g_mon_panel, 14, 0);
    lv_obj_set_style_border_width(g_mon_panel, 1, 0);
    lv_obj_set_style_border_color(g_mon_panel, COLOR_LINE, 0);
    lv_obj_set_style_pad_all(g_mon_panel, 8, 0);
    lv_obj_clear_flag(g_mon_panel, LV_OBJ_FLAG_SCROLLABLE);
    /* 不拦点击，别挡住下面的页面 */
    lv_obj_clear_flag(g_mon_panel, LV_OBJ_FLAG_CLICKABLE);

    g_mon_lbl_fps = ui_num_label(g_mon_panel, "-- FPS   --% CPU",
                                 &lv_font_montserrat_14, COLOR_TEXT);
    lv_obj_align(g_mon_lbl_fps, LV_ALIGN_TOP_LEFT, 0, 0);

    g_mon_lbl_mem = ui_num_label(g_mon_panel, "--.- kB   --% frag",
                                 &lv_font_montserrat_14, COLOR_TEXT_DIM);
    lv_obj_align(g_mon_lbl_mem, LV_ALIGN_BOTTOM_LEFT, 0, 0);
}

static void mon_refresh(void)
{
    if (!mon_alive() || g_mon_lbl_fps == NULL || g_mon_lbl_mem == NULL)
        return;

    uint32_t fps = 0;
    if (s_mon_elaps > 0)
        fps = (1000 * s_mon_frames) / s_mon_elaps;
    s_mon_frames = 0;
    s_mon_elaps = 0;

    uint32_t cpu = 100 - lv_timer_get_idle();
    lv_label_set_text_fmt(g_mon_lbl_fps, "%u FPS   %u%% CPU",
                          (unsigned)fps, (unsigned)cpu);

    lv_mem_monitor_t m;
    lv_mem_monitor(&m);
    uint32_t used = m.total_size - m.free_size;
    uint32_t kb = used / 1024;
    uint32_t kb_tenth = (used - kb * 1024) / 102;
    lv_label_set_text_fmt(g_mon_lbl_mem, "%u.%u kB   %d%% frag",
                          (unsigned)kb, (unsigned)kb_tenth, (int)m.frag_pct);
}

/* 显示 / 隐藏。对象是自己的，HIDDEN 一加就干净，不用再折腾坐标。 */
static void monitor_apply(void)
{
    mon_build();
    if (!mon_alive())
        return;

    if (g_mon_on)
    {
        lv_obj_clear_flag(g_mon_panel, LV_OBJ_FLAG_HIDDEN);
        mon_refresh();
        lv_obj_invalidate(g_mon_panel);
    }
    else
    {
        lv_obj_add_flag(g_mon_panel, LV_OBJ_FLAG_HIDDEN);

        /* 隐藏后自己这块没人擦了，让屏幕重绘一遍把它盖掉 */
        lv_obj_t *scr = lv_scr_act();
        if (scr != NULL)
            lv_obj_invalidate(scr);
    }

    printf("[mon] %s hidden=%d\n", g_mon_on ? "ON " : "OFF",
           (int)lv_obj_has_flag(g_mon_panel, LV_OBJ_FLAG_HIDDEN));
}

/* 关掉时连文本都不更新，彻底静默，一点重绘都不产生 */
static void mon_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!g_mon_on)
        return;
    mon_refresh();
}

void car_ui_monitor_set(bool on)
{
    g_mon_on = on;
    monitor_apply();
}

bool car_ui_monitor_get(void)
{
    return g_mon_on;
}

void car_ui_monitor_toggle(void)
{
    car_ui_monitor_set(!g_mon_on);
}

static void top_bar_long_press_cb(lv_event_t *e)
{
    (void)e;
    car_ui_monitor_toggle();
}

/* ==================== 工具箱（右侧抽屉） ==================== */

#define TOOL_PANEL_W  380   /* 抽屉宽度 */
#define TOOL_ROW_H    96    /* 每行工具的高度 */
#define TOOL_ROW_TOP  108   /* 第一行距离面板顶部 */

/*
 * 工具箱是表驱动的：往 g_tools 里加一行，界面自动多一个开关。
 * 每项只需要提供名字、说明，以及自己的 get/set 函数。
 */
typedef struct
{
    const char *title;
    const char *desc;
    bool (*get)(void);
    void (*set)(bool);
} tool_def_t;

static const tool_def_t g_tools[] =
{
    {"性能监视器", "显示 FPS / CPU 占用与内存碎片率", car_ui_monitor_get, car_ui_monitor_set},
    {"自动亮度", "光线传感器自动调屏幕背光", car_ui_auto_bl_get, car_ui_auto_bl_set},
};

#define TOOL_COUNT ((int)(sizeof(g_tools) / sizeof(g_tools[0])))

static lv_obj_t *g_tool_scrim;        /* 半透明遮罩，铺满整屏 */
static lv_obj_t *g_tool_panel;        /* 右侧抽屉 */
static lv_obj_t *g_tool_sw[TOOL_COUNT];  /* 每行的开关 */
static bool g_tool_visible;

static void toolbox_show(bool show);

/* WiFi 那行单独建，定义在下面的 WiFi 小节里（状态机也在那儿） */
static void tool_wifi_row_build(lv_obj_t *parent, int y);
static void wifi_tool_sync(void);

/* 开关被点：把状态写回对应的业务模块 */
static void tool_switch_cb(lv_event_t *e)
{
    int idx = (int)(lv_uintptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= TOOL_COUNT)
        return;

    lv_obj_t *sw = lv_event_get_target(e);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);

    if (g_tools[idx].set != NULL)
        g_tools[idx].set(on);
}

/* 点遮罩关闭抽屉；点抽屉本身不关 */
static void tool_scrim_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != g_tool_scrim)
        return;
    toolbox_show(false);
}

static void tool_gear_cb(lv_event_t *e)
{
    (void)e;
    toolbox_show(true);
}

static void tool_close_cb(lv_event_t *e)
{
    (void)e;
    toolbox_show(false);
}

/* 建一行工具条目：左边文字，右边开关 */
static void tool_row_build(lv_obj_t *parent, int idx, int y)
{
    lv_obj_t *title = ui_cn_label(parent, g_tools[idx].title, COLOR_TEXT);
    lv_obj_set_pos(title, 24, y);

    lv_obj_t *desc = ui_cn_label(parent, g_tools[idx].desc, COLOR_TEXT_DIM);
    lv_obj_set_pos(desc, 24, y + 26);

    lv_obj_t *sw = lv_switch_create(parent);
    lv_obj_set_size(sw, 62, 32);
    lv_obj_align(sw, LV_ALIGN_TOP_RIGHT, -24, y + 2);

    /* 轨道（关）用浅灰，轨道（开）用强调色，滑块用白色 */
    lv_obj_set_style_bg_color(sw, COLOR_LINE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sw, COLOR_CARD, LV_PART_KNOB);

    if (g_tools[idx].get != NULL && g_tools[idx].get())
        lv_obj_add_state(sw, LV_STATE_CHECKED);

    lv_obj_add_event_cb(sw, tool_switch_cb, LV_EVENT_VALUE_CHANGED, (void *)(lv_uintptr_t)idx);
    g_tool_sw[idx] = sw;

    /* 分隔线 */
    lv_obj_t *line = lv_obj_create(parent);
    lv_obj_set_pos(line, 24, y + TOOL_ROW_H - 18);
    lv_obj_set_size(line, TOOL_PANEL_W - 48, 1);
    lv_obj_set_style_bg_color(line, COLOR_LINE, 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_set_style_radius(line, 0, 0);
    lv_obj_clear_flag(line, LV_OBJ_FLAG_SCROLLABLE);
}

static void toolbox_build(lv_obj_t *scr, int scr_w, int scr_h)
{
    /* ---------- 遮罩 ---------- */
    g_tool_scrim = lv_obj_create(scr);
    lv_obj_set_pos(g_tool_scrim, 0, 0);
    lv_obj_set_size(g_tool_scrim, scr_w, scr_h);
    lv_obj_set_style_bg_color(g_tool_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(g_tool_scrim, LV_OPA_30, 0);
    lv_obj_set_style_border_width(g_tool_scrim, 0, 0);
    lv_obj_set_style_radius(g_tool_scrim, 0, 0);
    lv_obj_set_style_pad_all(g_tool_scrim, 0, 0);
    lv_obj_clear_flag(g_tool_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_tool_scrim, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(g_tool_scrim, tool_scrim_cb, LV_EVENT_CLICKED, NULL);

    /* ---------- 抽屉 ---------- */
    g_tool_panel = lv_obj_create(g_tool_scrim);
    lv_obj_set_size(g_tool_panel, TOOL_PANEL_W, scr_h);
    lv_obj_set_pos(g_tool_panel, scr_w, 0);   /* 初始停在屏幕右外侧 */
    lv_obj_set_style_bg_color(g_tool_panel, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(g_tool_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_tool_panel, 1, 0);
    lv_obj_set_style_border_side(g_tool_panel, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_color(g_tool_panel, COLOR_LINE, 0);
    lv_obj_set_style_radius(g_tool_panel, 0, 0);
    lv_obj_set_style_pad_all(g_tool_panel, 0, 0);
    lv_obj_clear_flag(g_tool_panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = ui_cn_label(g_tool_panel, "工具箱", COLOR_TEXT);
    lv_obj_set_pos(title, 24, 32);

    lv_obj_t *close = lv_obj_create(g_tool_panel);
    lv_obj_set_size(close, 40, 40);
    lv_obj_align(close, LV_ALIGN_TOP_RIGHT, -16, 20);
    lv_obj_set_style_bg_opa(close, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(close, 0, 0);
    lv_obj_set_style_pad_all(close, 0, 0);
    lv_obj_clear_flag(close, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(close, tool_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *close_ico = ui_num_label(close, LV_SYMBOL_CLOSE, &lv_font_montserrat_28, COLOR_TEXT_DIM);
    lv_obj_align(close_ico, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *hint = ui_cn_label(g_tool_panel, "长按顶部状态栏也可快速切换", COLOR_TEXT_DIM);
    lv_obj_set_pos(hint, 24, 74);

    for (int i = 0; i < TOOL_COUNT; i++)
        tool_row_build(g_tool_panel, i, TOOL_ROW_TOP + i * TOOL_ROW_H);

    /* WiFi 排在表里那些开关后面 */
    tool_wifi_row_build(g_tool_panel, TOOL_ROW_TOP + TOOL_COUNT * TOOL_ROW_H);
}

static void tool_panel_anim_cb(void *var, int32_t v)
{
    lv_obj_set_x((lv_obj_t *)var, v);
}

static void tool_panel_anim_ready(lv_anim_t *a)
{
    (void)a;
    /* 关闭动画结束后才把遮罩藏掉，避免中途露出底下的界面 */
    if (!g_tool_visible && g_tool_scrim != NULL)
        lv_obj_add_flag(g_tool_scrim, LV_OBJ_FLAG_HIDDEN);
}

static void toolbox_show(bool show)
{
    if (g_tool_panel == NULL)
        return;

    int scr_w = lv_disp_get_hor_res(NULL);
    g_tool_visible = show;

    if (show)
    {
        /* 每次打开都从业务模块同步一次真实状态 */
        for (int i = 0; i < TOOL_COUNT; i++)
        {
            if (g_tool_sw[i] == NULL || g_tools[i].get == NULL)
                continue;
            if (g_tools[i].get())
                lv_obj_add_state(g_tool_sw[i], LV_STATE_CHECKED);
            else
                lv_obj_clear_state(g_tool_sw[i], LV_STATE_CHECKED);
        }

        /* WiFi 不走 g_tools 表，单独按网卡真实状态同步一次 */
        wifi_tool_sync();

        lv_obj_clear_flag(g_tool_scrim, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_tool_scrim);
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, g_tool_panel);
    lv_anim_set_exec_cb(&a, tool_panel_anim_cb);
    lv_anim_set_time(&a, 220);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_values(&a,
                       lv_obj_get_x(g_tool_panel),
                       show ? scr_w - TOOL_PANEL_W : scr_w);
    lv_anim_set_ready_cb(&a, tool_panel_anim_ready);
    lv_anim_start(&a);
}

void car_ui_toolbox_show(bool show)
{
    toolbox_show(show);
}

void car_ui_toolbox_toggle(void)
{
    toolbox_show(!g_tool_visible);
}

/* ==================== 通知栏（从顶部下拉） ==================== */

#define NOTIF_H       430   /* 面板高度：比原来多两行（亮度条 + 通知条目下移） */
#define NOTIF_SW_H    80    /* 音量条那一行的高度 */

/* ===== ADC 旋钮音量 ===== */

/*
 * 板上的音量旋钮是个电位器，接到 SoC 的 SARADC（逐次逼近型 ADC）。
 * Linux 下这类 ADC 走 IIO（Industrial I/O，内核通用传感器子系统）接口，
 * 从 /sys/bus/iio/devices/iio:deviceX/in_voltageN_raw 读到一个原始码值。
 *
 * 设备号和通道号取决于板子走线，所以留了环境变量覆盖：
 *   export CAR_ADC_KNOB=/sys/bus/iio/devices/iio:device1/in_voltage3_raw
 * 不设就用下面这个默认路径。
 */
#define ADC_RAW_MAX      1023                                /* RK356x SARADC 是 10 位 */
#define ADC_KNOB_DEFAULT "/sys/bus/iio/devices/iio:device0/in_voltage6_raw"
#define VOL_PERIOD_MS    100                                 /* 采样周期 */

static lv_obj_t *g_vol_bar;          /* 音量条 */
static lv_obj_t *g_vol_val;          /* 音量百分比文字 */
static const char *g_adc_path;       /* 实际使用的 sysfs 路径（只解析一次） */
static int g_vol_pct = 50;           /* 平滑后的音量 0~100 */
static bool g_adc_warned;            /* 读不到 ADC 只提醒一次，不刷屏 */
static bool g_adc_invert;            /* 反相：顺时针读数反而变小 */

static void notif_show(bool show);

static void notif_scrim_cb(lv_event_t *e)
{
    /* 点遮罩空白处收起，点面板本身不收起 */
    if (lv_event_get_target(e) != g_notif_scrim)
        return;
    notif_show(false);
}

static void notif_panel_anim_cb(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, v);
}

static void notif_anim_ready(lv_anim_t *a)
{
    (void)a;
    if (!g_notif_visible && g_notif_scrim != NULL)
        lv_obj_add_flag(g_notif_scrim, LV_OBJ_FLAG_HIDDEN);
}

static void notif_show(bool show)
{
    if (g_notif_panel == NULL)
        return;

    g_notif_visible = show;

    if (show)
    {
        lv_obj_clear_flag(g_notif_scrim, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_notif_scrim);
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, g_notif_panel);
    lv_anim_set_exec_cb(&a, notif_panel_anim_cb);
    lv_anim_set_time(&a, 260);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_values(&a,
                       lv_obj_get_y(g_notif_panel),
                       show ? 0 : -NOTIF_H);
    lv_anim_set_ready_cb(&a, notif_anim_ready);
    lv_anim_start(&a);
}

void car_ui_notif_show(bool show)
{
    notif_show(show);
}

/*
 * 读一次旋钮的原始码值，失败返回 -1。
 *
 * 用 fopen/fscanf 读 sysfs 是最省事的做法：IIO 的 raw 属性就是一行十进制数，
 * 每 100ms 读一次，开销可以忽略。
 */
static int adc_read_raw(void)
{
    if (g_adc_path == NULL)
    {
        const char *env = getenv("CAR_ADC_KNOB");

        g_adc_path = (env != NULL && env[0] != '\0') ? env : ADC_KNOB_DEFAULT;

        /* 电位器两端接法不同，读数方向就会反过来：export CAR_ADC_INVERT=1 */
        env = getenv("CAR_ADC_INVERT");
        g_adc_invert = (env != NULL && env[0] != '\0' && atoi(env) != 0);
    }

    FILE *f = fopen(g_adc_path, "r");
    if (f == NULL)
        return -1;

    int raw = -1;
    int ok = fscanf(f, "%d", &raw);
    fclose(f);

    if (ok != 1)
        return -1;

    if (raw < 0)
        raw = 0;
    if (raw > ADC_RAW_MAX)
        raw = ADC_RAW_MAX;

    /*
     * 有的板顺时针是 0 -> 1023，有的板顺时针是 1023 -> 0，
     * 极性在硬件上，软件只能按实测结果翻一下：
     *   export CAR_ADC_INVERT=1
     */
    if (g_adc_invert)
        raw = ADC_RAW_MAX - raw;

    return raw;
}

/* 把 0~100 的音量同步到进度条和文字 */
static void vol_apply(int pct)
{
    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;

    if (pct == g_vol_pct)
        return;

    g_vol_pct = pct;

    if (g_vol_bar != NULL)
        lv_bar_set_value(g_vol_bar, pct, LV_ANIM_OFF);

    if (g_vol_val != NULL)
        lv_label_set_text_fmt(g_vol_val, "%d%%", pct);
}

/*
 * 旋钮采样定时器。
 *
 * 电位器两端有死区、ADC 本身也有几个码的噪声，直接把 raw 换算成百分比
 * 会出现数字疯狂跳动。这里做一阶低通（新值只吃一半），
 * 加上整数截断天然形成的死区，读数就稳了。
 */
static void vol_timer_cb(lv_timer_t *t)
{
    (void)t;

    int raw = adc_read_raw();
    if (raw < 0)
    {
        if (!g_adc_warned)
        {
            g_adc_warned = true;
            printf("[car_ui] ADC 读不到 %s，音量条先用默认值 %d%%\n",
                   g_adc_path, g_vol_pct);
            printf("[car_ui] 可用 CAR_ADC_KNOB 指定正确路径，例如 "
                   "/sys/bus/iio/devices/iio:device0/in_voltage3_raw\n");
        }
        return;
    }

    int pct = raw * 100 / ADC_RAW_MAX;
    vol_apply((g_vol_pct + pct) / 2);
}

/* ===== 通知栏里的 WiFi 一键开关 ===== */

/*
 * 和板上的 wifi.sh 配合，做成"点一下就开/关"的图形入口。
 *
 * 为什么要拆成两段：
 *   wifi on 这个动作本身要等认证（最长 20s）再等 DHCP（最长 15s），
 *   在 LVGL 主线程里直接 fork 再 wait 会让整个界面卡死半分钟 ——
 *   动画停、触摸无响应，看起来就是死机。
 *   所以点击只往后台线程塞一个请求就立刻返回，
 *   真正的脚本执行放在 wifi_worker 里慢慢等。
 *
 * 状态同步也不调 wpa_cli（每次都要 fork 一个进程，太重），
 * 直接读 /sys/class/net/wlan0/operstate 这个一行的文件：
 *   up      已关联上 AP，链路可用
 *   dormant 网卡开着，但还没连上（正在扫/正在认证）
 *   down    网卡关了
 * 每秒读一次，开销可以忽略。
 */
#define WIFI_IFACE     "wlan0"
#define WIFI_OPERSTATE "/sys/class/net/" WIFI_IFACE "/operstate"
#define WIFI_POLL_MS   1000

typedef enum
{
    WIFI_ST_OFF = 0,   /* 网卡关着，或者根本没有 wlan0 */
    WIFI_ST_NO_LINK,   /* 网卡开着，但没连上 AP */
    WIFI_ST_ON,        /* 已连上 AP */
} wifi_link_t;

static lv_obj_t *g_wifi_sw;          /* 工具箱里 WiFi 那一行的开关 */
static lv_obj_t *g_wifi_text;        /* 工具箱里 WiFi 那一行的状态文字 */
static bool      g_wifi_ui_lock;     /* 程序改开关位置时不回调，避免自己触发自己 */
static int g_wifi_op;                /* 0 空闲 / 1 正在连 / -1 正在断，跨线程读写 */
static int g_wifi_req;               /* 待执行的请求，0 表示没有 */
static int g_wifi_shown = -1;        /* 已经画出去的状态，-1 = 还没画过 */
static int g_pwrsave_done;           /* 省电模式这刀已经补过，别每秒重复 fork */
static bool g_wifi_missing_warned;   /* 找不到脚本只提示一次，不刷屏 */

static pthread_t       s_wifi_tid;
static pthread_mutex_t s_wifi_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_wifi_cv = PTHREAD_COND_INITIALIZER;
static int             s_wifi_run;

/*
 * 找 wifi.sh：环境变量优先，然后按板子上常见的位置挨个试。
 * 只要求可读不要求可执行 —— 后面是用 sh 跑它，
 * scp 传上去忘了 chmod +x 也照样能用。
 */
static const char *wifi_sh_path(void)
{
    static char path[256];
    static bool done;

    if (done)
        return (path[0] != '\0') ? path : NULL;
    done = true;

    const char *env = getenv("CAR_WIFI_SH");
    if (env != NULL && env[0] != '\0')
    {
        snprintf(path, sizeof(path), "%s", env);
        return path;
    }

    static const char *const cand[] = {
        "/userdata/wifi.sh",   /* 数据分区，重刷 rootfs 不会丢，推荐放这 */
        "/usr/bin/wifi.sh",
        "./wifi.sh",
    };

    for (size_t i = 0; i < sizeof(cand) / sizeof(cand[0]); i++)
    {
        if (access(cand[i], R_OK) == 0)
        {
            snprintf(path, sizeof(path), "%s", cand[i]);
            return path;
        }
    }

    path[0] = '\0';
    return NULL;
}

/* wlan0 上有没有拿到 IPv4：有些驱动关联成功之后 operstate 还是 dormant，
 * 只看 operstate 会把"其实连上了"误判成"未连接"，所以用地址再兜一层 */
static bool wifi_has_ipv4(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr;
    bool ok = false;

    if (fd < 0)
        return false;

    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", WIFI_IFACE);

    if (ioctl(fd, SIOCGIFADDR, &ifr) == 0)
    {
        struct sockaddr_in *sin = (struct sockaddr_in *)(void *)&ifr.ifr_addr;

        ok = (sin->sin_addr.s_addr != 0);
    }

    close(fd);
    return ok;
}

/* 读一次链路状态，失败一律当"关着"处理，绝不因为读不到就崩 */
static wifi_link_t wifi_link_read(void)
{
    char buf[16] = {0};

    FILE *f = fopen(WIFI_OPERSTATE, "r");
    if (f == NULL)
        return wifi_has_ipv4() ? WIFI_ST_ON : WIFI_ST_OFF;

    if (fgets(buf, sizeof(buf), f) == NULL)
    {
        fclose(f);
        return wifi_has_ipv4() ? WIFI_ST_ON : WIFI_ST_OFF;
    }
    fclose(f);

    if (strncmp(buf, "up", 2) == 0)
        return WIFI_ST_ON;

    /* dormant / unknown：关联了但还没拿到地址，或者驱动报的状态不准 */
    if (wifi_has_ipv4())
        return WIFI_ST_ON;

    if (strncmp(buf, "dormant", 7) == 0)
        return WIFI_ST_NO_LINK;

    return WIFI_ST_OFF;
}

/*
 * 把状态画到工具箱那一行。开关位置和说明文字都由真实链路决定：
 *   开 + "WiFi 已连接"   连上了
 *   开 + "WiFi 未连接"   网卡开着但没关联
 *   关 + "WiFi 已关闭"   关着
 * 执行脚本期间另外显示"连接中/断开中"，这时不去读 sysfs，
 * 否则刚拨完"开"就被真实状态（还没连上）打回"关"，开关会来回跳。
 */
static bool wifi_no_power_save(bool wait_result);

static void wifi_ui_apply(void)
{
    if (g_wifi_sw == NULL || g_wifi_text == NULL)
        return;

    wifi_link_t st = WIFI_ST_OFF;
    int key;

    /* g_wifi_op 由后台线程写，这里加锁读一次，避免读到半截值 */
    pthread_mutex_lock(&s_wifi_mu);
    int op = g_wifi_op;
    pthread_mutex_unlock(&s_wifi_mu);

    if (op != 0)
    {
        key = (op > 0) ? 1 : 2;
    }
    else
    {
        st = wifi_link_read();
        key = 3 + (int)st;

        /* 网卡真的连上之后再补一刀。程序刚启动时驱动可能还没把 wlan0
         * 拉起来，那一刻 iw 会报 No such device，只能等这里补上。 */
        if (st == WIFI_ST_ON && g_pwrsave_done == 0)
        {
            g_pwrsave_done = 1;
            wifi_no_power_save(false);
        }
    }

    /* 状态没变就不动控件：改文字和开关都会触发重绘，每秒白刷一次没必要 */
    if (key == g_wifi_shown)
        return;
    g_wifi_shown = key;

    bool on;
    const char *txt;

    if (key == 1)
    {
        on = true;
        txt = "WiFi 连接中";
    }
    else if (key == 2)
    {
        on = false;
        txt = "WiFi 断开中";
    }
    else if (st == WIFI_ST_ON)
    {
        on = true;
        txt = "WiFi 已连接";
    }
    else if (st == WIFI_ST_NO_LINK)
    {
        on = true;
        txt = "WiFi 未连接";
    }
    else
    {
        on = false;
        txt = "WiFi 已关闭";
    }

    /* 加锁：改开关位置会发 VALUE_CHANGED，不加锁就被当成用户又点了一次 */
    g_wifi_ui_lock = true;
    if (on)
        lv_obj_add_state(g_wifi_sw, LV_STATE_CHECKED);
    else
        lv_obj_clear_state(g_wifi_sw, LV_STATE_CHECKED);
    g_wifi_ui_lock = false;

    lv_obj_set_style_text_color(g_wifi_text, on ? COLOR_TEXT : COLOR_TEXT_DIM, 0);
    lv_label_set_text(g_wifi_text, txt);
}

/* 在后台线程里跑脚本：fork 出去，父进程 waitpid，输出直接留在终端里方便排查 */
static void wifi_run_script(const char *path, const char *arg)
{
    pid_t pid = fork();

    if (pid < 0)
    {
        printf("[wifi] fork 失败: %s\n", strerror(errno));
        return;
    }

    if (pid == 0)
    {
        execl("/bin/sh", "sh", path, arg, (char *)NULL);
        _exit(127);   /* execl 失败才会走到这，127 是 shell 的"命令不存在"约定 */
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
    {
        /* 被信号打断就接着等，别把子进程丢成僵尸 */
        if (errno != EINTR)
            break;
    }

    if (WIFEXITED(status))
        printf("[wifi] wifi.sh %s 结束，退出码 %d\n", arg, WEXITSTATUS(status));
}

/* 关掉 wlan0 的省电模式。板厂 supplicant 是开机自启的，那种情况下
 * wifi.sh 根本不会跑，省电模式只能由程序自己补这一刀。
 * wait_result 决定父进程要不要等子进程：
 *   后台线程传 true     —— 等结果并把成败打到终端，上板时一眼能看出
 *                          这刀落没落；
 *   LVGL 主线程传 false —— 立刻返回，一帧都不卡。 */
static bool wifi_no_power_save(bool wait_result)
{
    /* 先按绝对路径找一遍：execlp 靠 PATH 搜索，而程序运行时的 PATH
     * 未必含 /usr/sbin（从桌面或 systemd 拉起时常见），那样会静默失败。
     * 另外 execlp 要读 PATH、可能走 malloc，在 fork 出来的子进程里调
     * 并不安全；execv/execl 才是 async-signal-safe（异步信号安全）的。 */
    static const char *const iw_bins[] = {
        "/usr/sbin/iw", "/sbin/iw", "/usr/bin/iw", NULL
    };
    static const char *const iwcfg_bins[] = {
        "/sbin/iwconfig", "/usr/sbin/iwconfig", "/usr/bin/iwconfig", NULL
    };
    const char *use_iw  = NULL;
    const char *use_cfg = NULL;
    size_t k;
    pid_t pid;

    for (k = 0; iw_bins[k] != NULL; k++)
    {
        if (access(iw_bins[k], X_OK) == 0)
        {
            use_iw = iw_bins[k];
            break;
        }
    }

    for (k = 0; iwcfg_bins[k] != NULL; k++)
    {
        if (access(iwcfg_bins[k], X_OK) == 0)
        {
            use_cfg = iwcfg_bins[k];
            break;
        }
    }

    if (use_iw == NULL && use_cfg == NULL)
    {
        printf("[wifi] 没找到 iw / iwconfig，跳过省电模式设置\n");
        return false;
    }

    printf("[wifi] 关闭省电模式，使用 %s\n",
           (use_iw != NULL) ? use_iw : use_cfg);

    pid = fork();
    if (pid < 0)
    {
        printf("[wifi] fork 失败: %s\n", strerror(errno));
        return false;
    }

    if (pid != 0)
    {
        int status = 0;

        /* 只有后台线程才等；主线程要是也等，界面就卡住了。
         * 不等结果就判断不了成败，按"已派发"当成功，避免反复补刀 */
        if (!wait_result)
            return true;

        while (waitpid(pid, &status, 0) < 0)
        {
            if (errno != EINTR)
                break;
        }

        if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        {
            printf("[wifi] 省电模式已关闭（Power save: off）\n");
            return true;
        }

        printf("[wifi] 省电模式设置失败（退出码 %d），驱动可能不支持，"
               "不影响联网\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return false;
    }

    if (use_iw != NULL)
        execl(use_iw, use_iw, "dev", WIFI_IFACE, "set", "power_save", "off",
              (char *)NULL);

    if (use_cfg != NULL)
        execl(use_cfg, use_cfg, WIFI_IFACE, "power", "off",
              (char *)NULL);

    _exit(127);
}

static void *wifi_worker(void *arg)
{
    (void)arg;

    /* 先占坑再 fork：主线程的轮询可能在同一瞬间也看到"WiFi 已连上"，
     * 不先占住标志就会 fork 两次、打两行重复日志。
     * 万一这次没成（驱动还没把 wlan0 拉起来），再把标志放回去，
     * 让"首次连上链路"时补的那一刀仍然生效。 */
    g_pwrsave_done = 1;

    if (!wifi_no_power_save(true))
        g_pwrsave_done = 0;

    while (1)
    {
        pthread_mutex_lock(&s_wifi_mu);
        while (s_wifi_run && g_wifi_req == 0)
            pthread_cond_wait(&s_wifi_cv, &s_wifi_mu);

        if (!s_wifi_run)
        {
            pthread_mutex_unlock(&s_wifi_mu);
            break;
        }

        int req = g_wifi_req;
        g_wifi_req = 0;
        pthread_mutex_unlock(&s_wifi_mu);

        const char *path = wifi_sh_path();
        if (path != NULL)
            wifi_run_script(path, (req > 0) ? "on" : "off");

        /* 脚本跑完才把"执行中"清掉，下一次状态轮询就会同步成真实状态 */
        pthread_mutex_lock(&s_wifi_mu);
        g_wifi_op = 0;
        pthread_mutex_unlock(&s_wifi_mu);
    }

    return NULL;
}

static bool wifi_worker_start(void)
{
    static bool tried;

    if (tried)
        return s_wifi_run != 0;
    tried = true;

    s_wifi_run = 1;
    if (pthread_create(&s_wifi_tid, NULL, wifi_worker, NULL) != 0)
    {
        s_wifi_run = 0;
        printf("[car_ui] WiFi 后台线程创建失败，工具箱开关不可用\n");
        return false;
    }

    return true;
}

/* 拨工具箱里的 WiFi 开关 */
static void wifi_switch_cb(lv_event_t *e)
{
    (void)e;

    /* wifi_ui_apply 同步状态时也会发 VALUE_CHANGED，那不是用户操作 */
    if (g_wifi_ui_lock)
        return;

    /* 上一次还没跑完就忽略这次操作：脚本本身不是能打断的东西，
       连着拨只会让请求排队，状态反而更乱 */
    pthread_mutex_lock(&s_wifi_mu);
    int busy = (g_wifi_op != 0);
    pthread_mutex_unlock(&s_wifi_mu);

    if (busy)
        return;

    /* 线程起不来（极少见）就不响应，否则状态会永远卡在"连接中" */
    if (!wifi_worker_start())
        return;

    const char *path = wifi_sh_path();
    if (path == NULL)
    {
        if (!g_wifi_missing_warned)
        {
            g_wifi_missing_warned = true;
            printf("[car_ui] 找不到 wifi.sh，先把脚本拷到 /userdata/wifi.sh\n");
            printf("[car_ui] 或 export CAR_WIFI_SH=/path/to/wifi.sh 再启动\n");
        }
        /* 开关已经被用户拨过去了，没脚本就得摆回来，否则看着像开了 */
        g_wifi_shown = -1;
        wifi_ui_apply();
        return;
    }

    /* 以开关当前位置为准：用户往哪边拨，就往哪个方向执行 */
    int op = lv_obj_has_state(g_wifi_sw, LV_STATE_CHECKED) ? 1 : -1;

    pthread_mutex_lock(&s_wifi_mu);
    g_wifi_op = op;
    g_wifi_req = op;
    pthread_cond_signal(&s_wifi_cv);
    pthread_mutex_unlock(&s_wifi_mu);

    /* 立刻切成"连接中/断开中"，让用户看到拨中了 */
    wifi_ui_apply();
}

/* 工具箱每次打开时强制按真实状态重画一次 WiFi 那行 */
static void wifi_tool_sync(void)
{
    g_wifi_shown = -1;
    wifi_ui_apply();
}

/*
 * WiFi 这一行不放进 g_tools 表：它不是干净的开/关两个状态，
 * 还有"连接中/断开中"，而且开关位置来自网卡真实链路，不是本地标志位，
 * 所以单独建一行，样式和表里那些行保持一致。
 */
static void tool_wifi_row_build(lv_obj_t *parent, int y)
{
    lv_obj_t *title = ui_cn_label(parent, "WiFi", COLOR_TEXT);
    lv_obj_set_pos(title, 24, y);

    g_wifi_text = ui_cn_label(parent, "WiFi 已关闭", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_wifi_text, 24, y + 26);

    g_wifi_sw = lv_switch_create(parent);
    lv_obj_set_size(g_wifi_sw, 62, 32);
    lv_obj_align(g_wifi_sw, LV_ALIGN_TOP_RIGHT, -24, y + 2);

    lv_obj_set_style_bg_color(g_wifi_sw, COLOR_LINE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(g_wifi_sw, COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(g_wifi_sw, COLOR_CARD, LV_PART_KNOB);

    lv_obj_add_event_cb(g_wifi_sw, wifi_switch_cb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *line = lv_obj_create(parent);
    lv_obj_set_pos(line, 24, y + TOOL_ROW_H - 18);
    lv_obj_set_size(line, TOOL_PANEL_W - 48, 1);
    lv_obj_set_style_bg_color(line, COLOR_LINE, 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_set_style_radius(line, 0, 0);
    lv_obj_clear_flag(line, LV_OBJ_FLAG_SCROLLABLE);
}

static void wifi_timer_cb(lv_timer_t *t)
{
    (void)t;
    wifi_ui_apply();
}

/* ==================== 天气（HTTP + cJSON） ==================== */

/*
 * 数据源：天气API（易客云 tianqiapi）免费接口
 *   http://v0.yiketianqi.com/free/day?appid=..&appsecret=..&unescape=1&cityid=<城市码>
 *   http://v0.yiketianqi.com/free/week?appid=..&appsecret=..&unescape=1&cityid=<城市码>
 *
 * 为什么用它：
 *   明文 HTTP + UTF-8 + 纯 JSON，板子时钟不准、根证书不齐都无所谓。
 *   它家的 https 证书链不完整（schannel 会报 SEC_E_UNTRUSTED_ROOT），
 *   所以只能用 80 端口的 http，别改成 443。
 *
 * unescape=1 必须带：不带的话中文会返回成 \u957f\u6cbb 这种转义，
 * 带了才是原始 UTF-8，cJSON 直接能取。
 *
 * free/day 是扁平对象：
 *   city / update_time / wea（天气文字）/ tem（实况温度，带小数）
 *   tem_day / tem_night（今天最高最低）
 *   win + win_speed（风向 风力）/ air（AQI 数值）/ humidity
 *
 * free/week 是 {"data":[7 个对象]}：
 *   [0] 今天，[1] 明天 —— wea / date / tem_day / tem_night
 *
 * 和 WiFi 开关同一套思路：HTTP 请求 + 解析全在后台线程，
 * LVGL 主线程只做"比对版本号 → 把文字画上去"，绝不在事件循环里碰网络。
 */
#define WX_HOST           "v0.yiketianqi.com"
#define WX_API_APPID      "73842981"
#define WX_API_SECRET     "wPpwRyZ9"
#define WX_PATH_TODAY_FMT "/free/day?appid=%s&appsecret=%s&unescape=1&cityid=%s"
#define WX_PATH_WEEK_FMT  "/free/week?appid=%s&appsecret=%s&unescape=1&cityid=%s"
/*
 * 城市编码沿用中国天气网那套，101280601 = 深圳。
 * 换城市只要改这里，或者启动前 export CAR_WX_CITY_CODE=101010100（北京）。
 */
#define WX_CITY_CODE_DEFAULT "101280601"
#define WX_TIMEOUT_MS   8000
#define WX_OK_REFRESH_S (30 * 60)   /* 正常时 30 分钟拉一次 */
#define WX_FAIL_RETRY_S 60          /* 失败后 1 分钟重试，别一直卡在失败态 */
#define WX_POLL_MS      500

typedef enum
{
    WX_IDLE = 0,
    WX_FETCHING,
    WX_OK,
    WX_FAIL,
} wx_state_t;

typedef struct
{
    char city[32];      /* 深圳市 */
    char temp[8];       /* 主温度，取整（接口给的是 21.7 这种小数） */
    char desc[32];      /* 今天天气：晴 / 多云 */
    char hum[8];        /* 湿度：40% */
    char wind[48];      /* 风向风力：东风 2级 */
    char quality[16];   /* 空气质量：优 */
    char t_high[8];     /* 今天最高 */
    char t_low[8];
    char m_high[8];     /* 明天最高 */
    char m_low[8];
    char m_desc[32];    /* 明天天气 + 星期 */
    char upd[16];       /* 接口的数据更新时间：11:22 */
} wx_data_t;
/* ==================== 全国城市表 ==================== */

/*
 * 省 / 自治区 / 直辖市 / 特别行政区 → 城市 → 城市码。
 *
 * 城市码就是接口 cityid 参数后面那段数字，
 * 换城市只换这个码，HTTP 请求和 JSON 解析一个字都不用改。
 *
 * 表按省分组**连续**排列（同一个省的城市必须挨在一起），
 * city_table_init() 靠"相邻两行的省名是否变化"来切分省边界，
 * 所以以后加城市千万别插到别的省中间，否则分组会断掉。
 *
 * 关于准确性：深圳 / 北京 / 上海 / 广州 / 成都 / 杭州 / 南京 / 武汉
 * 等 88 个已实测返回 status=200；其余是按中国天气网编码规则整理的。
 * 万一某个冷门城市的码失效，界面只会提示"刷新失败"并保留上一次数据，
 * 不会崩、不会白屏 —— 这条兜底路径在 wx_parse_today 里。
 */
typedef struct
{
    const char *prov;   /* 省 / 自治区 / 直辖市 / 特别行政区 */
    const char *name;   /* 城市名，直接画在列表上 */
    const char *code;   /* 中华万年历 citykey */
} city_ent_t;

static const city_ent_t s_cities[] = {
    {"北京", "北京", "101010100"},
    {"上海", "上海", "101020100"},
    {"天津", "天津", "101030100"},
    {"重庆", "重庆", "101040100"},
    {"黑龙江", "哈尔滨", "101050101"},
    {"黑龙江", "齐齐哈尔", "101050201"},
    {"黑龙江", "牡丹江", "101050301"},
    {"黑龙江", "佳木斯", "101050401"},
    {"黑龙江", "绥化", "101050501"},
    {"黑龙江", "黑河", "101050601"},
    {"黑龙江", "大兴安岭", "101050701"},
    {"黑龙江", "伊春", "101050801"},
    {"黑龙江", "大庆", "101050901"},
    {"黑龙江", "七台河", "101051002"},
    {"黑龙江", "鸡西", "101051101"},
    {"黑龙江", "鹤岗", "101051201"},
    {"黑龙江", "双鸭山", "101051301"},
    {"吉林", "长春", "101060101"},
    {"吉林", "吉林", "101060201"},
    {"吉林", "延边", "101060301"},
    {"吉林", "四平", "101060401"},
    {"吉林", "通化", "101060501"},
    {"吉林", "白城", "101060601"},
    {"吉林", "辽源", "101060701"},
    {"吉林", "松原", "101060801"},
    {"吉林", "白山", "101060901"},
    {"辽宁", "沈阳", "101070101"},
    {"辽宁", "大连", "101070201"},
    {"辽宁", "鞍山", "101070301"},
    {"辽宁", "抚顺", "101070401"},
    {"辽宁", "本溪", "101070501"},
    {"辽宁", "丹东", "101070601"},
    {"辽宁", "锦州", "101070701"},
    {"辽宁", "营口", "101070801"},
    {"辽宁", "阜新", "101070901"},
    {"辽宁", "辽阳", "101071001"},
    {"辽宁", "铁岭", "101071101"},
    {"辽宁", "朝阳", "101071201"},
    {"辽宁", "盘锦", "101071301"},
    {"辽宁", "葫芦岛", "101071401"},
    {"内蒙古", "呼和浩特", "101080101"},
    {"内蒙古", "包头", "101080201"},
    {"内蒙古", "乌海", "101080301"},
    {"内蒙古", "乌兰察布", "101080401"},
    {"内蒙古", "通辽", "101080501"},
    {"内蒙古", "赤峰", "101080601"},
    {"内蒙古", "鄂尔多斯", "101080701"},
    {"内蒙古", "巴彦淖尔", "101080801"},
    {"内蒙古", "锡林郭勒", "101080901"},
    {"内蒙古", "呼伦贝尔", "101081001"},
    {"内蒙古", "兴安盟", "101081101"},
    {"内蒙古", "阿拉善", "101081201"},
    {"河北", "石家庄", "101090101"},
    {"河北", "保定", "101090201"},
    {"河北", "张家口", "101090301"},
    {"河北", "承德", "101090402"},
    {"河北", "唐山", "101090501"},
    {"河北", "廊坊", "101090601"},
    {"河北", "沧州", "101090701"},
    {"河北", "衡水", "101090801"},
    {"河北", "邢台", "101090901"},
    {"河北", "邯郸", "101091001"},
    {"河北", "秦皇岛", "101091101"},
    {"山西", "太原", "101100101"},
    {"山西", "大同", "101100201"},
    {"山西", "阳泉", "101100301"},
    {"山西", "晋中", "101100401"},
    {"山西", "长治", "101100501"},
    {"山西", "晋城", "101100601"},
    {"山西", "临汾", "101100701"},
    {"山西", "运城", "101100801"},
    {"山西", "朔州", "101100901"},
    {"山西", "忻州", "101101001"},
    {"山西", "吕梁", "101101101"},
    {"陕西", "西安", "101110101"},
    {"陕西", "安康", "101110201"},
    {"陕西", "宝鸡", "101110301"},
    {"陕西", "汉中", "101110401"},
    {"陕西", "商洛", "101110501"},
    {"陕西", "铜川", "101110601"},
    {"陕西", "渭南", "101110701"},
    {"陕西", "咸阳", "101110801"},
    {"陕西", "延安", "101110901"},
    {"陕西", "榆林", "101111001"},
    {"山东", "济南", "101120101"},
    {"山东", "青岛", "101120201"},
    {"山东", "淄博", "101120301"},
    {"山东", "德州", "101120401"},
    {"山东", "烟台", "101120501"},
    {"山东", "潍坊", "101120601"},
    {"山东", "济宁", "101120701"},
    {"山东", "泰安", "101120801"},
    {"山东", "临沂", "101120901"},
    {"山东", "菏泽", "101121001"},
    {"山东", "滨州", "101121101"},
    {"山东", "东营", "101121201"},
    {"山东", "威海", "101121301"},
    {"山东", "枣庄", "101121401"},
    {"山东", "日照", "101121501"},
    {"山东", "莱芜", "101121601"},
    {"新疆", "乌鲁木齐", "101130101"},
    {"新疆", "克拉玛依", "101130201"},
    {"新疆", "吐鲁番", "101130301"},
    {"新疆", "哈密", "101130401"},
    {"新疆", "昌吉", "101130501"},
    {"新疆", "巴音郭楞", "101130601"},
    {"新疆", "阿拉尔", "101130701"},
    {"新疆", "阿克苏", "101130801"},
    {"新疆", "喀什", "101130901"},
    {"新疆", "伊犁", "101131001"},
    {"新疆", "塔城", "101131101"},
    {"新疆", "和田", "101131201"},
    {"新疆", "阿勒泰", "101131301"},
    {"新疆", "克孜勒苏", "101131401"},
    {"新疆", "博尔塔拉", "101131501"},
    {"新疆", "石河子", "101131601"},
    {"西藏", "拉萨", "101140101"},
    {"西藏", "日喀则", "101140201"},
    {"西藏", "山南", "101140301"},
    {"西藏", "林芝", "101140401"},
    {"西藏", "昌都", "101140501"},
    {"西藏", "那曲", "101140601"},
    {"西藏", "阿里", "101140701"},
    {"青海", "西宁", "101150101"},
    {"青海", "海东", "101150201"},
    {"青海", "黄南", "101150301"},
    {"青海", "海南州", "101150401"},
    {"青海", "果洛", "101150501"},
    {"青海", "玉树", "101150601"},
    {"青海", "海西", "101150701"},
    {"青海", "海北", "101150801"},
    {"甘肃", "兰州", "101160101"},
    {"甘肃", "定西", "101160201"},
    {"甘肃", "平凉", "101160301"},
    {"甘肃", "庆阳", "101160401"},
    {"甘肃", "武威", "101160501"},
    {"甘肃", "金昌", "101160601"},
    {"甘肃", "张掖", "101160701"},
    {"甘肃", "酒泉", "101160801"},
    {"甘肃", "天水", "101160901"},
    {"甘肃", "临夏", "101161001"},
    {"甘肃", "甘南", "101161101"},
    {"甘肃", "白银", "101161201"},
    {"宁夏", "银川", "101170101"},
    {"宁夏", "石嘴山", "101170201"},
    {"宁夏", "吴忠", "101170301"},
    {"宁夏", "固原", "101170401"},
    {"宁夏", "中卫", "101170501"},
    {"河南", "郑州", "101180101"},
    {"河南", "安阳", "101180201"},
    {"河南", "新乡", "101180301"},
    {"河南", "许昌", "101180401"},
    {"河南", "平顶山", "101180501"},
    {"河南", "信阳", "101180601"},
    {"河南", "南阳", "101180701"},
    {"河南", "开封", "101180801"},
    {"河南", "洛阳", "101180901"},
    {"河南", "商丘", "101181001"},
    {"河南", "焦作", "101181101"},
    {"河南", "鹤壁", "101181201"},
    {"河南", "濮阳", "101181301"},
    {"河南", "周口", "101181401"},
    {"河南", "漯河", "101181501"},
    {"河南", "驻马店", "101181601"},
    {"河南", "三门峡", "101181701"},
    {"河南", "济源", "101181801"},
    {"江苏", "南京", "101190101"},
    {"江苏", "无锡", "101190201"},
    {"江苏", "镇江", "101190301"},
    {"江苏", "苏州", "101190401"},
    {"江苏", "南通", "101190501"},
    {"江苏", "扬州", "101190601"},
    {"江苏", "盐城", "101190701"},
    {"江苏", "徐州", "101190801"},
    {"江苏", "淮安", "101190901"},
    {"江苏", "连云港", "101191001"},
    {"江苏", "常州", "101191101"},
    {"江苏", "泰州", "101191201"},
    {"江苏", "宿迁", "101191301"},
    {"湖北", "武汉", "101200101"},
    {"湖北", "襄阳", "101200201"},
    {"湖北", "鄂州", "101200301"},
    {"湖北", "孝感", "101200401"},
    {"湖北", "黄冈", "101200501"},
    {"湖北", "黄石", "101200601"},
    {"湖北", "咸宁", "101200701"},
    {"湖北", "荆州", "101200801"},
    {"湖北", "宜昌", "101200901"},
    {"湖北", "恩施", "101201001"},
    {"湖北", "十堰", "101201101"},
    {"湖北", "神农架", "101201201"},
    {"湖北", "随州", "101201301"},
    {"湖北", "荆门", "101201401"},
    {"湖北", "天门", "101201501"},
    {"湖北", "仙桃", "101201601"},
    {"湖北", "潜江", "101201701"},
    {"浙江", "杭州", "101210101"},
    {"浙江", "湖州", "101210201"},
    {"浙江", "嘉兴", "101210301"},
    {"浙江", "宁波", "101210401"},
    {"浙江", "绍兴", "101210501"},
    {"浙江", "台州", "101210601"},
    {"浙江", "温州", "101210701"},
    {"浙江", "丽水", "101210801"},
    {"浙江", "金华", "101210901"},
    {"浙江", "衢州", "101211001"},
    {"浙江", "舟山", "101211101"},
    {"安徽", "合肥", "101220101"},
    {"安徽", "蚌埠", "101220201"},
    {"安徽", "芜湖", "101220301"},
    {"安徽", "淮南", "101220401"},
    {"安徽", "马鞍山", "101220501"},
    {"安徽", "安庆", "101220601"},
    {"安徽", "宿州", "101220701"},
    {"安徽", "阜阳", "101220801"},
    {"安徽", "亳州", "101220901"},
    {"安徽", "黄山", "101221001"},
    {"安徽", "滁州", "101221101"},
    {"安徽", "淮北", "101221201"},
    {"安徽", "铜陵", "101221301"},
    {"安徽", "宣城", "101221401"},
    {"安徽", "六安", "101221501"},
    {"安徽", "池州", "101221701"},
    {"福建", "福州", "101230101"},
    {"福建", "厦门", "101230201"},
    {"福建", "宁德", "101230301"},
    {"福建", "莆田", "101230401"},
    {"福建", "泉州", "101230501"},
    {"福建", "漳州", "101230601"},
    {"福建", "龙岩", "101230701"},
    {"福建", "三明", "101230801"},
    {"福建", "南平", "101230901"},
    {"江西", "南昌", "101240101"},
    {"江西", "九江", "101240201"},
    {"江西", "上饶", "101240301"},
    {"江西", "抚州", "101240401"},
    {"江西", "宜春", "101240501"},
    {"江西", "吉安", "101240601"},
    {"江西", "赣州", "101240701"},
    {"江西", "景德镇", "101240801"},
    {"江西", "萍乡", "101240901"},
    {"江西", "新余", "101241001"},
    {"江西", "鹰潭", "101241101"},
    {"湖南", "长沙", "101250101"},
    {"湖南", "湘潭", "101250201"},
    {"湖南", "株洲", "101250301"},
    {"湖南", "衡阳", "101250401"},
    {"湖南", "郴州", "101250501"},
    {"湖南", "常德", "101250601"},
    {"湖南", "益阳", "101250701"},
    {"湖南", "娄底", "101250801"},
    {"湖南", "邵阳", "101250901"},
    {"湖南", "岳阳", "101251001"},
    {"湖南", "张家界", "101251101"},
    {"湖南", "怀化", "101251201"},
    {"湖南", "湘西", "101251301"},
    {"湖南", "永州", "101251401"},
    {"贵州", "贵阳", "101260101"},
    {"贵州", "遵义", "101260201"},
    {"贵州", "安顺", "101260301"},
    {"贵州", "铜仁", "101260401"},
    {"贵州", "六盘水", "101260501"},
    {"贵州", "黔东南", "101260601"},
    {"贵州", "黔南", "101260701"},
    {"贵州", "黔西南", "101260801"},
    {"贵州", "毕节", "101260901"},
    {"四川", "成都", "101270101"},
    {"四川", "攀枝花", "101270201"},
    {"四川", "自贡", "101270301"},
    {"四川", "绵阳", "101270401"},
    {"四川", "南充", "101270501"},
    {"四川", "达州", "101270601"},
    {"四川", "遂宁", "101270701"},
    {"四川", "广安", "101270801"},
    {"四川", "巴中", "101270901"},
    {"四川", "泸州", "101271001"},
    {"四川", "宜宾", "101271101"},
    {"四川", "内江", "101271201"},
    {"四川", "资阳", "101271301"},
    {"四川", "乐山", "101271401"},
    {"四川", "眉山", "101271501"},
    {"四川", "凉山", "101271601"},
    {"四川", "雅安", "101271701"},
    {"四川", "甘孜", "101271801"},
    {"四川", "阿坝", "101271901"},
    {"四川", "德阳", "101272001"},
    {"四川", "广元", "101272101"},
    {"广东", "广州", "101280101"},
    {"广东", "韶关", "101280201"},
    {"广东", "惠州", "101280301"},
    {"广东", "梅州", "101280401"},
    {"广东", "汕头", "101280501"},
    {"广东", "深圳", "101280601"},
    {"广东", "珠海", "101280701"},
    {"广东", "佛山", "101280801"},
    {"广东", "肇庆", "101280901"},
    {"广东", "湛江", "101281001"},
    {"广东", "江门", "101281101"},
    {"广东", "河源", "101281201"},
    {"广东", "清远", "101281301"},
    {"广东", "云浮", "101281401"},
    {"广东", "潮州", "101281501"},
    {"广东", "东莞", "101281601"},
    {"广东", "中山", "101281701"},
    {"广东", "阳江", "101281801"},
    {"广东", "揭阳", "101281901"},
    {"广东", "茂名", "101282001"},
    {"广东", "汕尾", "101282101"},
    {"云南", "昆明", "101290101"},
    {"云南", "大理", "101290201"},
    {"云南", "红河", "101290301"},
    {"云南", "曲靖", "101290401"},
    {"云南", "保山", "101290501"},
    {"云南", "文山", "101290601"},
    {"云南", "玉溪", "101290701"},
    {"云南", "楚雄", "101290801"},
    {"云南", "普洱", "101290901"},
    {"云南", "昭通", "101291001"},
    {"云南", "临沧", "101291101"},
    {"云南", "怒江", "101291201"},
    {"云南", "迪庆", "101291301"},
    {"云南", "丽江", "101291401"},
    {"云南", "德宏", "101291501"},
    {"云南", "西双版纳", "101291601"},
    {"广西", "南宁", "101300101"},
    {"广西", "崇左", "101300201"},
    {"广西", "柳州", "101300301"},
    {"广西", "来宾", "101300401"},
    {"广西", "桂林", "101300501"},
    {"广西", "梧州", "101300601"},
    {"广西", "贺州", "101300701"},
    {"广西", "贵港", "101300801"},
    {"广西", "玉林", "101300901"},
    {"广西", "百色", "101301001"},
    {"广西", "钦州", "101301101"},
    {"广西", "河池", "101301201"},
    {"广西", "北海", "101301301"},
    {"广西", "防城港", "101301401"},
    {"海南", "海口", "101310101"},
    {"海南", "三亚", "101310201"},
    {"海南", "东方", "101310202"},
    {"海南", "临高", "101310203"},
    {"海南", "澄迈", "101310204"},
    {"海南", "儋州", "101310205"},
    {"海南", "昌江", "101310206"},
    {"海南", "白沙", "101310207"},
    {"海南", "琼中", "101310208"},
    {"海南", "定安", "101310209"},
    {"海南", "屯昌", "101310210"},
    {"海南", "琼海", "101310211"},
    {"海南", "文昌", "101310212"},
    {"海南", "五指山", "101310213"},
    {"海南", "保亭", "101310214"},
    {"海南", "陵水", "101310215"},
    {"海南", "万宁", "101310216"},
    {"海南", "乐东", "101310217"},
    {"香港", "香港", "101320101"},
    {"澳门", "澳门", "101330101"},
    {"台湾", "台北", "101340101"},
    {"台湾", "高雄", "101340201"},
    {"台湾", "台中", "101340401"},
};

#define CITY_N ((int)(sizeof(s_cities) / sizeof(s_cities[0])))

static int s_prov_start[64];        /* 每个省在 s_cities 里的起始下标 */
static int s_prov_count;            /* 一共几个省 */

/*
 * 当前城市码。用数组不用指针：下面要从配置文件读进来再赋给它，
 * 若是指针就会指向一个已经销毁的栈变量。
 */
static char s_city_code[16] = WX_CITY_CODE_DEFAULT;
static int  s_city_idx = -1;        /* 当前城市下标，-1 表示码不在表里 */

/* ==================== 配置文件（记住上次的选择） ==================== */

/*
 * 存成最简单的 key=value 文本，一个文件能放多个键，将来加配置直接往里塞。
 * 默认放 /userdata —— 这个分区重刷 rootfs 不会丢，和 wifi.sh 放同一处。
 * 目录不存在或文件系统只读时静默降级：记不住而已，不影响这次使用。
 */
#define CAR_CONF_DEFAULT "/userdata/car_ui.conf"

static const char *car_conf_path(void)
{
    const char *env = getenv("CAR_CONF");

    return (env != NULL && env[0] != '\0') ? env : CAR_CONF_DEFAULT;
}

/* 读一个键，读到就拷进 out 返回 true；文件不存在、没这个键都算没读到 */
static bool car_conf_get(const char *key, char *out, size_t cap)
{
    char   line[128];
    size_t klen = strlen(key);

    FILE *f = fopen(car_conf_path(), "r");
    if (f == NULL)
        return false;

    while (fgets(line, sizeof(line), f) != NULL)
    {
        char *p = line;

        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '#' || *p == '\0')
            continue;
        if (strncmp(p, key, klen) != 0 || p[klen] != '=')
            continue;

        p += klen + 1;
        p[strcspn(p, "\r\n")] = '\0';
        if (*p == '\0')
            continue;

        snprintf(out, cap, "%s", p);
        fclose(f);
        return true;
    }

    fclose(f);
    return false;
}

/*
 * 写一个键。先写临时文件再 rename 覆盖：
 * 掉电时要么是旧内容、要么是新内容，不会留半个文件把配置读坏。
 * 同名旧行原地替换，其余行原样保留。
 */
static void car_conf_set(const char *key, const char *val)
{
    const char *path = car_conf_path();
    char   tmp[288];
    char   line[192];
    size_t klen = strlen(key);
    bool   wrote = false;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    FILE *in  = fopen(path, "r");
    FILE *out = fopen(tmp, "w");
    if (out == NULL)
    {
        if (in != NULL)
            fclose(in);
        printf("[conf] 写不了 %s，这次的选择重启后不保留\n", path);
        return;
    }

    if (in != NULL)
    {
        while (fgets(line, sizeof(line), in) != NULL)
        {
            char *p = line;

            while (*p == ' ' || *p == '\t')
                p++;

            if (strncmp(p, key, klen) == 0 && p[klen] == '=')
            {
                if (!wrote)
                {
                    fprintf(out, "%s=%s\n", key, val);
                    wrote = true;
                }
                continue;
            }

            fputs(line, out);
        }
        fclose(in);
    }

    if (!wrote)
        fprintf(out, "%s=%s\n", key, val);

    if (fclose(out) != 0)
    {
        printf("[conf] 保存 %s 失败: %s\n", path, strerror(errno));
        remove(tmp);
        return;
    }

    if (rename(tmp, path) != 0)
    {
        /*
         * POSIX 的 rename 直接覆盖旧文件，这一步就成功了（板子上走这条）。
         * Windows 和一些网络文件系统的 rename 不肯覆盖，才退化成先删再改名。
         */
        if (remove(path) != 0 && errno != ENOENT)
        {
            printf("[conf] 保存 %s 失败: %s\n", path, strerror(errno));
            remove(tmp);
            return;
        }

        if (rename(tmp, path) != 0)
        {
            printf("[conf] 保存 %s 失败: %s\n", path, strerror(errno));
            remove(tmp);
        }
    }
}

/* 切分省边界：省名一变就是新的一段 */
static void city_table_init(void)
{
    s_prov_count = 0;

    for (int i = 0; i < CITY_N; i++)
    {
        if (i == 0 || strcmp(s_cities[i].prov, s_cities[i - 1].prov) != 0)
        {
            if (s_prov_count < (int)(sizeof(s_prov_start) / sizeof(s_prov_start[0])))
                s_prov_start[s_prov_count++] = i;
        }
    }
}
/*
 * 决定启动时用哪个城市，优先级从高到低：
 *   1. 环境变量 CAR_WX_CITY_CODE —— 临时调试用，不写盘
 *   2. 配置文件里的 city_code —— 上次在面板里选的，重启后回到同一座城
 *   3. 内置默认的深圳
 * 最后在表里找一次下标，好让面板打开时高亮到自己。
 */
static void wx_city_init(void)
{
    char saved[16];
    const char *env = getenv("CAR_WX_CITY_CODE");

    if (env != NULL && env[0] != '\0')
        snprintf(s_city_code, sizeof(s_city_code), "%s", env);
    else if (car_conf_get("city_code", saved, sizeof(saved)))
        snprintf(s_city_code, sizeof(s_city_code), "%s", saved);
    else
        snprintf(s_city_code, sizeof(s_city_code), "%s", WX_CITY_CODE_DEFAULT);

    s_city_idx = -1;

    for (int i = 0; i < CITY_N; i++)
    {
        if (strcmp(s_cities[i].code, s_city_code) == 0)
        {
            s_city_idx = i;
            break;
        }
    }
}

static lv_obj_t *g_wx_city, *g_wx_upd, *g_wx_temp, *g_wx_desc;
static lv_obj_t *g_wx_temp_u;       /* 温度单位 °C，跟着数字宽度重新贴 */
static lv_obj_t *g_wx_air, *g_wx_hum, *g_wx_wind;
static lv_obj_t *g_wx_t_high, *g_wx_t_low, *g_wx_t_tip;
static lv_obj_t *g_wx_m_high, *g_wx_m_low, *g_wx_m_desc;
static lv_obj_t *g_wx_btn_txt;     /* 刷新按钮上的文字 */
static lv_obj_t *g_notif_weather;  /* 通知栏里那行天气 */

static wx_data_t s_wx_data;
static int       s_wx_seq;         /* 数据版本号：变了 UI 才重画 */
static int       s_wx_state = WX_IDLE;
static int       s_wx_cost_ms;
static int       s_wx_ui_seq = -1; /* UI 已经画到哪一版 */
static int       s_wx_ui_state = -1;
static time_t    s_wx_last_req;    /* 上次发起请求的时刻，只在 LVGL 线程读写 */

static pthread_t       s_wx_tid;
static pthread_mutex_t s_wx_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_wx_cv = PTHREAD_COND_INITIALIZER;
static int             s_wx_run;
static int             s_wx_req;

/* HTTP 收发缓冲：worker 只有一条线程，放 BSS 即可，别占线程栈 */
static char s_wx_raw[8192];
static char s_wx_body[8192];
static char s_wx_body2[8192];

/*
 * 建一条到 host:port 的 TCP 连接，超时 WX_TIMEOUT_MS。
 * 和 chat_client.c 里 connect_with_timeout 同一套三步走：
 * 非阻塞 connect → select 等可写 → SO_ERROR 取真实结果。
 * 不用阻塞 connect 的原因：网络没通时会按内核 SYN 重传节奏硬卡两分钟。
 */
static int wx_connect(const char *host, int port)
{
    struct addrinfo hints, *res = NULL, *ai;
    char port_str[8];
    int fd = -1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0)
    {
        printf("[weather] 域名解析失败: %s\n", host);
        return -1;
    }

    for (ai = res; ai != NULL; ai = ai->ai_next)
    {
        int flags, err = 0;
        fd_set wfds;
        struct timeval tv;
        socklen_t elen = sizeof(err);

        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;

        flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        {
            close(fd);
            fd = -1;
            continue;
        }

        if (connect(fd, ai->ai_addr, ai->ai_addrlen) < 0 && errno != EINPROGRESS)
        {
            close(fd);
            fd = -1;
            continue;
        }

        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        tv.tv_sec  = WX_TIMEOUT_MS / 1000;
        tv.tv_usec = (WX_TIMEOUT_MS % 1000) * 1000;
        if (select(fd + 1, NULL, &wfds, NULL, &tv) <= 0 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 ||
            err != 0)
        {
            close(fd);
            fd = -1;
            continue;
        }

        /* 连上了，恢复阻塞模式给 send/recv 用（超时交给 SNDTIMEO/RCVTIMEO） */
        fcntl(fd, F_SETFL, flags);
        break;
    }

    freeaddrinfo(res);

    if (fd < 0)
        printf("[weather] 连不上 %s:%d（网络没通？）\n", host, port);
    return fd;
}

/*
 * 解 HTTP/1.1 的 chunked 编码。
 * 这个接口就是 chunked 返回，不解的话 cJSON 会在 "1a1\r\n" 这种块头处直接解析失败。
 */
static int wx_dechunk(const char *in, char *out, size_t cap)
{
    const char *p = in;
    size_t n = 0;
    size_t total = strlen(in);

    while (*p != '\0')
    {
        char *end = NULL;
        long len = strtol(p, &end, 16);
        const char *crlf;

        if (end == p || len <= 0)
            break;

        crlf = strstr(end, "\r\n");
        if (crlf == NULL)
            break;
        p = crlf + 2;

        /* 响应被缓冲区截断时直接停，别越界读 */
        if ((size_t)(p - in) + (size_t)len > total)
            break;

        for (long i = 0; i < len; i++)
        {
            if (n + 1 < cap)
                out[n++] = p[i];
        }
        p += len;

        if (p[0] == '\r' && p[1] == '\n')
            p += 2;
        else
            break;
    }

    out[n] = '\0';
    return (int)n;
}

/* 发一次 GET，把响应正文解到 body 里。成功返回正文长度，失败返回 -1。 */
static int wx_http_get(const char *path, char *body, size_t cap)
{
    char req[384];
    size_t sent = 0, len = 0, req_len;
    struct timeval tv;
    char *hdr_end, *chunked;
    int fd, code;

    fd = wx_connect(WX_HOST, 80);
    if (fd < 0)
        return -1;

    tv.tv_sec  = WX_TIMEOUT_MS / 1000;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\n"
             "Host: %s\r\n"
             "User-Agent: car-ui/1.0\r\n"
             "Accept: application/json\r\n"
             "Connection: close\r\n\r\n",
             path, WX_HOST);
    req_len = strlen(req);

    while (sent < req_len)
    {
        ssize_t n = send(fd, req + sent, req_len - sent, 0);
        if (n <= 0)
        {
            printf("[weather] 发送请求失败: %s\n", strerror(errno));
            close(fd);
            return -1;
        }
        sent += (size_t)n;
    }

    while (len < sizeof(s_wx_raw) - 1)
    {
        ssize_t n = recv(fd, s_wx_raw + len, sizeof(s_wx_raw) - 1 - len, 0);
        if (n <= 0)
            break;
        len += (size_t)n;
    }
    close(fd);
    s_wx_raw[len] = '\0';

    if (len == 0)
    {
        printf("[weather] 没收到任何数据\n");
        return -1;
    }

    hdr_end = strstr(s_wx_raw, "\r\n\r\n");
    if (hdr_end == NULL || strncmp(s_wx_raw, "HTTP/1.", 7) != 0)
    {
        printf("[weather] 响应格式不对\n");
        return -1;
    }

    code = atoi(s_wx_raw + 9);
    if (code != 200)
    {
        printf("[weather] HTTP 状态码 %d\n", code);
        return -1;
    }

    /* 响应头里的 Date 顺手拿来对时，不依赖板上的 RTC 电池 */
    time_sync_from_headers(s_wx_raw);

    /* 只在头部区域里找 chunked，别被正文里的同名文字误判 */
    chunked = strstr(s_wx_raw, "chunked");
    if (chunked != NULL && chunked < hdr_end)
        return wx_dechunk(hdr_end + 4, body, cap);

    len -= (size_t)(hdr_end + 4 - s_wx_raw);
    if (len >= cap)
        len = cap - 1;
    memcpy(body, hdr_end + 4, len);
    body[len] = '\0';
    return (int)len;
}

/* 取一个字符串字段，取不到就留空 */
static void wx_str(char *dst, size_t cap, const cJSON *obj, const char *key)
{
    const cJSON *it;

    dst[0] = '\0';

    /* 老版 GetObjectItem 不判 NULL，父节点为空会直接解引用崩掉，这里先挡一道 */
    if (obj == NULL)
        return;

    it = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsString(it) && it->valuestring != NULL)
        snprintf(dst, cap, "%s", it->valuestring);
}

/*
 * 温度字段清理：接口给的是 "高温 23℃" / "低温 18℃"。
 * 去掉中文前缀，再丢掉 "℃" 后缀 —— ℃(U+2103) 不在我们裁的中文字库里，
 * 画出来是空白，统一改成 "°C" 由界面自己拼（° 走 montserrat 的 fallback）。
 */
static void wx_temp_field(char *dst, size_t cap, const cJSON *obj, const char *key)
{
    const cJSON *it;
    const char *p;
    size_t n = 0;

    dst[0] = '\0';

    if (obj == NULL)
        return;

    it = cJSON_GetObjectItem(obj, key);
    if (!cJSON_IsString(it) || it->valuestring == NULL)
        return;

    p = it->valuestring;
    {
        const char *sp = strchr(p, ' ');
        if (sp != NULL)
            p = sp + 1;
    }

    while (*p != '\0' && n + 1 < cap)
    {
        if (strncmp(p, "℃", 3) == 0 || strncmp(p, "°C", 2) == 0)
            break;
        dst[n++] = *p++;
    }
    dst[n] = '\0';
}

/* air 给的是 AQI 数值（比如 "134"），直接画成"空气质量 134"太生硬，
   按国标分级转成文字，和车机的显示气质更搭。 */
static void wx_air_level(char *dst, size_t cap, const cJSON *obj, const char *key)
{
    const cJSON *it;
    int v;

    dst[0] = '\0';

    if (obj == NULL)
        return;

    it = cJSON_GetObjectItem(obj, key);
    if (!cJSON_IsString(it) || it->valuestring == NULL)
        return;

    v = atoi(it->valuestring);
    if (v <= 50)
        snprintf(dst, cap, "优");
    else if (v <= 100)
        snprintf(dst, cap, "良");
    else if (v <= 150)
        snprintf(dst, cap, "轻度污染");
    else if (v <= 200)
        snprintf(dst, cap, "中度污染");
    else if (v <= 300)
        snprintf(dst, cap, "重度污染");
    else
        snprintf(dst, cap, "严重污染");
}

/* 解析 free/day：整个响应就是一个扁平对象，没有 success/result 外壳 */
static bool wx_parse_today(const char *json, wx_data_t *d)
{
    cJSON *root = cJSON_Parse(json);
    const cJSON *err;
    bool ok;

    if (root == NULL)
    {
        printf("[weather] JSON 解析失败（响应可能被截断）\n");
        return false;
    }

    /* 老版 cJSON 的 Get 函数不判 NULL（直接解引用 object->child），
       所以必须先确认父节点是对象，再往下取，否则返回体异常时会空指针崩溃。 */
    ok = cJSON_IsObject(root) &&
         cJSON_IsString(cJSON_GetObjectItem(root, "city"));

    memset(d, 0, sizeof(*d));

    if (!ok)
    {
        /* 失败时服务端给的是 {"errcode":100,"errmsg":"appsecret错误01"}，
           把这两个原样打出来，一眼就知道是 key 错还是额度问题。 */
        err = cJSON_GetObjectItem(root, "errcode");
        if (cJSON_IsNumber(err))
        {
            const cJSON *msg = cJSON_GetObjectItem(root, "errmsg");
            printf("[weather] 接口返回失败（errcode=%d，errmsg=%s，当前城市码 %s）\n",
                   err->valueint,
                   (cJSON_IsString(msg) && msg->valuestring != NULL) ? msg->valuestring : "?",
                   s_city_code);
        }
        else
        {
            printf("[weather] 返回结构不是预期的天气格式\n");
        }

        cJSON_Delete(root);
        return false;
    }

    wx_str(d->city, sizeof(d->city), root, "city");
    wx_str(d->upd, sizeof(d->upd), root, "update_time");
    wx_str(d->hum, sizeof(d->hum), root, "humidity");
    wx_air_level(d->quality, sizeof(d->quality), root, "air");

    /* wea 是今天的天气文字：晴 / 多云 / 小雨 */
    wx_str(d->desc, sizeof(d->desc), root, "wea");

    /* tem 是实况温度，接口给 "10.5" 这种带小数的，界面上取整更清爽 */
    wx_temp_field(d->temp, sizeof(d->temp), root, "tem");
    {
        char *dot = strchr(d->temp, '.');
        if (dot != NULL)
            *dot = '\0';
    }

    {
        char win[24], winp[16];

        wx_str(win, sizeof(win), root, "win");
        wx_str(winp, sizeof(winp), root, "win_speed");
        snprintf(d->wind, sizeof(d->wind), "%s %s", win, winp);
    }

    wx_temp_field(d->t_high, sizeof(d->t_high), root, "tem_day");
    wx_temp_field(d->t_low,  sizeof(d->t_low),  root, "tem_night");

    cJSON_Delete(root);

    if (d->city[0] == '\0' || d->temp[0] == '\0' || d->desc[0] == '\0')
    {
        printf("[weather] 关键字段缺失\n");
        return false;
    }
    return true;
}

/* 解析 free/week：{"data":[7 个对象]}，[0] 今天、[1] 明天 */
static void wx_parse_future(const char *json, wx_data_t *d)
{
    cJSON *root = cJSON_Parse(json);
    const cJSON *arr, *f1;
    char wtype[24], date[24];

    if (root == NULL)
        return;

    arr = cJSON_GetObjectItem(root, "data");
    f1  = cJSON_IsArray(arr) ? cJSON_GetArrayItem(arr, 1) : NULL;

    if (!cJSON_IsObject(f1))
    {
        cJSON_Delete(root);
        return;
    }

    /* 这个接口没有 week 字段，只有 date（2026-12-03），
       界面上只留月-日那一段，省得把年份也塞进去。 */
    wx_str(wtype, sizeof(wtype), f1, "wea");
    wx_str(date, sizeof(date), f1, "date");
    snprintf(d->m_desc, sizeof(d->m_desc), "%s %s",
             wtype, (strlen(date) >= 10) ? date + 5 : date);

    wx_temp_field(d->m_high, sizeof(d->m_high), f1, "tem_day");
    wx_temp_field(d->m_low,  sizeof(d->m_low),  f1, "tem_night");

    cJSON_Delete(root);
}/* 把最新数据画到界面上。只在 LVGL 线程里调用。 */
static void wx_ui_apply(void)
{
    wx_data_t d;
    int seq, state, cost;

    if (g_wx_temp == NULL)
        return;

    pthread_mutex_lock(&s_wx_mu);
    d     = s_wx_data;
    seq   = s_wx_seq;
    state = s_wx_state;
    cost  = s_wx_cost_ms;
    pthread_mutex_unlock(&s_wx_mu);

    if (seq == s_wx_ui_seq && state == s_wx_ui_state)
        return;
    s_wx_ui_seq = seq;
    s_wx_ui_state = state;

    if (g_wx_btn_txt != NULL)
        lv_label_set_text(g_wx_btn_txt, (state == WX_FETCHING) ? "刷新中" : "刷新");

    if (state == WX_FETCHING || state == WX_IDLE)
        return;

    if (state == WX_FAIL)
    {
        /* 失败时保留上一次的数据，只把时间戳位置换成提示，别让卡片变空 */
        lv_label_set_text(g_wx_upd, "刷新失败，点右上角重试");
        return;
    }

    lv_label_set_text(g_wx_city, d.city);
    lv_label_set_text(g_wx_temp, d.temp);
    /* 温度位数变了，标签宽度跟着变，°C 必须重新贴到新的右边缘上 */
    if (g_wx_temp_u != NULL)
        lv_obj_align_to(g_wx_temp_u, g_wx_temp, LV_ALIGN_OUT_RIGHT_TOP, 4, 6);
    lv_label_set_text(g_wx_desc, d.desc);
    lv_label_set_text_fmt(g_wx_air, "空气质量  %s", d.quality);
    lv_label_set_text_fmt(g_wx_hum, "湿度      %s", d.hum);
    lv_label_set_text_fmt(g_wx_wind, "风向风力  %s", d.wind);
    lv_label_set_text_fmt(g_wx_t_high, "最高  %s°C", d.t_high);
    lv_label_set_text_fmt(g_wx_t_low,  "最低  %s°C", d.t_low);
    lv_label_set_text_fmt(g_wx_t_tip,  "空气质量 %s", d.quality);
    lv_label_set_text_fmt(g_wx_m_high, "最高  %s°C", d.m_high);
    lv_label_set_text_fmt(g_wx_m_low,  "最低  %s°C", d.m_low);
    lv_label_set_text(g_wx_m_desc, d.m_desc);
    lv_label_set_text_fmt(g_wx_upd, "更新于 %s  %dms", d.upd, cost);

    if (g_notif_weather != NULL)
        lv_label_set_text_fmt(g_notif_weather, "天气  %s %s°C, %s",
                              d.city, d.temp, d.desc);
}

/* 后台线程：收到请求就去拉一次，结果写进共享结构 */
static void *wx_worker(void *arg)
{
    (void)arg;

    while (1)
    {
        wx_data_t d;
        struct timespec t0, t1;
        long cost = 0;
        bool ok;

        pthread_mutex_lock(&s_wx_mu);
        while (s_wx_run && s_wx_req == 0)
            pthread_cond_wait(&s_wx_cv, &s_wx_mu);
        if (!s_wx_run)
        {
            pthread_mutex_unlock(&s_wx_mu);
            break;
        }
        s_wx_req = 0;
        pthread_mutex_unlock(&s_wx_mu);

        memset(&d, 0, sizeof(d));
        clock_gettime(CLOCK_MONOTONIC, &t0);
        {
            char path[256];
            const char *code = (s_city_code[0] != '\0') ? s_city_code : WX_CITY_CODE_DEFAULT;

            snprintf(path, sizeof(path), WX_PATH_TODAY_FMT,
                     WX_API_APPID, WX_API_SECRET, code);
            ok = (wx_http_get(path, s_wx_body, sizeof(s_wx_body)) > 0) &&
                 wx_parse_today(s_wx_body, &d);

            /* 明日那栏单独再拉一次；拉失败不影响今天的数据 */
            if (ok)
            {
                snprintf(path, sizeof(path), WX_PATH_WEEK_FMT,
                         WX_API_APPID, WX_API_SECRET, code);
                if (wx_http_get(path, s_wx_body2, sizeof(s_wx_body2)) > 0)
                    wx_parse_future(s_wx_body2, &d);
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        cost = (t1.tv_sec - t0.tv_sec) * 1000L +
               (t1.tv_nsec - t0.tv_nsec) / 1000000L;

        if (!ok)
            printf("[weather] 刷新失败（耗时 %ldms）\n", cost);

        pthread_mutex_lock(&s_wx_mu);
        if (ok)
            s_wx_data = d;
        s_wx_state  = ok ? WX_OK : WX_FAIL;
        s_wx_cost_ms = (int)cost;
        s_wx_seq++;
        pthread_mutex_unlock(&s_wx_mu);
    }

    return NULL;
}

static bool wx_worker_start(void)
{
    if (s_wx_run)
        return true;

    s_wx_run = 1;
    if (pthread_create(&s_wx_tid, NULL, wx_worker, NULL) != 0)
    {
        s_wx_run = 0;
        printf("[weather] 后台线程创建失败，天气不会自动更新\n");
        return false;
    }
    return true;
}

/* 发起一次刷新。正在拉的时候直接忽略，避免连点排队 */
static void wx_request(void)
{
    if (!wx_worker_start())
        return;

    pthread_mutex_lock(&s_wx_mu);
    if (s_wx_state == WX_FETCHING)
    {
        pthread_mutex_unlock(&s_wx_mu);
        return;
    }
    s_wx_req   = 1;
    s_wx_state = WX_FETCHING;
    s_wx_seq++;
    pthread_cond_signal(&s_wx_cv);
    pthread_mutex_unlock(&s_wx_mu);

    s_wx_last_req = time(NULL);
}

static void wx_refresh_cb(lv_event_t *e)
{
    (void)e;
    wx_request();
}

static void wx_timer_cb(lv_timer_t *t)
{
    (void)t;

    wx_ui_apply();

    /* 正常 30 分钟拉一次；上次失败就 1 分钟重试一次 */
    if (s_wx_ui_state != WX_FETCHING)
    {
        time_t now = time(NULL);
        int interval = (s_wx_ui_state == WX_OK) ? WX_OK_REFRESH_S : WX_FAIL_RETRY_S;

        if (s_wx_last_req == 0 || (now - s_wx_last_req) >= interval)
            wx_request();
    }
}

static void notif_build(lv_obj_t *scr, int scr_w, int scr_h)
{
    g_notif_scrim = lv_obj_create(scr);
    lv_obj_set_pos(g_notif_scrim, 0, 0);
    lv_obj_set_size(g_notif_scrim, scr_w, scr_h);
    lv_obj_set_style_bg_color(g_notif_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(g_notif_scrim, LV_OPA_40, 0);
    lv_obj_set_style_border_width(g_notif_scrim, 0, 0);
    lv_obj_set_style_radius(g_notif_scrim, 0, 0);
    lv_obj_set_style_pad_all(g_notif_scrim, 0, 0);
    lv_obj_clear_flag(g_notif_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_notif_scrim, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(g_notif_scrim, notif_scrim_cb, LV_EVENT_CLICKED, NULL);

    g_notif_panel = lv_obj_create(g_notif_scrim);
    lv_obj_set_size(g_notif_panel, scr_w, NOTIF_H);
    lv_obj_set_pos(g_notif_panel, 0, -NOTIF_H);  /* 初始藏在屏幕上方外侧 */
    lv_obj_set_style_bg_color(g_notif_panel, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(g_notif_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_notif_panel, 0, 0);
    lv_obj_set_style_radius(g_notif_panel, 24, 0);
    lv_obj_set_style_pad_all(g_notif_panel, 24, 0);
    lv_obj_clear_flag(g_notif_panel, LV_OBJ_FLAG_SCROLLABLE);

    /* 大时间 + 日期 */
    g_notif_clock = ui_num_label(g_notif_panel, "--:--", &lv_font_montserrat_42, COLOR_TEXT);
    lv_obj_set_pos(g_notif_clock, 0, 0);

    g_notif_date = ui_cn_label(g_notif_panel, "--月--日", COLOR_TEXT_DIM);
    lv_obj_align_to(g_notif_date, g_notif_clock, LV_ALIGN_OUT_BOTTOM_LEFT, 2, 0);

    /*
     * 这一排只留音量条，铺满整宽。
     *
     * 原来这里有"通知"和"WiFi"两个快捷方块：
     *   通知那个只是占位，点了没有任何反应，留着只会让人去点；
     *   WiFi 挪到工具箱，和"自动亮度""性能监视器"这些放在一起更好找。
     *
     * 下拉栏现在只管两件最常用的事：音量（旋钮 ADC）和亮度（背光）。
     */
    int vol_w = scr_w - 48;
    lv_obj_t *vol = ui_sub_panel(g_notif_panel, 0, 100, vol_w, NOTIF_SW_H);

    lv_obj_t *v_ic = ui_num_label(vol, LV_SYMBOL_VOLUME_MAX, &lv_font_montserrat_28, COLOR_ACCENT);
    lv_obj_align(v_ic, LV_ALIGN_LEFT_MID, 0, 0);

    /* 面板内区高 56（80 - 上下各 12 内边距），12 高的条居中就是 y = 22 */
    g_vol_bar = ui_bar(vol, 36, 22, vol_w - 24 - 36 - 60, 12, g_vol_pct);

    g_vol_val = ui_num_label(vol, "50%", &lv_font_montserrat_14, COLOR_TEXT);
    lv_obj_align(g_vol_val, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_label_set_text_fmt(g_vol_val, "%d%%", g_vol_pct);

    /*
     * 亮度控制条：手动拖一下就直接改背光，同时让自动亮度退位，
     * 免得 500ms 后光线一变又把用户刚拖好的值覆盖回去。
     * 自动亮度在工具箱里有开关，两边共用同一个百分比。
     */
    lv_obj_t *bl = ui_sub_panel(g_notif_panel, 0, 196, scr_w - 48, 72);

    lv_obj_t *b_ic = ui_num_label(bl, LV_SYMBOL_IMAGE, &lv_font_montserrat_28, COLOR_ACCENT);
    lv_obj_align(b_ic, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *b_tx = ui_cn_label(bl, "亮度", COLOR_TEXT);
    lv_obj_align(b_tx, LV_ALIGN_LEFT_MID, 30, 0);

    /* 面板内区高 48（72 - 上下各 12 内边距），16 高的条居中就是 y = 16 */
    g_bl_slider = lv_slider_create(bl);
    lv_obj_set_pos(g_bl_slider, 76, 16);
    lv_obj_set_size(g_bl_slider, scr_w - 48 - 24 - 76 - 64, 16);
    lv_slider_set_range(g_bl_slider, 1, 100);
    lv_slider_set_value(g_bl_slider, g_bl_pct, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(g_bl_slider, COLOR_LINE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(g_bl_slider, COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(g_bl_slider, COLOR_ACCENT, LV_PART_KNOB);
    lv_obj_set_style_radius(g_bl_slider, 8, LV_PART_MAIN);
    lv_obj_set_style_radius(g_bl_slider, 8, LV_PART_INDICATOR);
    lv_obj_set_style_pad_all(g_bl_slider, 0, LV_PART_KNOB);
    lv_obj_add_event_cb(g_bl_slider, bl_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);

    g_bl_val = ui_num_label(bl, "100%", &lv_font_montserrat_14, COLOR_TEXT);
    lv_obj_align(g_bl_val, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_label_set_text_fmt(g_bl_val, "%d%%", g_bl_pct);

    /* 通知条目 */
    lv_obj_t *n1 = ui_sub_panel(g_notif_panel, 0, 280, scr_w - 48, 44);
    lv_obj_t *n1i = ui_num_label(n1, LV_SYMBOL_BELL, &lv_font_montserrat_14, COLOR_ACCENT);
    lv_obj_align(n1i, LV_ALIGN_LEFT_MID, 0, 0);
    /*
     * 天气那行要跟着真实数据变，所以存进 g_notif_weather，
     * 由 wx_ui_apply() 拿到新数据后改写；这里的文字只是没数据时的占位。
     */
    g_notif_weather = ui_cn_label(n1, "天气  今日多云 26°C, 适合出行", COLOR_TEXT);
    lv_obj_align(g_notif_weather, LV_ALIGN_LEFT_MID, 22, 0);

    lv_obj_t *n2 = ui_sub_panel(g_notif_panel, 0, 328, scr_w - 48, 44);
    lv_obj_t *n2i = ui_num_label(n2, LV_SYMBOL_HOME, &lv_font_montserrat_14, COLOR_ACCENT);
    lv_obj_align(n2i, LV_ALIGN_LEFT_MID, 0, 0);
    /* 这一行跟着车门锁状态变，由 door_apply_ui() 改写 */
    g_notif_sys = ui_cn_label(n2, "系统  车辆已锁，剩余油量 62%", COLOR_TEXT);
    lv_obj_align(g_notif_sys, LV_ALIGN_LEFT_MID, 22, 0);
}

/* ==================== 全局手势 ==================== */

/*
 * lvgl 的手势事件只发给"按下时那个对象"。要让它统一冒泡到 scr，
 * 需要给整棵子树打上 GESTURE_BUBBLE。注意 scr 自己不能打，
 * 否则会继续往父级冒泡到 NULL，手势事件就丢了。
 */
static void gesture_bubble_all(lv_obj_t *parent)
{
    uint32_t n = lv_obj_get_child_cnt(parent);
    for (uint32_t i = 0; i < n; i++)
    {
        lv_obj_t *c = lv_obj_get_child(parent, i);
        lv_obj_add_flag(c, LV_OBJ_FLAG_GESTURE_BUBBLE);
        gesture_bubble_all(c);
    }
}

static void scr_gesture_cb(lv_event_t *e)
{
    (void)e;

    lv_indev_t *indev = lv_indev_get_act();
    if (indev == NULL)
        return;

    lv_dir_t dir = lv_indev_get_gesture_dir(indev);

    if (dir == LV_DIR_BOTTOM)
    {
        /* 下拉：通知栏已开就忽略，否则先收工具箱，再拉通知栏 */
        if (g_notif_visible)
            return;

        if (g_tool_visible)
        {
            toolbox_show(false);
            return;
        }

        notif_show(true);
    }
    else if (dir == LV_DIR_TOP)
    {
        /* 上滑：先关浮层，都没有就回主页 */
        if (g_notif_visible)
        {
            notif_show(false);
            return;
        }

        if (g_tool_visible)
        {
            toolbox_show(false);
            return;
        }

        if (g_cur_page != CAR_PAGE_HOME)
            car_ui_switch(CAR_PAGE_HOME);
    }
}

/* ==================== 各页面内容 ==================== */

/*
 * 天气卡片内容（卡片宽 560）
 *
 * 所有标签都存进 g_wx_*，由 wx_ui_apply() 在拿到数据后统一刷新；
 * 这里只负责排版和占位文字。
 */
/* ==================== 城市选择面板 ==================== */

/*
 * 交互范式跟通知栏 / 工具箱一致：全屏半透明遮罩 + 中间一块卡片，
 * 区别是这里用"淡入淡出"而不是"侧滑"，因为它是模态选择框，
 * 侧滑更适合从边缘拉出来的抽屉。
 *
 * 布局（卡片 780x480，屏 1024x600 居中）：
 *   ┌──────────────────────────────────────────────┐
 *   │ 选择城市        点城市立即切换，数据马上重拉  [关闭] │
 *   │ ┌────────────┐  ┌────────────────────────────┐ │
 *   │ │ 省 34 个   │  │ 城市列表（按省过滤，可滚动） │ │
 *   │ │ 可滚动     │  │                            │ │
 *   │ └────────────┘  └────────────────────────────┘ │
 *   └──────────────────────────────────────────────┘
 */
#define CITY_PANEL_W   780
#define CITY_PANEL_H   480
#define CITY_PROV_W    296
#define CITY_ROW_H     40
#define CITY_GAP       6

static lv_obj_t *g_city_scrim;      /* 全屏遮罩 */
static lv_obj_t *g_city_panel;      /* 中间卡片 */
static lv_obj_t *g_city_list;       /* 右侧城市列表容器 */
static lv_obj_t *g_city_list_title; /* 右侧小标题：省名 + 城市个数 */
static lv_obj_t *g_prov_list;       /* 左侧省列表容器 */
static lv_obj_t *g_prov_btn[64];    /* 省按钮，用于刷选中态 */
static int       g_city_prov;       /* 当前选中的省下标 */
static bool      g_city_visible;

static void city_panel_show(bool show);
static void city_list_fill(int prov_idx);

/* 省按钮的选中态：选中的省用琥珀金底 + 白字 */
static void city_prov_refresh(void)
{
    int max = (int)(sizeof(g_prov_btn) / sizeof(g_prov_btn[0]));

    for (int k = 0; k < s_prov_count && k < max; k++)
    {
        lv_obj_t *b = g_prov_btn[k];
        if (b == NULL)
            continue;

        bool act = (k == g_city_prov);

        lv_obj_set_style_bg_color(b, act ? COLOR_ACCENT : COLOR_CARD, 0);

        lv_obj_t *l = lv_obj_get_child(b, 0);
        if (l != NULL)
            lv_obj_set_style_text_color(l, act ? lv_color_white() : COLOR_TEXT, 0);
    }
}

/* 点城市：改全局城市码 → 卡片标题先改成新名字 → 关面板 → 立刻重拉 */
static void city_item_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    if (idx < 0 || idx >= CITY_N)
        return;

    s_city_idx = idx;
    snprintf(s_city_code, sizeof(s_city_code), "%s", s_cities[idx].code);
    car_conf_set("city_code", s_cities[idx].code);   /* 记住，下次开机还用它 */
    if (g_wx_city != NULL)
        lv_label_set_text(g_wx_city, s_cities[idx].name);

    printf("[wx] 切换城市 -> %s (%s)\n", s_cities[idx].name, s_cities[idx].code);

    city_panel_show(false);
    wx_request();
}

/* 点省：只换右侧列表，不关面板 */
static void city_prov_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    if (idx < 0 || idx >= s_prov_count)
        return;

    g_city_prov = idx;
    city_prov_refresh();
    city_list_fill(idx);
}

/* 填右侧城市列表：先清空，再按当前省把城市逐个铺上去 */
static void city_list_fill(int prov_idx)
{
    if (g_city_list == NULL || prov_idx < 0 || prov_idx >= s_prov_count)
        return;

    lv_obj_clean(g_city_list);

    int from = s_prov_start[prov_idx];
    int to   = (prov_idx + 1 < s_prov_count) ? s_prov_start[prov_idx + 1] : CITY_N;

    if (g_city_list_title != NULL)
        lv_label_set_text_fmt(g_city_list_title, "%s · %d 个城市", s_cities[from].prov, to - from);

    for (int i = from; i < to; i++)
    {
        bool act = (i == s_city_idx);

        lv_obj_t *b = lv_obj_create(g_city_list);
        lv_obj_set_pos(b, 0, (i - from) * (CITY_ROW_H + CITY_GAP));
        lv_obj_set_size(b, LV_PCT(100), CITY_ROW_H);
        lv_obj_set_style_bg_color(b, act ? COLOR_ACCENT : COLOR_CARD, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(b, 10, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *l = ui_cn_label(b, s_cities[i].name, act ? lv_color_white() : COLOR_TEXT);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 14, 0);
        lv_obj_add_flag(l, LV_OBJ_FLAG_EVENT_BUBBLE);

        lv_obj_add_event_cb(b, city_item_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }

    /* 换省后列表内容变了，旧的滚动位置可能超出新内容，回到顶部 */
    lv_obj_scroll_to_y(g_city_list, 0, LV_ANIM_OFF);
}

static void city_close_cb(lv_event_t *e)
{
    (void)e;
    city_panel_show(false);
}

/* 只有点在遮罩本体（不是卡片上）才关闭 */
static void city_scrim_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != g_city_scrim)
        return;

    city_panel_show(false);
}

/* 整块淡入淡出：动的是对象 opa，比逐个子对象改色省事得多 */
static void city_opa_anim_cb(void *var, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

static void city_hide_ready(lv_anim_t *a)
{
    (void)a;

    if (!g_city_visible && g_city_scrim != NULL)
        lv_obj_add_flag(g_city_scrim, LV_OBJ_FLAG_HIDDEN);
}

static void city_fade(lv_obj_t *o, int from, int to, lv_anim_ready_cb_t ready)
{
    lv_anim_t a;

    lv_anim_init(&a);
    lv_anim_set_var(&a, o);
    lv_anim_set_exec_cb(&a, city_opa_anim_cb);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_time(&a, 180);
    lv_anim_set_values(&a, from, to);

    if (ready != NULL)
        lv_anim_set_ready_cb(&a, ready);

    lv_anim_start(&a);
}

static void city_panel_show(bool show)
{
    if (g_city_panel == NULL)
        return;

    g_city_visible = show;

    if (show)
    {
        /* 打开时先定位到当前城市所在的省，不然 34 个省里找不到自己 */
        if (s_city_idx >= 0)
        {
            int k = 0;

            for (int i = 0; i < s_prov_count; i++)
                if (s_city_idx >= s_prov_start[i])
                    k = i;

            g_city_prov = k;
        }

        city_prov_refresh();
        city_list_fill(g_city_prov);

        lv_obj_clear_flag(g_city_scrim, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_city_scrim);

        lv_obj_update_layout(g_city_scrim);

        /* 把当前省、当前城市滚进可视区 */
        if (g_prov_list != NULL && g_city_prov < (int)(sizeof(g_prov_btn) / sizeof(g_prov_btn[0]))
            && g_prov_btn[g_city_prov] != NULL)
            lv_obj_scroll_to_view(g_prov_btn[g_city_prov], LV_ANIM_OFF);

        if (g_city_list != NULL && s_city_idx >= 0)
        {
            int rel = s_city_idx - s_prov_start[g_city_prov];

            if (rel >= 0 && rel < (int)lv_obj_get_child_cnt(g_city_list))
                lv_obj_scroll_to_view(lv_obj_get_child(g_city_list, rel), LV_ANIM_OFF);
        }

        city_fade(g_city_scrim, 0, 255, NULL);
        city_fade(g_city_panel, 0, 255, NULL);
    }
    else
    {
        city_fade(g_city_scrim, 255, 0, city_hide_ready);
        city_fade(g_city_panel, 255, 0, NULL);
    }
}

/* 天气卡片上的"城市名 + 切换"整块可点 */
static void city_open_cb(lv_event_t *e)
{
    (void)e;
    city_panel_show(true);
}

static void city_panel_build(lv_obj_t *scr, int scr_w, int scr_h)
{
    city_table_init();
    wx_city_init();

    /* 遮罩 */
    g_city_scrim = lv_obj_create(scr);
    lv_obj_set_pos(g_city_scrim, 0, 0);
    lv_obj_set_size(g_city_scrim, scr_w, scr_h);
    lv_obj_set_style_bg_color(g_city_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(g_city_scrim, LV_OPA_40, 0);
    lv_obj_set_style_border_width(g_city_scrim, 0, 0);
    lv_obj_set_style_radius(g_city_scrim, 0, 0);
    lv_obj_set_style_pad_all(g_city_scrim, 0, 0);
    lv_obj_clear_flag(g_city_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_city_scrim, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(g_city_scrim, city_scrim_cb, LV_EVENT_CLICKED, NULL);

    /* 卡片 */
    g_city_panel = lv_obj_create(g_city_scrim);
    lv_obj_set_size(g_city_panel, CITY_PANEL_W, CITY_PANEL_H);
    lv_obj_center(g_city_panel);
    lv_obj_set_style_bg_color(g_city_panel, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(g_city_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_city_panel, 22, 0);
    lv_obj_set_style_border_width(g_city_panel, 0, 0);
    lv_obj_set_style_pad_all(g_city_panel, 20, 0);
    lv_obj_clear_flag(g_city_panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = ui_cn_label(g_city_panel, "选择城市", COLOR_TEXT);
    lv_obj_set_pos(title, 0, 0);

    lv_obj_t *hint = ui_cn_label(g_city_panel, "点城市立即切换，数据马上重拉", COLOR_TEXT_DIM);
    lv_obj_align_to(hint, title, LV_ALIGN_OUT_RIGHT_MID, 12, 0);

    /* 别叫 close —— 会和 POSIX 的 close() 撞名，-Wshadow 会报警 */
    lv_obj_t *close_btn = lv_obj_create(g_city_panel);
    lv_obj_set_size(close_btn, 64, 32);
    lv_obj_align(close_btn, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(close_btn, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(close_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(close_btn, 16, 0);
    lv_obj_set_style_border_width(close_btn, 0, 0);
    lv_obj_set_style_pad_all(close_btn, 0, 0);
    lv_obj_clear_flag(close_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(close_btn, city_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *cl = ui_cn_label(close_btn, "关闭", COLOR_TEXT_DIM);
    lv_obj_center(cl);
    lv_obj_add_flag(cl, LV_OBJ_FLAG_EVENT_BUBBLE);

    /* 左侧省列表 */
    g_prov_list = lv_obj_create(g_city_panel);
    lv_obj_set_pos(g_prov_list, 0, 44);
    lv_obj_set_size(g_prov_list, CITY_PROV_W, CITY_PANEL_H - 40 - 44);
    lv_obj_set_style_bg_color(g_prov_list, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(g_prov_list, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_prov_list, 14, 0);
    lv_obj_set_style_border_width(g_prov_list, 0, 0);
    lv_obj_set_style_pad_all(g_prov_list, 8, 0);
    lv_obj_set_scroll_dir(g_prov_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_prov_list, LV_SCROLLBAR_MODE_AUTO);

    for (int k = 0; k < s_prov_count; k++)
    {
        lv_obj_t *b = lv_obj_create(g_prov_list);
        lv_obj_set_pos(b, 0, k * (CITY_ROW_H + CITY_GAP));
        lv_obj_set_size(b, LV_PCT(100), CITY_ROW_H);
        lv_obj_set_style_bg_color(b, COLOR_CARD, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(b, 10, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_set_style_pad_all(b, 0, 0);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *l = ui_cn_label(b, s_cities[s_prov_start[k]].prov, COLOR_TEXT);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 14, 0);
        lv_obj_add_flag(l, LV_OBJ_FLAG_EVENT_BUBBLE);

        lv_obj_add_event_cb(b, city_prov_cb, LV_EVENT_CLICKED, (void *)(intptr_t)k);

        if (k < (int)(sizeof(g_prov_btn) / sizeof(g_prov_btn[0])))
            g_prov_btn[k] = b;
    }

    /* 右侧城市列表 */
    g_city_list_title = ui_cn_label(g_city_panel, "", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_city_list_title, CITY_PROV_W + 16, 44);

    g_city_list = lv_obj_create(g_city_panel);
    lv_obj_set_pos(g_city_list, CITY_PROV_W + 16, 76);
    lv_obj_set_size(g_city_list, CITY_PANEL_W - 40 - CITY_PROV_W - 16, CITY_PANEL_H - 40 - 76);
    lv_obj_set_style_bg_color(g_city_list, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(g_city_list, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_city_list, 14, 0);
    lv_obj_set_style_border_width(g_city_list, 0, 0);
    lv_obj_set_style_pad_all(g_city_list, 8, 0);
    lv_obj_set_scroll_dir(g_city_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_city_list, LV_SCROLLBAR_MODE_AUTO);

    city_prov_refresh();
}

static void home_weather_build(lv_obj_t *wx)
{
    /*
     * 城市名 + "切换"做成一个固定尺寸的可点区域。
     * 要是直接把点击绑在城市名标签上，名字从 2 字变 4 字（乌鲁木齐）时
     * 标签宽度会变，右边的"切换"就会跟着漂 —— 和 °C 是同一个坑。
     */
    lv_obj_t *city_box = lv_obj_create(wx);
    lv_obj_set_pos(city_box, 0, 0);
    lv_obj_set_size(city_box, 176, 22);
    lv_obj_set_style_bg_opa(city_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(city_box, 0, 0);
    lv_obj_set_style_pad_all(city_box, 0, 0);
    lv_obj_clear_flag(city_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(city_box, city_open_cb, LV_EVENT_CLICKED, NULL);

    g_wx_city = ui_cn_label(city_box, "深圳", COLOR_TEXT);
    lv_obj_align(g_wx_city, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_add_flag(g_wx_city, LV_OBJ_FLAG_EVENT_BUBBLE);

    lv_obj_t *chg = ui_cn_label(city_box, "切换", COLOR_ACCENT);
    lv_obj_align(chg, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_flag(chg, LV_OBJ_FLAG_EVENT_BUBBLE);

    /* 刷新按钮：右上角，点一下立刻重拉一次 */
    lv_obj_t *btn = lv_obj_create(wx);
    lv_obj_set_size(btn, 76, 32);
    lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(btn, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

    g_wx_btn_txt = ui_cn_label(btn, "刷新", COLOR_ACCENT);
    lv_obj_center(g_wx_btn_txt);
    /* 和 WiFi 方块同一个坑：文字要冒泡，否则点在字上没反应 */
    lv_obj_add_flag(g_wx_btn_txt, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(btn, wx_refresh_cb, LV_EVENT_CLICKED, NULL);

    /* 更新时间和耗时放按钮下面，不和城市挤同一行 */
    g_wx_upd = ui_cn_label(wx, "更新于 --:--", COLOR_TEXT_DIM);
    lv_obj_align(g_wx_upd, LV_ALIGN_TOP_RIGHT, 0, 40);

    /* 主温度：大号数字 + 右上角小号 °C，单位不跟着放大 */
    g_wx_temp = ui_num_label(wx, "--", &lv_font_montserrat_42, COLOR_TEXT);
    lv_obj_set_pos(g_wx_temp, 0, 28);

    /*
     * 单位挂在数字右边、贴着顶对齐，看起来像"24°C"一整个。
     * 注意：这里的偏移是相对数字标签的**右边缘**算的，
     * 数字位数一变（-- → -10）标签宽度就变，所以每次改文字都得重贴一次，
     * 见 wx_ui_apply() 里那句 lv_obj_align_to —— 不重贴就会压到数字上。
     */
    g_wx_temp_u = ui_num_label(wx, "°C", &lv_font_montserrat_14, COLOR_TEXT_DIM);
    lv_obj_align_to(g_wx_temp_u, g_wx_temp, LV_ALIGN_OUT_RIGHT_TOP, 4, 6);

    g_wx_desc = ui_cn_label(wx, "--", COLOR_ACCENT);
    lv_obj_set_pos(g_wx_desc, 0, 88);

    ui_hline(wx, 0, 122, 528);

    /*
     * 这个接口没有"体感温度"，这一行改成空气质量 ——
     * 宁可少一个字段，也不编一个假数字上去。
     */
    g_wx_air = ui_cn_label(wx, "空气质量  --", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_wx_air, 0, 142);

    g_wx_hum = ui_cn_label(wx, "湿度      --", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_wx_hum, 0, 176);

    g_wx_wind = ui_cn_label(wx, "风向风力  --", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_wx_wind, 0, 210);

    /* ---------- 今日（左） ---------- */
    lv_obj_t *p_today = ui_sub_panel(wx, 0, 250, 254, 134);

    lv_obj_t *t_title = ui_cn_label(p_today, "今日", COLOR_TEXT_DIM);
    lv_obj_set_pos(t_title, 0, 0);

    g_wx_t_high = ui_cn_label(p_today, "最高  --°C", COLOR_TEXT);
    lv_obj_set_pos(g_wx_t_high, 0, 28);

    g_wx_t_low = ui_cn_label(p_today, "最低  --°C", COLOR_TEXT);
    lv_obj_set_pos(g_wx_t_low, 0, 60);

    g_wx_t_tip = ui_cn_label(p_today, "空气质量 --", COLOR_ACCENT);
    lv_obj_set_pos(g_wx_t_tip, 0, 92);

    /* ---------- 明日（右） ---------- */
    lv_obj_t *p_tmr = ui_sub_panel(wx, 274, 250, 254, 134);

    lv_obj_t *m_title = ui_cn_label(p_tmr, "明日", COLOR_TEXT_DIM);
    lv_obj_set_pos(m_title, 0, 0);

    /* 和"今日"用同一套格式：最高 / 最低 各一行 */
    g_wx_m_high = ui_cn_label(p_tmr, "最高  --°C", COLOR_TEXT);
    lv_obj_set_pos(g_wx_m_high, 0, 28);

    g_wx_m_low = ui_cn_label(p_tmr, "最低  --°C", COLOR_TEXT);
    lv_obj_set_pos(g_wx_m_low, 0, 60);

    g_wx_m_desc = ui_cn_label(p_tmr, "--", COLOR_ACCENT);
    lv_obj_set_pos(g_wx_m_desc, 0, 92);
}

/*
 * ===== 车速显示 =====
 *
 * 车速是加速度计积分算出来的（见 mpu6050.c），不是 CAN 上读的，
 * 所以这里只负责"取数 → 刷文字"，200ms 一次，数字没变就不碰控件。
 */
static lv_obj_t *g_spd_val;    /* 大号车速数字 */
static lv_obj_t *g_spd_unit;   /* 右边的 km/h */

static void spd_timer_cb(lv_timer_t *t)
{
    /*
     * shown 用 -2 当"还没画过"的哨兵：
     *   -2 = 初始状态，-1 = 已显示 "--"（传感器没数据），>=0 = 显示的速度值。
     * 这样三种状态互不混淆，不会因为 0 和 -1 撞车而漏刷。
     */
    static int shown = -2;
    static lv_obj_t *shown_on;   /* shown 对应的那个 label，换界面后要作废 */
    char buf[16];
    int  v;

    (void)t;

    if (g_spd_val == NULL)
        return;

    /*
     * 主页一旦重建（换主题、重进主页），g_spd_val 就是一个全新的 label，
     * 初值是 "0"，但 shown 还留着上一轮的数值。这时若车速恰好没变，
     * 下面那句 "v == shown" 会直接 return，界面上就永远卡着 "0"。
     * 所以 label 一换，缓存立刻作废。
     */
    if (shown_on != g_spd_val)
    {
        shown_on = g_spd_val;
        shown = -2;
    }

    /*
     * 传感器还没起来（没找到设备 / 开机那 1 秒零点校准还没做完）时显示 "--"。
     * 以前这里是静默 return，仪表一直挂着 "0"，用户分不清是车速真为 0
     * 还是传感器压根没出数据 —— 调试时这一条信息很关键。
     */
    if (!mpu_accel_ok())
    {
        if (shown != -1)
        {
            shown = -1;
            lv_label_set_text(g_spd_val, "--");

            if (g_spd_unit != NULL)
                lv_obj_align_to(g_spd_unit, g_spd_val, LV_ALIGN_OUT_RIGHT_BOTTOM, 6, -6);
        }

        return;
    }

    v = (int)(mpu_accel_speed_kmh() + 0.5);

    if (v < 0)
        v = 0;
    else if (v > 999)
        v = 999;

    if (v == shown)
        return;

    shown = v;
    snprintf(buf, sizeof(buf), "%d", v);
    lv_label_set_text(g_spd_val, buf);

    /*
     * 数字宽度变了，单位要跟着重新贴一次。
     * 数字自己是 TOP_MID 对齐，变宽会自动重新居中，单位不会。
     */
    if (g_spd_unit != NULL)
        lv_obj_align_to(g_spd_unit, g_spd_val, LV_ALIGN_OUT_RIGHT_BOTTOM, 6, -6);
}

/*
 * 车辆卡片内容（卡片宽 392）
 *
 * 车速 / 水温 / 油量 / 车门状态，后面接 CAN / OBD 再刷新。
 */
static void home_vehicle_build(lv_obj_t *veh)
{
    /*
     * 车速：以数字本身为基准居中。
     *
     * 前面那版是把 "0 km/h" 整组居中，数字会被单位挤得偏左半个单位宽，
     * 看着像没对准卡片中线。这里改成数字自己占正中，单位挂右边。
     */
    g_spd_val = ui_num_label(veh, "0", &lv_font_montserrat_42, COLOR_TEXT);
    /*
     * 让数字在"卡片顶 → 第一条分隔线(y=104)"这一块里垂直居中：
     * 42 号字行高 46，(104 - 46) / 2 = 29，所以 y 给 29。
     * 原来给 4 太贴卡片上沿，看着像没放正。
     */
    lv_obj_align(g_spd_val, LV_ALIGN_TOP_MID, 0, 29);

    g_spd_unit = ui_num_label(veh, "km/h", &lv_font_montserrat_14, COLOR_TEXT_DIM);
    lv_obj_align_to(g_spd_unit, g_spd_val, LV_ALIGN_OUT_RIGHT_BOTTOM, 6, -6);

    ui_hline(veh, 0, 104, 360);

    /* 水温 */
    lv_obj_t *water_t = ui_cn_label(veh, "水温", COLOR_TEXT_DIM);
    lv_obj_set_pos(water_t, 0, 130);

    lv_obj_t *water_v = ui_cn_label(veh, "78°C", COLOR_TEXT);
    lv_obj_align(water_v, LV_ALIGN_TOP_RIGHT, 0, 130);

    ui_bar(veh, 0, 160, 360, 10, 78);

    /* 油量 */
    lv_obj_t *fuel_t = ui_cn_label(veh, "油量", COLOR_TEXT_DIM);
    lv_obj_set_pos(fuel_t, 0, 200);

    lv_obj_t *fuel_v = ui_cn_label(veh, "62 %", COLOR_TEXT);
    lv_obj_align(fuel_v, LV_ALIGN_TOP_RIGHT, 0, 200);

    ui_bar(veh, 0, 230, 360, 10, 62);

    ui_hline(veh, 0, 270, 360);

    /* 车门状态：点一下也能切换，按键没接上时的兜底入口 */
    lv_obj_t *door = ui_sub_panel(veh, 0, 296, 360, 56);
    lv_obj_add_flag(door, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(door, door_panel_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *door_t = ui_cn_label(door, "车门", COLOR_TEXT_DIM);
    lv_obj_align(door_t, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *door_v = ui_cn_label(door, "已锁", COLOR_ACCENT);
    lv_obj_align(door_v, LV_ALIGN_RIGHT_MID, 0, 0);

    /* 两个文字自己也是 clickable 的，打开冒泡才能把点击传回 door */
    lv_obj_add_flag(door_t, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(door_v, LV_OBJ_FLAG_EVENT_BUBBLE);

    g_door_val = door_v;
}

/*
 * 主页：按左舵车习惯布局 —— 车辆信息靠驾驶员一侧放左边，天气放右边。
 *
 * 横向预算（屏宽 1024）：
 *   左距 24 + 车辆 392 + 间距 24 + 天气 560 + 右距 24 = 1024
 */
static void page_home_build(lv_obj_t *page)
{
    /* 左侧：车辆信息 */
    lv_obj_t *veh = ui_card(page, 24, 24, 392, 424);
    home_vehicle_build(veh);

    /* 右侧：天气 */
    lv_obj_t *wx = ui_card(page, 440, 24, 560, 424);
    home_weather_build(wx);
}

/* ==================== 顶部状态栏 ==================== */

static void top_bar_build(lv_obj_t *scr, int scr_w)
{
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, scr_w, TOP_BAR_H);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    g_label_clock = ui_num_label(bar, "--:--", &lv_font_montserrat_28, COLOR_TEXT);
    lv_obj_set_pos(g_label_clock, 24, 12);

    g_label_date = ui_cn_label(bar, "--月--日", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_label_date, 110, 24);

    /*
     * 圆点用 LV_SYMBOL_BULLET(U+2022) 而不是 "●"(U+25CF)：
     * 中文裁字体里没有 U+25CF，fallback 的 montserrat_14 也没有，
     * 会报 "glyph dsc. not found" 然后那个点直接不画。
     * U+2022 在 montserrat_14 里有，fallback 一落就落到它。
     */
    lv_obj_t *net = ui_cn_label(bar, LV_SYMBOL_BULLET " 已连接", COLOR_ACCENT);
    lv_obj_align(net, LV_ALIGN_RIGHT_MID, -80, 0);

    /* 右上角齿轮：打开工具箱 */
    lv_obj_t *gear = lv_obj_create(bar);
    lv_obj_set_size(gear, 44, 40);
    lv_obj_align(gear, LV_ALIGN_RIGHT_MID, -20, 0);
    lv_obj_set_style_bg_color(gear, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(gear, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(gear, 1, 0);
    lv_obj_set_style_border_color(gear, COLOR_LINE, 0);
    lv_obj_set_style_radius(gear, 10, 0);
    lv_obj_set_style_pad_all(gear, 0, 0);
    lv_obj_clear_flag(gear, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(gear, tool_gear_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *gear_ico = ui_num_label(gear, LV_SYMBOL_SETTINGS, &lv_font_montserrat_28, COLOR_ACCENT);
    lv_obj_align(gear_ico, LV_ALIGN_CENTER, 0, 0);

    /* 长按状态栏，切换 FPS/CPU 与内存面板的显示 */
    lv_obj_add_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bar, top_bar_long_press_cb, LV_EVENT_LONG_PRESSED, NULL);
}

/* 每秒刷新一次时间 */
static void clock_timer_cb(lv_timer_t *t)
{
    (void)t;

    struct tm *tm_now = NULL;
    char buf[16];

    /*
     * 板子没有电池 RTC，开机 time(NULL) 是 1970 年。
     * wall_now 会把 HTTP Date 对出来的偏移和时区一起加上，
     * 对时之前显示的是 1970-01-01 08:00，对完之后立刻跳到真实时间。
     */
    wall_now(&tm_now);
    if (tm_now == NULL)
        return;
    snprintf(buf, sizeof(buf), "%02d:%02d", tm_now->tm_hour, tm_now->tm_min);
    lv_label_set_text(g_label_clock, buf);
    if (g_notif_clock != NULL)
        lv_label_set_text(g_notif_clock, buf);

    snprintf(buf, sizeof(buf), "%d月%d日", tm_now->tm_mon + 1, tm_now->tm_mday);
    lv_label_set_text(g_label_date, buf);
    if (g_notif_date != NULL)
        lv_label_set_text(g_notif_date, buf);

    if (s_time_synced)
    {
        static bool logged;

        if (!logged)
        {
            logged = true;
            printf("[time] 时钟已切换为网络时间（UTC%+d）\n", s_tz_off_h);
        }
    }
}

/* ==================== 底部标签栏 ==================== */

static void tab_event_cb(lv_event_t *e)
{
    int idx = (int)(lv_uintptr_t)lv_event_get_user_data(e);
    car_ui_switch((car_page_t)idx);
}

static void tab_bar_build(lv_obj_t *scr, int scr_w, int scr_h)
{
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_set_pos(bar, 0, scr_h - TAB_BAR_H);
    lv_obj_set_size(bar, scr_w, TAB_BAR_H);
    lv_obj_set_style_bg_color(bar, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_color(bar, COLOR_LINE, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    int item_w = scr_w / CAR_PAGE_COUNT;

    for (int i = 0; i < CAR_PAGE_COUNT; i++)
    {
        lv_obj_t *item = lv_obj_create(bar);
        lv_obj_set_pos(item, i * item_w, 0);
        lv_obj_set_size(item, item_w, TAB_BAR_H);
        lv_obj_set_style_bg_opa(item, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(item, 0, 0);
        lv_obj_set_style_pad_all(item, 0, 0);
        lv_obj_clear_flag(item, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(item, tab_event_cb, LV_EVENT_CLICKED, (void *)(lv_uintptr_t)i);

        g_tab_label[i] = ui_cn_label(item, g_tab_name[i], COLOR_TEXT_DIM);
        lv_obj_align(g_tab_label[i], LV_ALIGN_CENTER, 0, -4);

        /* 选中高亮条 */
        g_tab_high[i] = lv_obj_create(item);
        lv_obj_set_size(g_tab_high[i], 40, 3);
        lv_obj_align(g_tab_high[i], LV_ALIGN_BOTTOM_MID, 0, -8);
        lv_obj_set_style_bg_color(g_tab_high[i], COLOR_ACCENT, 0);
        lv_obj_set_style_bg_opa(g_tab_high[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(g_tab_high[i], 0, 0);
        lv_obj_set_style_radius(g_tab_high[i], 2, 0);
        lv_obj_clear_flag(g_tab_high[i], LV_OBJ_FLAG_SCROLLABLE);
    }
}

/* ==================== 页面切换与横滑 ==================== */

/* 刷新底部标签的选中态（文字颜色 + 高亮条） */
static void tab_highlight(int page)
{
    for (int i = 0; i < CAR_PAGE_COUNT; i++)
    {
        lv_obj_set_style_text_color(g_tab_label[i],
                                    (i == page) ? COLOR_ACCENT : COLOR_TEXT_DIM, 0);

        if (i == page)
            lv_obj_clear_flag(g_tab_high[i], LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(g_tab_high[i], LV_OBJ_FLAG_HIDDEN);
    }
}

/*
 * 手指横向滑动时，content 自己在滚，这里只负责反推"停在哪一页"，
 * 让底部标签跟着走，不用手指点标签也能切换。
 *
 * 用 SCROLL_END 而不是 SCROLL：SCROLL 在拖动和吸附动画的每一帧都会来，
 * 中途的中间值会让标签来回闪；SCROLL_END 只在滚动真正停下来时来一次。
 */
static void content_scroll_cb(lv_event_t *e)
{
    (void)e;
    if (g_content == NULL)
        return;

    int w = lv_disp_get_hor_res(NULL);
    if (w <= 0)
        return;

    /*
     * 反推"停在哪一页"：拿当前 scroll_x 和每页的布局 x 比距离，取最近的。
     * 不用 scroll_x / 屏宽 整除，是因为 flex 行可能有间距（见 car_ui_init 里的
     * pad_row / pad_column），页的真实起点是 i * (屏宽 + gap)，
     * 按屏宽整除页号越往后越容易算错，底部标签就会和实际页面对不上。
     * lv_obj_get_x 返回的是不受滚动影响的布局坐标（内部已扣掉父级 pad / border），
     * 和 scroll_x 是同一个坐标系，直接减就行。
     */
    int x = lv_obj_get_scroll_x(g_content);
    int page = 0;
    int best = 0x7FFFFFFF;
    for (int i = 0; i < CAR_PAGE_COUNT; i++)
    {
        if (g_page[i] == NULL)
            continue;
        int d = (int)lv_obj_get_x(g_page[i]) - x;
        if (d < 0)
            d = -d;
        if (d < best)
        {
            best = d;
            page = i;
        }
    }

    if (page != (int)g_cur_page)
    {
        g_cur_page = (car_page_t)page;
        tab_highlight(page);

        /*
         * 切到聊天页时补滚一次。
         * 页面在后台时布局算不准（容器还没分到真实高度），
         * 只有真正显示出来之后滚到底才是可靠的。
         * 效果就是"一进聊天页就在最新一条"，和微信一致。
         */
        if (page == CAR_PAGE_CHAT)
            chat_page_scroll_to_bottom();
    }
}

/* ==================== 对外接口 ==================== */

void car_ui_switch(car_page_t page)
{
    if (page >= CAR_PAGE_COUNT)
        return;

    g_cur_page = page;

    /*
     * 四页横排，切页 = 把 content 滚到对应页的偏移量，带动画。
     * 偏移直接取该页的布局 x，别再自己乘屏宽：
     * flex 行只要有间距，i * 屏宽 就比真实位置小 gap * i，
     * 点后面的标签时页面就停在偏右的位置（左边露出上一页的一条边）。
     */
    if (g_content != NULL && g_page[page] != NULL)
        lv_obj_scroll_to_x(g_content, lv_obj_get_x(g_page[page]), LV_ANIM_ON);

    tab_highlight((int)page);
}

lv_obj_t *car_ui_get_page(car_page_t page)
{
    if (page >= CAR_PAGE_COUNT)
        return NULL;
    return g_page[page];
}

car_page_t car_ui_current(void)
{
    return g_cur_page;
}

int car_ui_volume_get(void)
{
    return g_vol_pct;
}

void car_ui_init(void)
{
    printf("[car_ui] init start\n");

    lv_obj_t *scr = lv_scr_act();
    int scr_w = lv_disp_get_hor_res(NULL);
    int scr_h = lv_disp_get_ver_res(NULL);

    /* 屏幕底色 */
    lv_obj_set_style_bg_color(scr, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    ui_styles_init();

    /*
     * 内容区：四页横向 flex 排开，容器本身只有一屏大小，
     * 子页总宽四屏 => 溢出 => 可以横向滑动，滑动按页吸附。
     */
    int content_h = scr_h - TOP_BAR_H - TAB_BAR_H;

    g_content = lv_obj_create(scr);
    lv_obj_set_pos(g_content, 0, TOP_BAR_H);
    lv_obj_set_size(g_content, scr_w, content_h);
    lv_obj_set_style_bg_opa(g_content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_content, 0, 0);
    lv_obj_set_style_pad_all(g_content, 0, 0);
    /*
     * pad_all 只管上下左右四条边，管不到 flex 的"行/列间距"。
     * 主题给普通 lv_obj 挂的 card 样式里带 pad_row / pad_column，
     * flex 行布局会把它当成页与页之间的 gap 吃进去，
     * 于是每页真实 x = i * (屏宽 + gap)，而切页时按 i * 屏宽 算偏移，
     * 越靠后的页少滚 gap * i 像素 —— 就是切页后页面偏右、左边露一条缝的原因。
     * 这里显式清零，和 pinyin_ime.c / chat_page.c 里的写法保持一致。
     */
    lv_obj_set_style_pad_row(g_content, 0, 0);
    lv_obj_set_style_pad_column(g_content, 0, 0);
    lv_obj_set_flex_flow(g_content, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(g_content, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(g_content, LV_DIR_HOR);        /* 只允许横滑，竖滑留给手势 */
    lv_obj_set_scroll_snap_x(g_content, LV_SCROLL_SNAP_START);
    lv_obj_add_flag(g_content, LV_OBJ_FLAG_SCROLL_ONE);  /* 一次滑动只走一页 */
    lv_obj_set_scrollbar_mode(g_content, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(g_content, content_scroll_cb, LV_EVENT_SCROLL_END, NULL);

    for (int i = 0; i < CAR_PAGE_COUNT; i++)
        g_page[i] = ui_page(g_content, scr_w, content_h);

    page_home_build(g_page[CAR_PAGE_HOME]);
    chat_page_build(g_page[CAR_PAGE_CHAT]);
    contacts_page_build(g_page[CAR_PAGE_CONTACTS]);
    game_page_build(g_page[CAR_PAGE_GAME]);
    ai_page_build(g_page[CAR_PAGE_AI]);
    media_page_build(g_page[CAR_PAGE_MEDIA]);

    top_bar_build(scr, scr_w);
    tab_bar_build(scr, scr_w, scr_h);
    /* 工具箱先建，通知栏后建，通知栏压在最上面 */
    toolbox_build(scr, scr_w, scr_h);
    notif_build(scr, scr_w, scr_h);
    /* 城市选择面板最后建，保证盖在通知栏和工具箱之上 */
    city_panel_build(scr, scr_w, scr_h);

    /* 全局手势：下拉通知栏 / 上滑回主页 */
    lv_obj_add_event_cb(scr, scr_gesture_cb, LV_EVENT_GESTURE, NULL);

    /* 时区、背光、光线传感器、车门按键各探测一次 */
    tz_init();
    bl_probe();
    lux_probe();
    door_probe();
    door_apply_ui();

    /*
     * 加速度计：主页车速靠它积分，弹球的体感也共用这一个采样线程。
     * 找不到设备（PC 上跑模拟）就只是车速不动，不影响别的功能。
     */
    mpu_accel_init();
    lv_timer_create(spd_timer_cb, 200, NULL);

    /* 自动亮度每 500ms 跟着光线走一档 */
    lv_timer_create(bl_timer_cb, BL_PERIOD_MS, NULL);

    /* 车门按键 40ms 轮询一次，evdev 是非阻塞读，不占主线程 */
    lv_timer_create(door_key_poll_cb, DOOR_KEY_MS, NULL);

    /* 时钟每秒走一次 */
    clock_timer_cb(NULL);
    lv_timer_create(clock_timer_cb, 1000, NULL);

    /* 旋钮音量每 100ms 采一次，低通之后刷进度条 */
    lv_timer_create(vol_timer_cb, VOL_PERIOD_MS, NULL);

    /* WiFi 开关：后台线程负责跑脚本，主线程只每秒同步一次状态 */
    wifi_worker_start();
    lv_timer_create(wifi_timer_cb, WIFI_POLL_MS, NULL);
    wifi_ui_apply();

    /*
     * 天气：后台线程做 HTTP + cJSON 解析，主线程 500ms 比对版本号再刷文字。
     * 启动时先拉一次，之后由 wx_timer_cb 按 30 分钟 / 1 分钟节奏自己重试。
     */
    wx_worker_start();
    lv_timer_create(wx_timer_cb, WX_POLL_MS, NULL);
    wx_request();

    /*
     * 监视器：把显示驱动的 monitor_cb 接过来统计帧数，
     * 再把自建面板建出来（挂在系统层，压在所有页面之上）。
     */
    lv_disp_t *disp = lv_disp_get_default();
    if (disp != NULL && disp->driver != NULL)
        disp->driver->monitor_cb = mon_monitor_cb;

    monitor_apply();
    lv_timer_create(mon_timer_cb, 1000, NULL);

    car_ui_switch(g_cur_page);

    /* 所有对象都建完了，最后统一打开手势冒泡 */
    gesture_bubble_all(scr);
}