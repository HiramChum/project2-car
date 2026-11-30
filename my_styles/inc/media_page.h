/*
 * 影音页接口（LVGL 8.2）
 *
 * 页面本身只管画：文件列表、播放控制、看图浮层。
 * 真正干活的两件事放在实现里：
 *   1. 后台线程扫目录，主线程只取结果 —— UI 不会因为 U 盘里几千个文件卡住
 *   2. mplayer 子进程播音视频，视频期间把整块 /dev/fb0 让给它
 */

#ifndef MEDIA_PAGE_H
#define MEDIA_PAGE_H

#include <stdbool.h>

#include "lvgl/lvgl.h"

/* 在 car_ui_init() 里调用，parent 是横滑容器里的「影音」页 */
void media_page_build(lv_obj_t *parent);

/*
 * 主循环每轮调一次（见 main.c）。
 * 职责：回收播放子进程、视频期间监听点屏退出、视频结束后请求整屏重画。
 * 全部非阻塞，放主线程里不会拖慢 LVGL。
 */
void media_pump(void);

/* 视频正占用帧缓冲时为 true，主循环据此暂停 lv_timer_handler() */
bool media_video_takeover(void);

#endif /* MEDIA_PAGE_H */