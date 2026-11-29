/*
 * AI 对话页实现（LVGL 8.2）
 *
 * 布局跟聊天页同构，三段：
 *   顶部：标题 + 状态 + 清空
 *   中间：对话流（左 AI、右 我，气泡 + 文字头像）
 *   底部：输入框 + 发送，点输入框弹拼音键盘
 *
 * 线程模型：本文件所有函数都只在 LVGL 主线程跑。
 * 网络在 ai_chat.c 的后台线程里，这里每 100ms 用 lv_timer 取一次结果，
 * 取到才画 —— 主线程从头到尾没有一次阻塞调用。
 */

#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>

#include "ai_page.h"
#include "ai_chat.h"
#include "car_ui.h"
#include "chat_user.h"
#include "chat_ui_common.h"
#include "board_notify.h"
#include "pinyin_ime.h"

LV_FONT_DECLARE(SourceHanSansCN_Light_14);

/* ===== 车机配色（与 car_ui.c 保持一致） ===== */
#define COLOR_CARD      lv_color_hex(0xFFFFFF)
#define COLOR_LINE      lv_color_hex(0xE3DED8)
#define COLOR_TEXT      lv_color_hex(0x2B2B2B)
#define COLOR_TEXT_DIM  lv_color_hex(0x8A8580)
#define COLOR_ACCENT    lv_color_hex(0xC08A3E)
#define COLOR_BUBBLE_AI lv_color_hex(0xF6EEDF)   /* AI 回答：淡琥珀 */
#define COLOR_BUBBLE_ME lv_color_hex(0xE8F0E4)   /* 我的提问：淡绿 */
#define COLOR_WARN      lv_color_hex(0xB05A4A)   /* 失败提示：暗红 */

#define AVATAR_SIZE     32
#define KB_HEIGHT       200
#define AI_AVATAR_COLOR 0xC08A3E

static lv_font_t  s_font_cn;
static lv_style_t st_cn;
static lv_style_t st_bubble;
static lv_style_t st_name;

static lv_obj_t *g_root;
static int       g_page_h;
static lv_obj_t *g_list;
static lv_obj_t *g_ta;
static lv_obj_t *g_status;
static lv_obj_t *g_send_btn;
static pinyin_ime_t *g_kb;
static bool      g_kb_visible;

/* 状态文字去重用：lv_label_set_text 每次都会重画，没必要一秒刷十遍 */
static char s_status_last[64];

/* ==================== 小工具 ==================== */

/* 当前时间 "HH:MM"，失败给空串 */
static void now_hm(char *out, int out_len)
{
    time_t t = time(NULL);
    struct tm *lt = localtime(&t);

    if (lt == NULL) {
        out[0] = '\0';
        return;
    }

    strftime(out, (size_t)out_len, "%H:%M", lt);
}

/* ==================== 气泡 ==================== */

static void add_line(bool mine, const char *text, const char *tm, int ms)
{
    lv_obj_t *row;
    lv_obj_t *bubble;
    lv_obj_t *name_lbl;
    lv_obj_t *lbl;
    int max_w;
    char name[96];
    const char *who;

    /*
     * 标点转换缓冲。放 static 而不是栈上：Makefile 带 -Wstack-usage=2048，
     * 2KB 的局部数组会直接触发警告。本文件只在 LVGL 主线程跑，不存在竞争。
     */
    static char s_conv[AI_TEXT_LEN + 8];

    if (g_list == NULL || text == NULL)
        return;

    /* 字库子集不含全角标点，显示前先降级成半角，否则那些标点直接不画 */
    chat_punct_halfwidth(text, s_conv, sizeof(s_conv));
    text = s_conv;

    who = mine ? chat_user_get()->nick : "AI 助手";

    if (tm != NULL && tm[0] != '\0') {
        if (ms > 0)
            snprintf(name, sizeof(name), "%s  %s  %.1fs", who, tm, ms / 1000.0);
        else
            snprintf(name, sizeof(name), "%s  %s", who, tm);
    } else {
        snprintf(name, sizeof(name), "%s", who);
    }

    max_w = (int)(lv_obj_get_width(g_list) * 0.72) - AVATAR_SIZE - 12;
    if (max_w < 80)
        max_w = 80;

    row = lv_obj_create(g_list);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row,
                          mine ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    /* 右对齐时头像在气泡右边，所以先建气泡再建头像 */
    if (!mine)
        chat_avatar_create(row, AVATAR_SIZE, "AI", AI_AVATAR_COLOR);

    bubble = lv_obj_create(row);
    lv_obj_add_style(bubble, &st_bubble, 0);
    lv_obj_set_style_bg_color(bubble, mine ? COLOR_BUBBLE_ME : COLOR_BUBBLE_AI, 0);
    lv_obj_set_width(bubble, LV_SIZE_CONTENT);
    lv_obj_set_height(bubble, LV_SIZE_CONTENT);
    lv_obj_clear_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(bubble, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(bubble, 4, 0);

    name_lbl = lv_label_create(bubble);
    lv_obj_add_style(name_lbl, &st_name, 0);
    lv_obj_set_style_text_color(name_lbl, COLOR_TEXT_DIM, 0);
    lv_label_set_text(name_lbl, name);

    lbl = lv_label_create(bubble);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, COLOR_TEXT, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_width(lbl, max_w, 0);
    lv_label_set_text(lbl, text);

    if (mine) {
        const chat_profile_t *me = chat_user_get();
        chat_avatar_create(row, AVATAR_SIZE, me->nick, me->color);
    }

    /* 先把布局算出来，再滚到底；否则滚的是旧内容高度 */
    lv_obj_update_layout(g_list);
    lv_obj_scroll_to_y(g_list, LV_COORD_MAX, LV_ANIM_OFF);
}

void ai_page_add_msg(bool mine, const char *text, const char *tm, int ms)
{
    add_line(mine, text, tm, ms);
}

void ai_page_add_system(const char *text)
{
    lv_obj_t *lbl;
    char buf[300];
    char conv[300];

    if (g_list == NULL || text == NULL || text[0] == '\0')
        return;

    chat_punct_halfwidth(text, conv, sizeof(conv));

    if (strncmp(conv, "***", 3) == 0)
        snprintf(buf, sizeof(buf), "%s", conv);
    else
        snprintf(buf, sizeof(buf), "*** %s ***", conv);

    lbl = lv_label_create(g_list);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, COLOR_TEXT_DIM, 0);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(lbl, buf);

    lv_obj_update_layout(g_list);
    lv_obj_scroll_to_y(g_list, LV_COORD_MAX, LV_ANIM_OFF);
}

void ai_page_set_status(const char *text)
{
    if (g_status == NULL || text == NULL)
        return;

    if (strcmp(s_status_last, text) == 0)
        return;

    snprintf(s_status_last, sizeof(s_status_last), "%s", text);
    lv_label_set_text(g_status, text);
}
/* ==================== 输入 / 键盘 ==================== */

static void ai_page_submit(void);

/*
 * 键盘弹出/收起时改根容器高度，让 flex 自己把列表压缩、输入区顶上来。
 * 跟聊天页同一套算法：算键盘顶边与页面顶边的差，而不是简单减固定高度 ——
 * 页面只占顶栏之下、标签栏之上，直接减键盘高度会多让出标签栏那一段。
 */
static void kb_show(bool show)
{
    if (g_kb == NULL || g_root == NULL)
        return;

    if (show) {
        lv_area_t a;
        int kb_top;
        int need;

        lv_obj_get_coords(g_root, &a);
        kb_top = lv_disp_get_ver_res(NULL) - pinyin_ime_total_height(g_kb);
        need   = kb_top - a.y1;

        if (need < 120 || need > g_page_h)
            need = g_page_h - pinyin_ime_total_height(g_kb);

        pinyin_ime_show(g_kb, true);
        lv_obj_set_height(g_root, need);
    } else {
        pinyin_ime_show(g_kb, false);
        lv_obj_set_height(g_root, g_page_h);
    }

    lv_obj_update_layout(g_root);

    if (g_list != NULL)
        lv_obj_scroll_to_y(g_list, LV_COORD_MAX, LV_ANIM_OFF);

    g_kb_visible = show;
}

static void kb_open(lv_obj_t *owner)
{
    if (owner == NULL || g_kb == NULL)
        return;

    pinyin_ime_set_textarea(g_kb, owner);
    kb_show(true);
}

/* 键盘上的"完成"：只收键盘，不提交（提交只走"发送"按钮） */
static void ime_ready_cb(void *user)
{
    (void)user;

    if (g_ta != NULL)
        lv_event_send(g_ta, LV_EVENT_DEFOCUSED, NULL);

    kb_show(false);
}

static void ta_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_FOCUSED) {
        kb_open(g_ta);
    } else if (code == LV_EVENT_CLICKED) {
        /* 收键盘后焦点已没，但 indev 的 last_pressed 还指着它，
         * 再点不会重发 FOCUSED，这里手动补一次 */
        if (!g_kb_visible)
            lv_event_send(g_ta, LV_EVENT_FOCUSED, NULL);
    } else if (code == LV_EVENT_DEFOCUSED) {
        kb_show(false);
    }
}

static void ai_page_submit(void)
{
    const char *txt;
    char tm[8];
    int r;

    if (g_ta == NULL)
        return;

    txt = lv_textarea_get_text(g_ta);
    if (txt == NULL || txt[0] == '\0')
        return;

    r = ai_chat_send(txt);

    if (r == -2) {
        ai_page_set_status("上一条还在回答，请稍等");
        return;
    }

    if (r == -3) {
        ai_page_add_system("AI 服务没起来，看启动日志");
        return;
    }

    if (r < 0)
        return;

    /* 受理了才清空输入框：没受理的话文字得留着，不然用户要重打 */
    now_hm(tm, sizeof(tm));
    ai_page_add_msg(true, txt, tm, 0);
    lv_textarea_set_text(g_ta, "");
    ai_page_set_status("思考中...");
}

static void send_btn_cb(lv_event_t *e)
{
    (void)e;
    ai_page_submit();
}

static void clear_btn_cb(lv_event_t *e)
{
    (void)e;

    ai_chat_clear();

    if (g_list != NULL)
        lv_obj_clean(g_list);

    ai_page_add_system("对话已清空");
    ai_page_set_status("空闲");
}

/* ==================== 定时器 ==================== */

/*
 * 每 100ms 取一次结果。
 * 为什么用轮询而不是让 worker 直接调界面：
 * LVGL 不是线程安全的，从别的线程碰控件随时可能崩；
 * 轮询把一个线程边界变成了明确的数据交接点。
 */
static void poll_timer_cb(lv_timer_t *t)
{
    ai_ev_t ev;
    char tm[8];

    (void)t;

    if (ai_chat_poll(&ev)) {
        now_hm(tm, sizeof(tm));

        if (ev.kind == AI_EV_REPLY) {
            ai_page_add_msg(false, ev.text, tm, ev.ms);
            ai_page_set_status("空闲");

            /* 回答到了也算"来消息"，顺手跑一轮流水灯 + 提示音 */
            board_notify_message();
        } else {
            ai_page_add_system(ev.detail);
            ai_page_set_status("上一轮失败了");
        }
    } else {
        ai_page_set_status(ai_chat_busy() ? "思考中..." : "空闲");
    }

    /*
     * 等回答期间把发送按钮置灰。
     * 光靠 ai_chat_send 返回 -2 弹一句提示也行，但按钮本身不变灰，
     * 用户会以为"点了没反应"，一直戳。
     */
    if (g_send_btn != NULL) {
        if (ai_chat_busy())
            lv_obj_add_state(g_send_btn, LV_STATE_DISABLED);
        else
            lv_obj_clear_state(g_send_btn, LV_STATE_DISABLED);
    }
}

/* 离开 AI 页时自动收键盘，免得它浮在别的页上 */
static void watch_timer_cb(lv_timer_t *t)
{
    (void)t;

    if (g_kb != NULL && g_kb_visible && car_ui_current() != CAR_PAGE_AI)
        kb_show(false);
}

/* ==================== 构建界面 ==================== */

void ai_page_build(lv_obj_t *parent)
{
    int w;
    int h;
    lv_obj_t *root;
    lv_obj_t *top;
    lv_obj_t *spacer;
    lv_obj_t *bottom;
    lv_obj_t *btn;
    lv_obj_t *btn_lbl;
    lv_obj_t *lbl;
    char info[160];
    const ai_cfg_t *cfg;

    if (parent == NULL)
        return;

    w = lv_obj_get_width(parent);
    h = lv_obj_get_height(parent);
    if (w <= 0)
        w = lv_disp_get_hor_res(NULL);
    if (h <= 0)
        h = lv_disp_get_ver_res(NULL);

    s_font_cn = SourceHanSansCN_Light_14;
    s_font_cn.fallback = &lv_font_montserrat_14;

    lv_style_init(&st_cn);
    lv_style_set_text_font(&st_cn, &s_font_cn);

    lv_style_init(&st_name);
    lv_style_set_text_font(&st_name, &s_font_cn);

    lv_style_init(&st_bubble);
    lv_style_set_bg_color(&st_bubble, COLOR_BUBBLE_AI);
    lv_style_set_bg_opa(&st_bubble, LV_OPA_COVER);
    lv_style_set_radius(&st_bubble, 14);
    lv_style_set_border_width(&st_bubble, 0);
    lv_style_set_pad_all(&st_bubble, 10);

    /* ---- 根容器：顶部 / 列表 / 输入区 ---- */
    root = lv_obj_create(parent);
    lv_obj_set_size(root, w, h);
    g_root = root;
    g_page_h = h;
    lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_pad_all(root, 16, 0);
    lv_obj_set_style_pad_row(root, 12, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(root, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    /* ---- 顶部：标题 + 状态 + 清空 ---- */
    top = lv_obj_create(root);
    lv_obj_set_width(top, LV_PCT(100));
    lv_obj_set_height(top, 32);
    lv_obj_set_style_bg_opa(top, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(top, 0, 0);
    lv_obj_set_style_pad_all(top, 0, 0);
    lv_obj_clear_flag(top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(top, 10, 0);

    lbl = lv_label_create(top);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, COLOR_TEXT, 0);
    lv_label_set_text(lbl, "AI 助手");

    /* 中间塞一个弹性空块，把状态和按钮推到右边 */
    spacer = lv_obj_create(top);
    lv_obj_set_size(spacer, 0, 0);
    lv_obj_set_flex_grow(spacer, 1);
    lv_obj_set_style_bg_opa(spacer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(spacer, 0, 0);
    lv_obj_clear_flag(spacer, LV_OBJ_FLAG_SCROLLABLE);

    g_status = lv_label_create(top);
    lv_obj_add_style(g_status, &st_cn, 0);
    lv_obj_set_style_text_color(g_status, COLOR_TEXT_DIM, 0);
    lv_label_set_text(g_status, "空闲");
    snprintf(s_status_last, sizeof(s_status_last), "空闲");

    btn = lv_btn_create(top);
    lv_obj_set_size(btn, 64, 26);
    lv_obj_set_style_bg_color(btn, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, COLOR_LINE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, clear_btn_cb, LV_EVENT_CLICKED, NULL);

    btn_lbl = lv_label_create(btn);
    lv_obj_add_style(btn_lbl, &st_cn, 0);
    lv_obj_set_style_text_color(btn_lbl, COLOR_ACCENT, 0);
    lv_label_set_text(btn_lbl, "清空");
    lv_obj_center(btn_lbl);

    /* ---- 中间：对话流 ---- */
    g_list = lv_obj_create(root);
    lv_obj_set_width(g_list, LV_PCT(100));
    lv_obj_set_flex_grow(g_list, 1);
    lv_obj_set_style_bg_color(g_list, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(g_list, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_list, 16, 0);
    lv_obj_set_style_border_width(g_list, 0, 0);
    lv_obj_set_style_pad_all(g_list, 12, 0);
    lv_obj_set_style_pad_row(g_list, 10, 0);
    lv_obj_set_flex_flow(g_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    /* ---- 底部：输入 + 发送 ---- */
    bottom = lv_obj_create(root);
    lv_obj_set_width(bottom, LV_PCT(100));
    lv_obj_set_height(bottom, 44);
    lv_obj_set_style_bg_opa(bottom, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bottom, 0, 0);
    lv_obj_set_style_pad_all(bottom, 0, 0);
    lv_obj_clear_flag(bottom, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(bottom, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bottom, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bottom, 10, 0);

    g_ta = lv_textarea_create(bottom);
    lv_obj_set_height(g_ta, 44);
    lv_obj_set_flex_grow(g_ta, 1);
    lv_textarea_set_one_line(g_ta, true);
    lv_textarea_set_placeholder_text(g_ta, "问点什么...");
    lv_obj_add_style(g_ta, &st_cn, 0);
    lv_obj_set_style_bg_color(g_ta, COLOR_CARD, 0);
    lv_obj_set_style_radius(g_ta, 12, 0);
    lv_obj_set_style_border_width(g_ta, 1, 0);
    lv_obj_set_style_border_color(g_ta, COLOR_LINE, 0);
    lv_obj_add_event_cb(g_ta, ta_event_cb, LV_EVENT_ALL, NULL);

    g_send_btn = lv_btn_create(bottom);
    lv_obj_set_size(g_send_btn, 88, 44);
    lv_obj_set_style_bg_color(g_send_btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(g_send_btn, 12, 0);
    lv_obj_set_style_shadow_width(g_send_btn, 0, 0);
    lv_obj_add_event_cb(g_send_btn, send_btn_cb, LV_EVENT_CLICKED, NULL);

    btn_lbl = lv_label_create(g_send_btn);
    lv_obj_add_style(btn_lbl, &st_cn, 0);
    lv_obj_set_style_text_color(btn_lbl, lv_color_white(), 0);
    lv_label_set_text(btn_lbl, "发送");
    lv_obj_center(btn_lbl);

    /* ---- 拼音键盘：挂系统层，浮在最上面，默认隐藏 ---- */
    g_kb = pinyin_ime_create(lv_layer_sys(), w, KB_HEIGHT);
    pinyin_ime_set_textarea(g_kb, g_ta);
    pinyin_ime_set_ready_cb(g_kb, ime_ready_cb, NULL);
    pinyin_ime_show(g_kb, false);

    /* ---- 定时器 ---- */
    lv_timer_create(poll_timer_cb, 100, NULL);
    lv_timer_create(watch_timer_cb, 200, NULL);

    /* ---- 开场提示：把当前接口打出来，连错了当场就能看出来 ---- */
    ai_page_add_system("你好，我是车机 AI 助手，可以问我天气、路线，或者随便聊聊");

    cfg = ai_chat_cfg();
    snprintf(info, sizeof(info), "接口 http://%s:%d%s  模型 %s",
             cfg->host, cfg->port, cfg->path, cfg->model);
    ai_page_add_system(info);
}