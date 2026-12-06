#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

#include "lvgl/lvgl.h"

#include "game_ui_common.h"
#include "mpu6050.h"
#include "pinball.h"
#include "pinball_page.h"

/* ===== 布局：场地按 5:3 缩放，逻辑 1000x600 -> 像素 620x372 ===== */
#define FIELD_W         620
#define FIELD_H         372
#define FIELD_SCALE     0.62

#define CARD_FIELD_X    24
#define CARD_FIELD_Y    24
#define CARD_FIELD_W    (FIELD_W + GAME_CARD_PAD * 2)
#define CARD_FIELD_H    (FIELD_H + GAME_CARD_PAD * 2)

#define CARD_INFO_X     700
#define CARD_INFO_Y     24
#define CARD_INFO_W     300
#define CARD_INFO_H     CARD_FIELD_H

#define INFO_INNER_W    (CARD_INFO_W - GAME_CARD_PAD * 2)

#define BALL_PX         12
#define PADDLE_PX_H     10

/* 控制方式 */
#define MODE_SENSOR     0
#define MODE_TOUCH      1

/* 重力感应的死区与最大跟随速度（逻辑单位/秒） */
#define TILT_DEAD       0.06
#define PADDLE_MAX_V    2400.0

/* 四行砖块的颜色，暖冷交错，跟车机的米色调不打架 */
static const uint32_t s_row_color[PB_ROWS] = {
    0xD8B07A, 0xC08A3E, 0x9FB0A6, 0x8FA8B4
};

/* ===== 控件 ===== */
static lv_obj_t *g_root;
static lv_obj_t *g_field;
static lv_obj_t *g_ball;
static lv_obj_t *g_paddle;
static lv_obj_t *g_brick[PB_ROWS * PB_COLS];

static lv_obj_t *g_status;
static lv_obj_t *g_score;
static lv_obj_t *g_meta;
static lv_obj_t *g_mode_btn[2];
static lv_obj_t *g_mode_lbl[2];

/* ===== 状态 ===== */
static pb_state_t     g_state;
static int            g_mode = MODE_TOUCH;
static unsigned char  g_brick_shown[PB_ROWS][PB_COLS];
static uint32_t       g_last_tick;

/* 前向声明：构建函数里就要挂回调，回调又用到下面的静态函数 */
static void mode_cb(lv_event_t *e);
static void field_press_cb(lv_event_t *e);
static void scroll_host_lock(bool lock);
static void restart_cb(lv_event_t *e);
static void status_refresh(void);
static void labels_refresh(void);
static void mode_refresh(void);
static void field_draw(void);

/* 逻辑坐标 -> 像素。用乘系数而不是除法，位置不会差一个像素来回抖 */
static int pin_px(double v)
{
    return (int)(v * FIELD_SCALE + 0.5);
}

/* ==================== 场地 ==================== */

static void brick_sync(void)
{
    int r, c;

    for (r = 0; r < PB_ROWS; r++)
    {
        for (c = 0; c < PB_COLS; c++)
        {
            int idx = r * PB_COLS + c;
            bool now = g_state.brick[r][c] != 0;

            if (now == (g_brick_shown[r][c] != 0))
                continue;

            g_brick_shown[r][c] = now ? 1 : 0;

            if (now)
                lv_obj_clear_flag(g_brick[idx], LV_OBJ_FLAG_HIDDEN);
            else
                lv_obj_add_flag(g_brick[idx], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void build_field(lv_obj_t *card)
{
    int r, c;

    g_field = lv_obj_create(card);
    lv_obj_set_pos(g_field, GAME_CARD_PAD, GAME_CARD_PAD);
    lv_obj_set_size(g_field, FIELD_W, FIELD_H);
    lv_obj_set_style_bg_color(g_field, GAME_COLOR_CELL, 0);
    lv_obj_set_style_bg_opa(g_field, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_field, 12, 0);
    lv_obj_set_style_border_width(g_field, 1, 0);
    lv_obj_set_style_border_color(g_field, GAME_COLOR_LINE, 0);
    lv_obj_set_style_pad_all(g_field, 0, 0);
    lv_obj_clear_flag(g_field, LV_OBJ_FLAG_SCROLLABLE);
    /* 场地上的一切手势都停在这里，不许冒泡给屏幕（否则拖球拍顺手一划就回主页了） */
    lv_obj_clear_flag(g_field, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(g_field, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_field, field_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(g_field, field_press_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(g_field, field_press_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(g_field, field_press_cb, LV_EVENT_PRESS_LOST, NULL);

    for (r = 0; r < PB_ROWS; r++)
    {
        for (c = 0; c < PB_COLS; c++)
        {
            double x, y, w, h;
            int idx = r * PB_COLS + c;
            lv_obj_t *b;

            pb_brick_rect(r, c, &x, &y, &w, &h);

            b = lv_obj_create(g_field);
            lv_obj_set_pos(b, pin_px(x), pin_px(y));
            lv_obj_set_size(b, pin_px(w), pin_px(h));
            lv_obj_set_style_radius(b, 4, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(s_row_color[r]), 0);
            lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(b, 0, 0);
            lv_obj_set_style_pad_all(b, 0, 0);
            lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);

            g_brick[idx] = b;
            g_brick_shown[r][c] = 1;
        }
    }

    g_ball = lv_obj_create(g_field);
    lv_obj_set_size(g_ball, BALL_PX, BALL_PX);
    lv_obj_set_style_radius(g_ball, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(g_ball, GAME_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(g_ball, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_ball, 0, 0);
    lv_obj_set_style_pad_all(g_ball, 0, 0);
    lv_obj_clear_flag(g_ball, LV_OBJ_FLAG_SCROLLABLE);

    g_paddle = lv_obj_create(g_field);
    lv_obj_set_size(g_paddle, pin_px(PB_PADDLE_W), PADDLE_PX_H);
    lv_obj_set_style_radius(g_paddle, PADDLE_PX_H / 2, 0);
    lv_obj_set_style_bg_color(g_paddle, GAME_COLOR_ACCENT, 0);
    lv_obj_set_style_bg_opa(g_paddle, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_paddle, 0, 0);
    lv_obj_set_style_pad_all(g_paddle, 0, 0);
    lv_obj_clear_flag(g_paddle, LV_OBJ_FLAG_SCROLLABLE);
}

/* 把物理状态画到屏幕上 */
static void field_draw(void)
{
    int bx = pin_px(g_state.bx) - BALL_PX / 2;
    int by = pin_px(g_state.by) - BALL_PX / 2;
    int pw = pin_px(PB_PADDLE_W);
    int px = pin_px(g_state.px) - pw / 2;

    lv_obj_set_pos(g_ball, bx, by);
    lv_obj_set_pos(g_paddle, px, pin_px(PB_PADDLE_Y));
    lv_obj_set_size(g_paddle, pw, PADDLE_PX_H);

    brick_sync();
}

/* ==================== 右侧信息卡 ==================== */

static void labels_refresh(void)
{
    char buf[96];

    snprintf(buf, sizeof(buf), "得分 %d", g_state.score);
    lv_label_set_text(g_score, buf);

    snprintf(buf, sizeof(buf), "生命 %d    第 %d 关    剩 %d 块",
             g_state.lives, g_state.level, pb_alive_bricks(&g_state));
    lv_label_set_text(g_meta, buf);
}

static void status_refresh(void)
{
    char buf[96];
    mpu_accel_t s;

    if (g_state.over)
    {
        lv_label_set_text(g_status, "游戏结束 - 点下面重新开始");
        lv_obj_set_style_text_color(g_status, GAME_COLOR_WARN, 0);
        return;
    }

    lv_obj_set_style_text_color(g_status, GAME_COLOR_TEXT_DIM, 0);

    if (g_mode == MODE_TOUCH)
    {
        lv_label_set_text(g_status, "触摸拖动球拍 - 在左边场地上滑");
        return;
    }

    if (mpu_accel_read(&s))
    {
        /*
         * 这里显示的是原始 g 值，答辩时指着屏幕就能讲：
         * 板子平放 X 接近 0，往右压 X 变大，往左压 X 变小，
         * 说明读到的确实是重力在各轴上的投影，不是角速度积分出来的。
         */
        snprintf(buf, sizeof(buf), "倾斜 X %+.2f  Y %+.2f", s.g_x, s.g_y);
        lv_label_set_text(g_status, buf);
    }
    else
    {
        lv_label_set_text(g_status, "传感器自动校准中 (约 1 秒)");
    }
}

static void mode_refresh(void)
{
    int i;

    for (i = 0; i < 2; i++)
    {
        bool on = (g_mode == i);

        lv_obj_set_style_bg_color(g_mode_btn[i],
                                  on ? GAME_COLOR_CELL_HL : GAME_COLOR_BG, 0);
        lv_obj_set_style_border_color(g_mode_btn[i],
                                      on ? GAME_COLOR_ACCENT : GAME_COLOR_LINE, 0);
        lv_obj_set_style_text_color(g_mode_lbl[i],
                                    on ? GAME_COLOR_ACCENT : GAME_COLOR_TEXT_DIM, 0);
    }
}

static void hints_build(lv_obj_t *panel)
{
    static const char *lines[4] = {
        "触摸：按住场地左右拖动",
        "感应：倾斜板子控制球拍",
        "清完砖块进入下一关",
        "漏球扣命，命用完结束",
    };
    int i;

    for (i = 0; i < 4; i++)
    {
        lv_obj_t *l = game_label(panel, lines[i], GAME_COLOR_TEXT_DIM);

        lv_obj_set_pos(l, 0, i * 26);
        lv_obj_set_width(l, INFO_INNER_W - 24);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    }
}

static void build_info(lv_obj_t *card)
{
    lv_obj_t *title;
    lv_obj_t *panel;
    lv_obj_t *btn;

    title = game_label(card, "弹球 Pinball", GAME_COLOR_TEXT);
    lv_obj_set_pos(title, 0, 0);

    g_mode_btn[0] = game_button(card, 0, 30, 130, 40, "重力感应", &g_mode_lbl[0]);
    g_mode_btn[1] = game_button(card, 138, 30, 130, 40, "触摸拖动", &g_mode_lbl[1]);

    lv_obj_add_event_cb(g_mode_btn[0], mode_cb, LV_EVENT_CLICKED, (void *)(intptr_t)MODE_SENSOR);
    lv_obj_add_event_cb(g_mode_btn[1], mode_cb, LV_EVENT_CLICKED, (void *)(intptr_t)MODE_TOUCH);

    g_status = game_label(card, "", GAME_COLOR_TEXT_DIM);
    lv_obj_set_pos(g_status, 0, 80);
    lv_obj_set_width(g_status, INFO_INNER_W);
    lv_label_set_long_mode(g_status, LV_LABEL_LONG_WRAP);

    game_hline(card, 0, 124, INFO_INNER_W);

    g_score = game_label(card, "得分 0", GAME_COLOR_TEXT);
    lv_obj_set_pos(g_score, 0, 136);

    g_meta = game_label(card, "", GAME_COLOR_TEXT_DIM);
    lv_obj_set_pos(g_meta, 0, 162);

    game_hline(card, 0, 190, INFO_INNER_W);

    panel = game_panel(card, 0, 202, INFO_INNER_W, 110);

    hints_build(panel);

    btn = game_button(card, 0, 322, INFO_INNER_W, 44, "重新开始", NULL);
    lv_obj_add_event_cb(btn, restart_cb, LV_EVENT_CLICKED, NULL);
}

/* ==================== 交互 ==================== */

static void mode_cb(lv_event_t *e)
{
    int m = (int)(intptr_t)lv_event_get_user_data(e);

    if (m == MODE_SENSOR)
    {
        /*
         * 传感器按需启动：默认走触摸，只有用户真去点"重力感应"才拉起采样线程。
         * 这颗 MPU6050 走 sysfs，50Hz 每帧要开三个文件读，不用的时候纯浪费 CPU。
         */
        if (!mpu_accel_init())
        {
            g_mode = MODE_TOUCH;
            mode_refresh();
            lv_label_set_text(g_status, "没找到加速度计 - 已用触摸拖动");
            return;
        }
    }
    else
    {
        /* 切回触摸就把采样线程关掉，不留后台空转 */
        mpu_accel_shutdown();
    }

    g_mode = m;
    mode_refresh();
    status_refresh();
}

static void field_press_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev;
    lv_point_t p;
    lv_area_t a;
    double lx;

    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST)
    {
        scroll_host_lock(false);
        return;
    }

    if (g_mode != MODE_TOUCH)
        return;

    /*
     * 手指按在场地上一拖，页面横向滚动容器会把这次拖动当成翻页手势，
     * 结果球拍没怎么动，整个页面先滑走了。
     * 所以在按下时把外层滚动临时关掉，松手再恢复 ——
     * 只动 scroll_dir，不碰 SCROLLABLE，页面不会跳回第一页。
     */
    if (code == LV_EVENT_PRESSED)
        scroll_host_lock(true);

    indev = lv_indev_get_act();

    if (indev == NULL)
        return;

    lv_indev_get_point(indev, &p);
    lv_obj_get_coords(g_field, &a);

    lx = (double)(p.x - a.x1) / FIELD_SCALE;

    pb_set_paddle(&g_state, lx);
}

static void restart_cb(lv_event_t *e)
{
    (void)e;

    pb_reset(&g_state);
    g_last_tick = lv_tick_get();

    labels_refresh();
    status_refresh();
    field_draw();
}

/* ==================== 每帧推进 ==================== */

/*
 * 找到承载所有页面的横向滚动容器：g_root(游戏页内层) -> 页面 -> 滚动容器。
 * 拖动球拍时临时把它的 scroll_dir 关掉，松手再恢复横向。
 */
static lv_obj_t *scroll_host(void)
{
    lv_obj_t *page;

    if (g_root == NULL)
        return NULL;

    page = lv_obj_get_parent(g_root);

    if (page == NULL)
        return NULL;

    return lv_obj_get_parent(page);
}

static void scroll_host_lock(bool lock)
{
    lv_obj_t *c = scroll_host();

    if (c == NULL)
        return;

    lv_obj_set_scroll_dir(c, lock ? LV_DIR_NONE : LV_DIR_HOR);
}

/*
 * 只在游戏页停在前台时推进物理。
 * 判断方法是看承载页面的横向滚动容器滚到哪了 ——
 * 这样无论是点标签栏切页还是手势横滑，都能自动暂停/恢复，
 * 不用往 car_ui.c 里加任何回调。
 */
static bool page_in_front(void)
{
    lv_obj_t *page;
    lv_obj_t *content;
    int sx, px;

    if (g_root == NULL)
        return true;

    page = lv_obj_get_parent(g_root);

    if (page == NULL)
        return true;

    content = lv_obj_get_parent(page);

    if (content == NULL)
        return true;

    sx = lv_obj_get_scroll_x(content);
    px = lv_obj_get_x(page);

    return abs(sx - px) < 200;
}

/*
 * 倾斜角 -> 球拍位置。
 *
 * 注意这里是"位置控制"而不是"速度控制"：
 * 倾角多大，球拍就停在哪 —— 因为加速度计量的是绝对角度，没有漂移，
 * 松开手板子回平，球拍自己就回中间，不会像用角速度积分那样越跑越偏。
 *
 * 两个细节：
 *   1. 死区：板子拿在手上不可能绝对水平，±0.06g 以内当没动，否则球拍会自己慢慢爬。
 *   2. 限速：传感器读数再稳也有毛刺，直接映射过去球拍会一跳一跳，
 *      所以给跟随速度设上限，看起来像手在推。
 */
static double paddle_from_tilt(double dt)
{
    double tilt = mpu_accel_tilt_steer();
    double half = PB_PADDLE_W / 2.0;
    double span = PB_W / 2.0 - half;
    double t;
    double target;
    double cur = g_state.px;
    double step;

    if (tilt > TILT_DEAD)
        t = (tilt - TILT_DEAD) / (1.0 - TILT_DEAD);
    else if (tilt < -TILT_DEAD)
        t = (tilt + TILT_DEAD) / (1.0 - TILT_DEAD);
    else
        t = 0.0;

    if (t > 1.0)
        t = 1.0;
    else if (t < -1.0)
        t = -1.0;

    target = PB_W / 2.0 + t * span;

    step = PADDLE_MAX_V * dt;

    if (target - cur > step)
        target = cur + step;
    else if (cur - target > step)
        target = cur - step;

    return target;
}

static void tick_cb(lv_timer_t *t)
{
    uint32_t now = lv_tick_get();
    double dt;
    double px;
    int ev;

    (void)t;

    dt = (double)(now - g_last_tick) / 1000.0;
    g_last_tick = now;

    if (!page_in_front())
        return;

    /* 切到井字棋时弹球这一层被隐藏，物理和绘制都不用跑 */
    if (g_root != NULL && lv_obj_has_flag(g_root, LV_OBJ_FLAG_HIDDEN))
        return;

    if (dt <= 0.0)
        return;

    if (dt > 0.1)
        dt = 0.1;

    /* ---- 控制源：传感器（切到触摸模式时由触摸事件直接改 g_state.px） ---- */
    if (g_mode == MODE_SENSOR && mpu_accel_ok())
    {
        px = paddle_from_tilt(dt);
        pb_set_paddle(&g_state, px);
    }

    ev = pb_step(&g_state, dt);

    field_draw();

    if (ev & (PB_EV_BRICK | PB_EV_CLEAR | PB_EV_MISS | PB_EV_OVER))
    {
        labels_refresh();
        status_refresh();
    }
}

static void info_timer_cb(lv_timer_t *t)
{
    (void)t;

    if (g_root != NULL && lv_obj_has_flag(g_root, LV_OBJ_FLAG_HIDDEN))
        return;

    status_refresh();
}

/* ==================== 入口 ==================== */

void pinball_page_build(lv_obj_t *parent)
{
    lv_obj_t *field_card;
    lv_obj_t *info_card;

    if (parent == NULL)
        return;

    game_ui_init();

    g_root = parent;

    pb_reset(&g_state);

    field_card = game_card(parent, CARD_FIELD_X, CARD_FIELD_Y, CARD_FIELD_W, CARD_FIELD_H);
    build_field(field_card);

    info_card = game_card(parent, CARD_INFO_X, CARD_INFO_Y, CARD_INFO_W, CARD_INFO_H);
    build_info(info_card);

    mode_refresh();
    labels_refresh();
    status_refresh();
    field_draw();

    /* 默认触摸模式；重力感应按需启动（见 mode_cb），不默认占 CPU */
    g_last_tick = lv_tick_get();

    lv_timer_create(tick_cb, 20, NULL);
    lv_timer_create(info_timer_cb, 200, NULL);
}