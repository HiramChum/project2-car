/*
 * 井字棋规则 + AI 自测程序（不需要 LVGL，不需要板子）
 *
 * 编译运行：
 *   gcc -O2 -I my_styles/inc my_styles/src/ttt.c tools/ttt_selftest.c -o ttt_selftest
 *   ./ttt_selftest
 *
 * 覆盖：落子合法性、横/竖/斜判胜、平局、必胜点、必堵点、越权调用，
 * 以及 AI 对随机对手各跑 3000 局（先手/后手）验证一局不输。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ttt.h"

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

static int random_move(const ttt_board_t *b)
{
    int cand[9];
    int n = 0;
    int i;

    for (i = 0; i < 9; i++)
        if (b->cell[i] == TTT_NONE)
            cand[n++] = i;

    if (n == 0)
        return -1;

    return cand[rand() % n];
}

static int play_vs_random(unsigned char ai_mark, int games,
                          int *win_out, int *draw_out)
{
    int g;
    int lose = 0;

    *win_out = 0;
    *draw_out = 0;

    for (g = 0; g < games; g++)
    {
        ttt_board_t b;
        ttt_result_t r;

        ttt_reset(&b, TTT_X);

        while (ttt_result(&b) == TTT_ONGOING)
        {
            if (b.turn == ai_mark)
                ttt_place(&b, ttt_ai_move(&b, ai_mark));
            else
                ttt_place(&b, random_move(&b));
        }

        r = ttt_result(&b);

        if (r == TTT_X_WIN || r == TTT_O_WIN)
        {
            unsigned char w = (r == TTT_X_WIN) ? TTT_X : TTT_O;

            if (w == ai_mark)
                (*win_out)++;
            else
                lose++;
        }
        else
        {
            (*draw_out)++;
        }
    }

    return lose;
}

int main(void)
{
    ttt_board_t b;
    int win = 0, draw = 0, lose = 0;
    int m;

    srand((unsigned)time(NULL));

    /* ---- 基本规则 ---- */
    ttt_reset(&b, TTT_X);
    check(ttt_result(&b) == TTT_ONGOING, "空棋盘 = 进行中");
    check(ttt_is_full(&b) == false, "空棋盘未满");

    check(ttt_place(&b, 0) == true, "合法落子");
    check(b.cell[0] == TTT_X, "落子后格子里是 X");
    check(b.turn == TTT_O, "落子后轮到 O");
    check(ttt_place(&b, 0) == false, "同格重复落子被拒");
    check(ttt_place(&b, 9) == false, "越界落子被拒");
    check(ttt_place(&b, -1) == false, "负下标被拒");

    /* ---- 横线判胜 ---- */
    ttt_reset(&b, TTT_X);
    ttt_place(&b, 0); ttt_place(&b, 3);
    ttt_place(&b, 1); ttt_place(&b, 4);
    ttt_place(&b, 2);
    check(ttt_result(&b) == TTT_X_WIN, "0-1-2 横线判 X 胜");

    {
        int line[3] = { -1, -1, -1 };

        check(ttt_win_line(&b, line) == true, "取到胜线");
        check(line[0] == 0 && line[1] == 1 && line[2] == 2, "胜线下标正确");
    }

    check(ttt_place(&b, 5) == false, "结束后落子被拒");

    /* ---- 斜线判胜 ---- */
    ttt_reset(&b, TTT_X);
    ttt_place(&b, 0); ttt_place(&b, 1);
    ttt_place(&b, 4); ttt_place(&b, 2);
    ttt_place(&b, 8);
    check(ttt_result(&b) == TTT_X_WIN, "0-4-8 斜线判 X 胜");

    /* ---- 平局 ---- */
    ttt_reset(&b, TTT_X);
    b.cell[0] = TTT_X; b.cell[1] = TTT_O; b.cell[2] = TTT_X;
    b.cell[3] = TTT_X; b.cell[4] = TTT_O; b.cell[5] = TTT_O;
    b.cell[6] = TTT_O; b.cell[7] = TTT_X; b.cell[8] = TTT_X;
    check(ttt_result(&b) == TTT_DRAW, "满盘无三连 = 平局");
    check(ttt_is_full(&b) == true, "满盘检测正确");

    /* ---- AI 立刻取胜：O 在 0,1，必须补 2 ---- */
    ttt_reset(&b, TTT_O);
    memset(b.cell, TTT_NONE, sizeof(b.cell));
    b.cell[0] = TTT_O; b.cell[1] = TTT_O;
    b.cell[3] = TTT_X; b.cell[4] = TTT_X;
    b.cell[6] = TTT_X;
    b.turn = TTT_O;
    m = ttt_ai_move(&b, TTT_O);
    check(m == 2, "AI 抓住必胜点 (选 2)");

    /* ---- AI 必须堵：X 在 0,1，O 只能走 2 ---- */
    ttt_reset(&b, TTT_O);
    memset(b.cell, TTT_NONE, sizeof(b.cell));
    b.cell[0] = TTT_X; b.cell[1] = TTT_X; b.cell[4] = TTT_O;
    b.turn = TTT_O;
    m = ttt_ai_move(&b, TTT_O);
    check(m == 2, "AI 堵住对手成三 (选 2)");

    /* ---- AI 不越权 ---- */
    ttt_reset(&b, TTT_X);
    check(ttt_ai_move(&b, TTT_O) == -1, "没轮到 O 时 AI 不动手");

    /* ---- 大规模对局：AI 后手 ---- */
    lose = play_vs_random(TTT_O, 3000, &win, &draw);
    printf("AI(O, 后手) vs 随机 3000 局: 胜 %d / 平 %d / 负 %d\n", win, draw, lose);
    check(lose == 0, "AI 后手从不输");

    /* ---- 大规模对局：AI 先手 ---- */
    lose = play_vs_random(TTT_X, 3000, &win, &draw);
    printf("AI(X, 先手) vs 随机 3000 局: 胜 %d / 平 %d / 负 %d\n", win, draw, lose);
    check(lose == 0, "AI 先手从不输");

    /* ---- 自对弈必然平局 ---- */
    {
        ttt_board_t s;
        int round;
        int all_draw = 1;

        for (round = 0; round < 50; round++)
        {
            ttt_reset(&s, TTT_X);

            while (ttt_result(&s) == TTT_ONGOING)
                ttt_place(&s, ttt_ai_move(&s, s.turn));

            if (ttt_result(&s) != TTT_DRAW)
                all_draw = 0;
        }

        check(all_draw == 1, "AI 自己打自己 50 局全平局");
    }

    printf("\n%s (fails=%d)\n", fails ? "有用例失败" : "全部通过", fails);

    return fails ? 1 : 0;
}