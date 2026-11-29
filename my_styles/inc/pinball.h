/*
 * 弹球物理核心（纯 C，不依赖 LVGL，也不碰网络）
 *
 * 坐标系是逻辑坐标：宽 1000、高 600，原点在左上角，y 向下增长。
 * 用逻辑坐标而不是像素，是为了让物理计算跟屏幕分辨率彻底解耦 ——
 * 界面层自己乘一个缩放系数就行，换屏、改窗口大小都不用动物理代码。
 * 还有一个好处：这份代码可以在 PC 上直接单测，不用上板子。
 */

#ifndef PINBALL_H
#define PINBALL_H

#include <stdbool.h>

#define PB_W            1000.0
#define PB_H            600.0
#define PB_BALL_R       10.0
#define PB_PADDLE_W     180.0
#define PB_PADDLE_H     14.0
#define PB_PADDLE_Y     560.0   /* 球拍上沿的 y */

#define PB_ROWS         4
#define PB_COLS         6
#define PB_BRICK_X0     40.0
#define PB_BRICK_Y0     70.0
#define PB_BRICK_W      150.0
#define PB_BRICK_H      34.0
#define PB_BRICK_GX     6.0
#define PB_BRICK_GY     8.0

/* pb_step 的返回值按位组合，界面层靠它决定放什么音效/闪什么颜色 */
#define PB_EV_WALL      0x01    /* 撞墙 */
#define PB_EV_PADDLE    0x02    /* 接到球 */
#define PB_EV_BRICK     0x04    /* 打掉一块砖 */
#define PB_EV_CLEAR     0x08    /* 清屏，进下一关 */
#define PB_EV_MISS      0x10    /* 漏球，掉一条命 */
#define PB_EV_OVER      0x20    /* 三条命用完，游戏结束 */

typedef struct
{
    double bx;      /* 球心 */
    double by;
    double vx;      /* 速度，逻辑单位/秒 */
    double vy;
    double px;      /* 球拍中心 x */
    double speed;   /* 当前球速（合速度恒定，只有方向在变） */

    int    score;
    int    lives;
    int    level;

    unsigned char brick[PB_ROWS][PB_COLS];  /* 1 = 还在，0 = 被打掉 */

    bool   live;    /* 球在场上飞 */
    bool   over;    /* 三条命用完 */
} pb_state_t;

/* 开新局：清空分数、补满砖块、球回到球拍上方 */
void pb_reset(pb_state_t *s);

/* 直接把球拍中心设到 x（触摸拖动用），自动夹在场地内 */
void pb_set_paddle(pb_state_t *s, double x);

/*
 * 推进一步，dt 单位是秒。返回 PB_EV_* 位掩码。
 *
 * 内部会把 dt 拆成不超过 4ms 的小步：
 * 一帧 20ms、球速 620，一帧球就走 12 个单位，
 * 直接按整帧算的话球会"穿过"薄砖块和球拍，看起来就是球漏过去了。
 * 拆成小步之后每一步位移只有 2.5 个单位，碰撞检测不会漏。
 */
int pb_step(pb_state_t *s, double dt);

/* 还剩几块砖 */
int pb_alive_bricks(const pb_state_t *s);

/* 取某块砖的逻辑矩形，界面层建控件时用 */
void pb_brick_rect(int row, int col, double *x, double *y, double *w, double *h);

#endif /* PINBALL_H */