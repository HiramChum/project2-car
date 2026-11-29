/*
 * 弹球物理自测（不需要 LVGL，不需要板子）
 *
 * 编译运行：
 *   gcc -O2 -I my_styles/inc my_styles/src/pinball.c tools/pinball_selftest.c -lm -o pinball_selftest
 *   ./pinball_selftest
 *
 * 重点验三件事：
 *   1. 球永远出不了场地（碰撞没漏）
 *   2. 球拍能接住球（反弹方向对）
 *   3. 漏球 / 清屏 / 结束的状态迁移正确
 */

#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#include "pinball.h"

static int fails = 0;

static void check(int cond, const char *what)
{
    if (cond)
        printf("ok   %s\n", what);
    else
    {
        printf("FAIL %s\n", what);
        fails++;
    }
}

int main(void)
{
    pb_state_t s;
    int i;

    srand(12345);

    /* ---- 1. 初始状态 ---- */
    pb_reset(&s);
    check(s.lives == 3, "初始 3 条命");
    check(s.score == 0, "初始 0 分");
    check(s.level == 1, "初始第 1 关");
    check(pb_alive_bricks(&s) == PB_ROWS * PB_COLS, "砖块满 24 块");
    check(s.live == true && s.over == false, "球已发射，未结束");
    check(fabs(s.px - PB_W / 2.0) < 1e-9, "球拍居中");

    /* ---- 2. 球拍夹取边界 ---- */
    pb_set_paddle(&s, -500.0);
    check(fabs(s.px - PB_PADDLE_W / 2.0) < 1e-9, "球拍左边越界被夹住");
    pb_set_paddle(&s, 5000.0);
    check(fabs(s.px - (PB_W - PB_PADDLE_W / 2.0)) < 1e-9, "球拍右边越界被夹住");

    /* ---- 3. 球拍反弹 ---- */
    pb_reset(&s);
    s.px = 500.0;
    s.bx = 500.0;
    s.by = PB_PADDLE_Y - PB_BALL_R - 1.0;
    s.vx = 0.0;
    s.vy = 300.0;
    {
        int ev = pb_step(&s, 0.02);

        check((ev & PB_EV_PADDLE) != 0, "球打到球拍产生 PADDLE 事件");
        check(s.vy < 0.0, "球拍把球弹回去（vy 变负）");
        check(s.by < PB_PADDLE_Y, "球被顶到球拍上方");
    }

    /* ---- 4. 边缘击球产生横向速度 ---- */
    pb_reset(&s);
    s.px = 500.0;
    s.bx = 500.0 + PB_PADDLE_W / 2.0 - 5.0;
    s.by = PB_PADDLE_Y - PB_BALL_R - 1.0;
    s.vx = 0.0;
    s.vy = 300.0;
    pb_step(&s, 0.02);
    check(s.vx > 0.0, "打右边缘，球往右飞");

    /* ---- 5. 漏球掉命 ---- */
    pb_reset(&s);
    s.bx = 500.0;
    s.by = PB_H + 50.0;
    s.vx = 0.0;
    s.vy = 400.0;
    s.px = 100.0;   /* 球拍在很左边，接不到 */
    {
        int ev = pb_step(&s, 0.02);

        check((ev & PB_EV_MISS) != 0, "漏球产生 MISS 事件");
        check(s.lives == 2, "漏球后剩 2 条命");
        check(s.live == true, "还有命，球重新发出来");
    }

    /* ---- 6. 最后一条命漏掉就结束 ---- */
    pb_reset(&s);
    s.lives = 1;
    s.bx = 500.0;
    s.by = PB_H + 50.0;
    s.vy = 400.0;
    s.px = 100.0;
    {
        int ev = pb_step(&s, 0.02);

        check((ev & PB_EV_OVER) != 0, "最后一条命漏掉产生 OVER 事件");
        check(s.over == true && s.live == false, "游戏结束，球停住");
        check(s.lives == 0, "命数归零");
    }

    /* ---- 7. 清屏进下一关 ---- */
    pb_reset(&s);
    {
        int r, c;

        for (r = 0; r < PB_ROWS; r++)
            for (c = 0; c < PB_COLS; c++)
                s.brick[r][c] = 0;
    }
    {
        int ev = pb_step(&s, 0.02);

        check((ev & PB_EV_CLEAR) != 0, "砖块清空产生 CLEAR 事件");
        check(s.level == 2, "关卡进到 2");
        check(pb_alive_bricks(&s) == PB_ROWS * PB_COLS, "砖块重新补满");
        check(s.score == 100, "清屏加 100 分");
        check(s.speed > 620.0, "球速变快");
    }

    /* ---- 8. 长时间运行：球永远不出界、不出现 NaN ---- */
    pb_reset(&s);

    {
        int bad_x = 0;
        int bad_y = 0;
        int nan = 0;
        int ticks = 60 * 50;     /* 模拟 60 秒，20ms 一帧 */
        int start_bricks = pb_alive_bricks(&s);

        for (i = 0; i < ticks; i++)
        {
            /* 球拍自动追球，保证不会漏 —— 这样才能长时间跑下去 */
            pb_set_paddle(&s, s.bx);

            pb_step(&s, 0.02);

            if (s.bx - PB_BALL_R < -0.5 || s.bx + PB_BALL_R > PB_W + 0.5)
                bad_x++;

            if (s.by - PB_BALL_R < -0.5)
                bad_y++;

            if (!(s.bx == s.bx) || !(s.by == s.by))
                nan++;
        }

        printf("60 秒模拟：得分 %d，关卡 %d，砖块 %d -> %d，越界 x=%d y=%d NaN=%d\n",
               s.score, s.level, start_bricks, pb_alive_bricks(&s),
               bad_x, bad_y, nan);

        check(bad_x == 0, "球始终没穿出左右墙");
        check(bad_y == 0, "球始终没穿出顶墙");
        check(nan == 0, "没有出现 NaN");
        check(s.score > 0, "打到了砖块，有得分");
    }

    printf("\n%s (fails=%d)\n", fails ? "有用例失败" : "全部通过", fails);

    return fails ? 1 : 0;
}