/*
 * 游戏页（LVGL 8.2）
 *
 * 两个游戏共用一个页面：
 *   井字棋 —— 单人对 AI（Minimax）/ 联机对战（TCP）
 *   弹球   —— 陀螺仪控制 + UDP 联机（另一份文件实现）
 *
 * 这个文件只做井字棋。联网部分是板子当 TCP 服务端：
 *   PC 用 tools/ttt_client.ps1 连上来，两边轮流落子。
 * 选 TCP 是因为棋类一步都不能丢、不能乱序，丢了棋盘就对不上。
 */

#ifndef GAME_PAGE_H
#define GAME_PAGE_H

#include "lvgl/lvgl.h"

/* 构建游戏页。parent 传 car_ui_get_page(CAR_PAGE_GAME) */
void game_page_build(lv_obj_t *parent);

#endif /* GAME_PAGE_H */