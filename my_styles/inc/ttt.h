/*
 * 井字棋规则 + Minimax AI（纯 C，不依赖 LVGL）
 *
 * 单独拆出来是为了能脱离界面单测：
 *   AI 的胜负、必胜/必堵、平局判定都可以在本机 gcc 跑几千局验证，
 *   不用上板子、不用开屏幕。界面层只负责画，规则层只管算。
 */

#ifndef TTT_H
#define TTT_H

#include <stdbool.h>

#define TTT_CELLS   9
#define TTT_NONE    0   /* 空格 */
#define TTT_X       1
#define TTT_O       2

/* 对局结果。ONGOING 表示还能下 */
typedef enum
{
    TTT_ONGOING = 0,
    TTT_X_WIN   = 1,
    TTT_O_WIN   = 2,
    TTT_DRAW    = 3
} ttt_result_t;

typedef struct
{
    unsigned char cell[TTT_CELLS];  /* 下标 0~8，按行优先：0 1 2 / 3 4 5 / 6 7 8 */
    unsigned char turn;             /* 轮到谁走：TTT_X 或 TTT_O */
} ttt_board_t;

/* 清空棋盘。first 指定先手（传 TTT_X 或 TTT_O，非法值按 TTT_X 处理） */
void ttt_reset(ttt_board_t *b, unsigned char first);

/* 当前结果（谁赢了 / 平局 / 还在下） */
ttt_result_t ttt_result(const ttt_board_t *b);

/* 棋盘是否已下满 */
bool ttt_is_full(const ttt_board_t *b);

/*
 * 取获胜的那条线，写进 out[3]（三个格子下标）。返回 true 表示存在胜线。
 * 界面靠它把三个格子高亮出来。
 */
bool ttt_win_line(const ttt_board_t *b, int out[3]);

/*
 * 落子。成功返回 true。
 * 以下情况返回 false：下标越界、格子已占、对局已结束。
 * 成功后 turn 自动切给对方。
 */
bool ttt_place(ttt_board_t *b, int idx);

/*
 * 让 AI 走一步，返回它选的格子下标；没得走（棋盘满 / 对局结束 / 没轮到它）返回 -1。
 *
 * me 是 AI 自己的标记。算法是 Minimax + Alpha-Beta 剪枝，
 * 同分的最优解里随机挑一个 —— 否则每局都走同一条路，演示时看着像死的。
 */
int ttt_ai_move(const ttt_board_t *b, unsigned char me);

#endif /* TTT_H */