/*
 * AI 对话页（LVGL 8.2）
 *
 * 只负责画和显示，不碰 socket。网络全在 ai_chat.c 的后台线程里，
 * 这个文件通过一个 lv_timer 轮询结果，拿到就画成气泡。
 *
 * 交互跟聊天室不一样，所以单独一页：
 *   聊天室是多人、消息是推来的；
 *   AI 是一问一答、回答要等。
 */

#ifndef AI_PAGE_H
#define AI_PAGE_H

#include <stdbool.h>
#include "lvgl/lvgl.h"

/* 构建 AI 页。parent 传 car_ui_get_page(CAR_PAGE_AI) 即可 */
void ai_page_build(lv_obj_t *parent);

/*
 * 往对话流里加一条气泡。
 *   mine = true  自己的提问，靠右、淡绿
 *   mine = false AI 的回答，靠左、淡琥珀
 * tm 是 "HH:MM"，可为 NULL；ms 是这一轮耗时，<=0 表示不显示
 */
void ai_page_add_msg(bool mine, const char *text, const char *tm, int ms);

/* 居中的灰色系统提示（失败原因、欢迎语都走这里） */
void ai_page_add_system(const char *text);

/* 右上角状态文字（空闲 / 思考中 / 上一轮失败了） */
void ai_page_set_status(const char *text);

#endif /* AI_PAGE_H */