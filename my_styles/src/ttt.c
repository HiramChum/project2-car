#include <stdlib.h>
#include <string.h>

#include "ttt.h"

/* 八条成线：三横、三竖、两斜 */
static const int k_lines[8][3] =
{
    { 0, 1, 2 }, { 3, 4, 5 }, { 6, 7, 8 },   /* 横 */
    { 0, 3, 6 }, { 1, 4, 7 }, { 2, 5, 8 },   /* 竖 */
    { 0, 4, 8 }, { 2, 4, 6 }                 /* 斜 */
};

void ttt_reset(ttt_board_t *b, unsigned char first)
{
    if (b == NULL)
        return;

    memset(b->cell, TTT_NONE, sizeof(b->cell));
    b->turn = (first == TTT_O) ? TTT_O : TTT_X;
}

bool ttt_is_full(const ttt_board_t *b)
{
    int i;

    if (b == NULL)
        return true;

    for (i = 0; i < TTT_CELLS; i++)
    {
        if (b->cell[i] == TTT_NONE)
            return false;
    }

    return true;
}

ttt_result_t ttt_result(const ttt_board_t *b)
{
    int i;
    unsigned char a;

    if (b == NULL)
        return TTT_ONGOING;

    for (i = 0; i < 8; i++)
    {
        a = b->cell[k_lines[i][0]];

        if (a == TTT_NONE)
            continue;

        if (a == b->cell[k_lines[i][1]] && a == b->cell[k_lines[i][2]])
            return (a == TTT_X) ? TTT_X_WIN : TTT_O_WIN;
    }

    if (ttt_is_full(b))
        return TTT_DRAW;

    return TTT_ONGOING;
}

bool ttt_win_line(const ttt_board_t *b, int out[3])
{
    int i;
    unsigned char a;

    if (b == NULL)
        return false;

    for (i = 0; i < 8; i++)
    {
        a = b->cell[k_lines[i][0]];

        if (a == TTT_NONE)
            continue;

        if (a == b->cell[k_lines[i][1]] && a == b->cell[k_lines[i][2]])
        {
            if (out != NULL)
            {
                out[0] = k_lines[i][0];
                out[1] = k_lines[i][1];
                out[2] = k_lines[i][2];
            }
            return true;
        }
    }

    return false;
}

bool ttt_place(ttt_board_t *b, int idx)
{
    if (b == NULL || idx < 0 || idx >= TTT_CELLS)
        return false;

    if (ttt_result(b) != TTT_ONGOING)
        return false;

    if (b->cell[idx] != TTT_NONE)
        return false;

    b->cell[idx] = b->turn;
    b->turn = (b->turn == TTT_X) ? TTT_O : TTT_X;

    return true;
}

/* ==================== Minimax ==================== */

/* 直接对九个格子判胜负，避免为了复用 ttt_result 而去构造临时 board */
static unsigned char winner_of(const unsigned char c[TTT_CELLS])
{
    int i;
    unsigned char a;

    for (i = 0; i < 8; i++)
    {
        a = c[k_lines[i][0]];

        if (a == TTT_NONE)
            continue;

        if (a == c[k_lines[i][1]] && a == c[k_lines[i][2]])
            return a;
    }

    return TTT_NONE;
}

static bool full_of(const unsigned char c[TTT_CELLS])
{
    int i;

    for (i = 0; i < TTT_CELLS; i++)
    {
        if (c[i] == TTT_NONE)
            return false;
    }

    return true;
}

/*
 * 从 me 的视角给这个局面打分。
 *
 * 分值设计：赢了给 100 - depth，输了给 depth - 100。
 * 减去 depth 是为了让 AI 偏好「早点赢」和「晚点输」——
 * 如果所有胜局都给同样的 100 分，AI 会先磨蹭几步再赢，看着很蠢。
 *
 * turn 是当前该走的一方，用来决定这一层是取最大还是取最小。
 */
static int minimax(const unsigned char c[TTT_CELLS],
                   unsigned char me, unsigned char turn,
                   int depth, int alpha, int beta)
{
    unsigned char w;
    unsigned char opp;
    int best;
    int i;

    w = winner_of(c);

    if (w == me)
        return 100 - depth;

    if (w != TTT_NONE)
        return depth - 100;

    if (full_of(c))
        return 0;

    opp = (turn == TTT_X) ? TTT_O : TTT_X;

    /* 轮到我就找最大值，轮到对手就找最小值 */
    best = (turn == me) ? -1000 : 1000;

    for (i = 0; i < TTT_CELLS; i++)
    {
        unsigned char next[TTT_CELLS];
        int sc;

        if (c[i] != TTT_NONE)
            continue;

        memcpy(next, c, sizeof(next));
        next[i] = turn;

        sc = minimax(next, me, opp, depth + 1, alpha, beta);

        if (turn == me)
        {
            if (sc > best)
                best = sc;
            if (best > alpha)
                alpha = best;
        }
        else
        {
            if (sc < best)
                best = sc;
            if (best < beta)
                beta = best;
        }

        /* Alpha-Beta 剪枝：这一支已经不可能更好了，后面不用再算 */
        if (beta <= alpha)
            break;
    }

    return best;
}

int ttt_ai_move(const ttt_board_t *b, unsigned char me)
{
    unsigned char opp;
    int best_score;
    int cand[TTT_CELLS];
    int n;
    int i;

    if (b == NULL)
        return -1;

    if (me != TTT_X && me != TTT_O)
        return -1;

    if (ttt_result(b) != TTT_ONGOING)
        return -1;

    if (b->turn != me)
        return -1;

    opp = (me == TTT_X) ? TTT_O : TTT_X;
    best_score = -1000;
    n = 0;

    for (i = 0; i < TTT_CELLS; i++)
    {
        unsigned char next[TTT_CELLS];
        int sc;

        if (b->cell[i] != TTT_NONE)
            continue;

        memcpy(next, b->cell, sizeof(next));
        next[i] = me;

        sc = minimax(next, me, opp, 1, -1000, 1000);

        if (sc > best_score)
        {
            best_score = sc;
            n = 0;
            cand[n++] = i;
        }
        else if (sc == best_score)
        {
            cand[n++] = i;
        }
    }

    if (n == 0)
        return -1;

    /* 同分随机挑，避免每局走出完全相同的棋路 */
    return cand[rand() % n];
}