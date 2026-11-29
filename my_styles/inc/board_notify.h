#ifndef BOARD_NOTIFY_H
#define BOARD_NOTIFY_H

/*
 * 板载外设提示：收到别人的消息时，流水灯跑一轮 + 响两声提示音。
 *
 * 为什么单独拆一个模块，不直接塞进 chat_client.c：
 *   1. 外设是"板子相关"的，聊天逻辑是"业务相关"的，混在一起以后
 *      换板子就得动业务代码，很容易改崩；
 *   2. 闪烁要"亮一会儿"，是毫秒级阻塞操作，绝不能放在 LVGL 主线程里，
 *      否则界面会卡住。这个模块自带一个后台线程负责播动画。
 *
 * 走 sysfs，不写内核驱动，也不需要 root（leds 节点的权限通常是 0644）。
 *
 * 三条路自动降级：
 *   /sys/class/leds 的 brightness  ->  裸 GPIO 的 value  ->  扬声器播 wav
 *
 * 认错了、或者板子上节点名太怪，可以用环境变量直接指定：
 *
 *   BOARD_GPIO_LEDS=120,121,123,124              GPIO 编号，逗号分隔，最多 4 个
 *   BOARD_LEDS=work,user                         /sys/class/leds 下的节点名
 *   BOARD_BEEP=beep                              /sys/class/leds 下的节点名
 *   BOARD_BEEP_PWM=/sys/class/pwm/pwmchip0/pwm0  蜂鸣器是 PWM 驱动的
 *   BOARD_BEEP_GPIO=98                           蜂鸣器直接挂 GPIO
 *   BOARD_BEEP_GPIO_PASSIVE=1                    无源蜂鸣器，要翻转才响
 *   BOARD_BEEP_AUDIO=1                           强制用扬声器
 *   BOARD_NOTIFY_SELFTEST=1                      启动就播一轮，验接线用
 *
 * 例（RK3568 EVB 实测可用）：
 *   BOARD_GPIO_LEDS=120,121,123,124 BOARD_NOTIFY_SELFTEST=1 ./demo 192.168.1.10 8888
 */

/* 探测板上的 LED 和蜂鸣器，并启动播报线程。开机调一次 */
void board_notify_init(void);

/*
 * 通知有新消息。可在任意线程调用，函数本身只置一个标志，
 * 立刻返回，不做任何阻塞。
 *
 * 连续来 10 条消息也只会闪一轮 —— 排队闪 10 轮的话，
 * 用户看到的不是"有新消息"，而是"灯亮了半分钟"。
 */
void board_notify_message(void);

/* 关灯、关蜂鸣器、回收线程。正常退出时调一次 */
void board_notify_stop(void);

#endif