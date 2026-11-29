/*
 * 极简拼音输入法面板
 *
 * 设计要点：
 *   1. 一个自包含面板 = 候选条(上) + 键盘(下)，整体挂在 lv_layer_sys() 上，
 *      这样它能盖在页面之上，不受页面滚动影响。
 *   2. 拼音串不写进 textarea，只显示在候选条左侧。
 *      常见输入法会把未上屏的拼音塞进输入框，再靠"替换选区"来上屏，
 *      那需要维护一个"未上屏长度"，焦点切换/删除时要同步，极易出 bug。
 *      这里改成"拼音只在候选条里出现，选中后一次性写 textarea"，
 *      状态永远只有两种：有拼音缓冲 / 无拼音缓冲，逻辑不会错乱。
 *   3. 对外只暴露 create / set_textarea / show / ready_cb 四个动作，
 *      调用方完全不用知道内部按钮矩阵怎么排。
 */

#ifndef PINYIN_IME_H
#define PINYIN_IME_H

#include <stdbool.h>

#include "lvgl/lvgl.h"

typedef struct pinyin_ime pinyin_ime_t;

/*
 * 在 parent 底部创建一个输入法面板。
 * w      : 面板宽度（一般就是屏幕宽度）
 * kb_h   : 键盘区高度，候选条高度固定 44px 加在上面
 */
pinyin_ime_t *pinyin_ime_create(lv_obj_t *parent, int w, int kb_h);

/* 绑定目标输入框：候选上屏、退格、空格都作用在它身上 */
void pinyin_ime_set_textarea(pinyin_ime_t *ime, lv_obj_t *ta);

/* 显示/隐藏整个面板（候选条 + 键盘一起动） */
void pinyin_ime_show(pinyin_ime_t *ime, bool show);

bool pinyin_ime_is_shown(pinyin_ime_t *ime);

/* 面板总高度，调用方算页面让位高度时用得到 */
int pinyin_ime_total_height(pinyin_ime_t *ime);

/*
 * 按下键盘右下角功能键（"完成"）时回调。
 * 输入法自己不清 textarea，由调用方决定是发消息还是别的动作。
 */
void pinyin_ime_set_ready_cb(pinyin_ime_t *ime, void (*cb)(void *user), void *user);

/*
 * 改右下角功能键的文字。默认是"完成"，需要别的措辞时可以改。
 * 必须在 create 之后调用（内部会重建按键表并刷新）。
 */
void pinyin_ime_set_ok_text(pinyin_ime_t *ime, const char *text);

#endif /* PINYIN_IME_H */