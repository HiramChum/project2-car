/*
 * 弹球页（LVGL 8.2）
 *
 * 玩法：加速度计倾斜控制球拍，打砖块，三条命。
 * 联网：UDP 9008，板子 20Hz 往 PC 推状态，PC 20Hz 推球拍目标位置。
 *
 * 界面本身不认识 socket，也不认识 sysfs：
 *   控制量从 mpu6050 / pinball_net 里读，
 *   物理全交给 pinball.c，
 *   这里只负责"把逻辑坐标乘个缩放系数画到屏幕上"。
 */

#ifndef PINBALL_PAGE_H
#define PINBALL_PAGE_H

#include "lvgl/lvgl.h"

/* 构建弹球界面。parent 是游戏页里给弹球用的那个容器 */
void pinball_page_build(lv_obj_t *parent);

#endif /* PINBALL_PAGE_H */