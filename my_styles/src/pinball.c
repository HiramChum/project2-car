#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "pinball.h"

#define PB_SPEED_BASE   620.0
#define PB_SPEED_STEP   40.0
#define PB_SPEED_MAX    1000.0
#define PB_SUBSTEP      0.004   /* 每个子步最多 4ms */

static void bricks_fill(pb_state_t *s)
{
    int r, c;

    for (r = 0; r < PB_ROWS; r++)
        for (c = 0; c < PB_COLS; c++)
            s->brick[r][c] = 1;
}

/* 球回到球拍上方，随机往左上或右上飞 */
static void ball_park(pb_state_t *s)
{
    s->bx = s->px;
    s->by = PB_PADDLE_Y - 90.0;

    if (s->bx < PB_BALL_R + 20.0)
        s->bx = PB_BALL_R + 20.0;
    if (s->bx > PB_W - PB_BALL_R - 20.0)
        s->bx = PB_W - PB_BALL_R - 20.0;

    s->vx = s->speed * ((rand() % 2) ? 0.45 : -0.45);
    s->vy = -sqrt(s->speed * s->speed - s->vx * s->vx);

    s->live = true;
}

void pb_reset(pb_state_t *s)
{
    if (s == NULL)
        return;

    memset(s, 0, sizeof(*s));

    s->score = 0;
    s->lives = 3;
    s->level = 1;
    s->speed = PB_SPEED_BASE;
    s->px = PB_W / 2.0;
    s->over = false;

    bricks_fill(s);
    ball_park(s);
}

void pb_set_paddle(pb_state_t *s, double x)
{
    double half = PB_PADDLE_W / 2.0;

    if (s == NULL)
        return;

    if (x < half)
        x = half;
    if (x > PB_W - half)
        x = PB_W - half;

    s->px = x;
}

int pb_alive_bricks(const pb_state_t *s)
{
    int n = 0;
    int r, c;

    if (s == NULL)
        return 0;

    for (r = 0; r < PB_ROWS; r++)
        for (c = 0; c < PB_COLS; c++)
            if (s->brick[r][c])
                n++;

    return n;
}

void pb_brick_rect(int row, int col, double *x, double *y, double *w, double *h)
{
    if (x != NULL)
        *x = PB_BRICK_X0 + (double)col * (PB_BRICK_W + PB_BRICK_GX);

    if (y != NULL)
        *y = PB_BRICK_Y0 + (double)row * (PB_BRICK_H + PB_BRICK_GY);

    if (w != NULL)
        *w = PB_BRICK_W;

    if (h != NULL)
        *h = PB_BRICK_H;
}

/*
 * 撞砖块。
 *
 * 判定用 AABB（轴对齐包围盒）：球当正方形看，跟砖块矩形比重叠量。
 * 真正的圆和矩形相交要解方程，对这么小的球没意义，
 * 而"按重叠浅的那一轴反弹"这个近似在弹球游戏里手感是最好的 ——
 * 从下方打上去，y 方向重叠浅，就竖直反弹；从侧面擦过，x 方向重叠浅，就横向反弹。
 */
static int hit_bricks(pb_state_t *s)
{
    int r, c;

    for (r = 0; r < PB_ROWS; r++)
    {
        for (c = 0; c < PB_COLS; c++)
        {
            double x, y, w, h;
            double bcx, bcy;
            double ox, oy;

            if (!s->brick[r][c])
                continue;

            pb_brick_rect(r, c, &x, &y, &w, &h);

            bcx = x + w / 2.0;
            bcy = y + h / 2.0;

            ox = (PB_BALL_R + w / 2.0) - fabs(s->bx - bcx);
            oy = (PB_BALL_R + h / 2.0) - fabs(s->by - bcy);

            if (ox <= 0.0 || oy <= 0.0)
                continue;

            s->brick[r][c] = 0;
            s->score += 10;

            if (ox < oy)
            {
                s->vx = -s->vx;
                s->bx += (s->bx < bcx) ? -ox : ox;
            }
            else
            {
                s->vy = -s->vy;
                s->by += (s->by < bcy) ? -oy : oy;
            }

            /* 一个子步只吃一块：同时吃两块会让两次反弹互相抵消，球直接穿出去 */
            return 1;
        }
    }

    return 0;
}

static int substep(pb_state_t *s)
{
    int ev = 0;
    double vx2, vy2;

    s->bx += s->vx * PB_SUBSTEP;
    s->by += s->vy * PB_SUBSTEP;

    /* ---- 左右墙 ---- */
    if (s->bx - PB_BALL_R < 0.0)
    {
        s->bx = PB_BALL_R;
        s->vx = fabs(s->vx);
        ev |= PB_EV_WALL;
    }
    else if (s->bx + PB_BALL_R > PB_W)
    {
        s->bx = PB_W - PB_BALL_R;
        s->vx = -fabs(s->vx);
        ev |= PB_EV_WALL;
    }

    /* ---- 顶墙 ---- */
    if (s->by - PB_BALL_R < 0.0)
    {
        s->by = PB_BALL_R;
        s->vy = fabs(s->vy);
        ev |= PB_EV_WALL;
    }

    /* ---- 砖块 ---- */
    if (hit_bricks(s))
        ev |= PB_EV_BRICK;

    /* ---- 球拍 ---- */
    if (s->vy > 0.0 &&
        s->by + PB_BALL_R >= PB_PADDLE_Y &&
        s->by + PB_BALL_R <= PB_PADDLE_Y + PB_PADDLE_H + 14.0)
    {
        double half = PB_PADDLE_W / 2.0;

        if (fabs(s->bx - s->px) <= half + PB_BALL_R)
        {
            /*
             * 打在球拍哪个位置决定反弹角度：中间直着弹上去，
             * 边缘斜着弹出去。这就是弹球游戏的手感来源 ——
             * 玩家可以通过"用球拍边缘蹭"来主动控制出球方向。
             */
            double t = (s->bx - s->px) / half;

            if (t > 1.0)
                t = 1.0;
            else if (t < -1.0)
                t = -1.0;

            s->by = PB_PADDLE_Y - PB_BALL_R;

            vx2 = s->speed * 0.75 * t;
            vy2 = s->speed * s->speed - vx2 * vx2;

            if (vy2 < 1.0)
                vy2 = 1.0;

            s->vx = vx2;
            s->vy = -sqrt(vy2);

            ev |= PB_EV_PADDLE;
        }
    }

    /* ---- 漏球 ---- */
    if (s->by - PB_BALL_R > PB_H)
    {
        s->lives--;
        ev |= PB_EV_MISS;

        if (s->lives <= 0)
        {
            s->lives = 0;
            s->live = false;
            s->over = true;
            ev |= PB_EV_OVER;
        }
        else
        {
            ball_park(s);
        }

        return ev;
    }

    /* ---- 清屏 ---- */
    if (pb_alive_bricks(s) == 0)
    {
        s->level++;
        s->score += 100;

        s->speed += PB_SPEED_STEP;

        if (s->speed > PB_SPEED_MAX)
            s->speed = PB_SPEED_MAX;

        bricks_fill(s);
        ball_park(s);

        ev |= PB_EV_CLEAR;
    }

    return ev;
}

int pb_step(pb_state_t *s, double dt)
{
    int ev = 0;
    int steps;
    int i;

    if (s == NULL || !s->live || s->over)
        return 0;

    if (dt <= 0.0)
        return 0;

    /* 卡顿保护：一帧最多算 50ms，不然掉帧之后球会瞬移一大截 */
    if (dt > 0.05)
        dt = 0.05;

    steps = (int)(dt / PB_SUBSTEP) + 1;

    if (steps > 32)
        steps = 32;

    for (i = 0; i < steps; i++)
    {
        ev |= substep(s);

        /* 数值兜底：万一算出 NaN（除零之类），直接把球捡回来重发 */
        if (!(s->bx == s->bx) || !(s->by == s->by))
        {
            ball_park(s);
            return ev;
        }

        if (!s->live || s->over)
            break;
    }

    return ev;
}