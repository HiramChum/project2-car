/*
 * 聊天相关的公共小部件（头像、颜色转换）
 *
 * 单独拎出来是因为聊天页和联系人页都要用同一套头像画法，
 * 放两份就会改一处漏一处。
 */

#ifndef CHAT_UI_COMMON_H
#define CHAT_UI_COMMON_H

#include <stdint.h>
#include "lvgl/lvgl.h"

/*
 * 文字头像：一个圆形色块 + 昵称首字。
 *
 * 为什么不做真图片头像？
 *   40px 的小圆里放一个字，视觉上跟真头像几乎没差别，
 *   但不需要图片解码、不需要往板子拷文件、换屏也不炸。
 *   真 PNG 头像留作后续加分项。
 */
lv_obj_t *chat_avatar_create(lv_obj_t *parent, int size,
                             const char *nick, uint32_t color);

/* "#3A7BD5" 或 "0x3A7BD5" -> 0x3A7BD5；解析失败返回 fallback */
uint32_t chat_color_parse(const char *s, uint32_t fallback);

/* 0x3A7BD5 -> "#3A7BD5"，用于写进 JSON */
void chat_color_to_str(uint32_t color, char *out, int out_len);

/* 取 UTF-8 字符串的第一个字符（中文也只有一个字），拷到 out */
void chat_utf8_first(const char *s, char *out, int out_len);

/*
 * 全角标点转半角，结果写进 dst。
 *
 * 本工程的中文字体是 lv_font_conv 裁出来的子集，只收了
 * 32~127（ASCII）和 0x3400 以上的汉字区，没收录全角标点区
 * （U+FF01~FF5E）和中日韩标点区（U+3000~U+303F）。
 * 所以 AI 回复、天气描述里只要出现"，""。""？"，LVGL 就只打一条
 * WARN 然后不画那个字，界面上直接少一块。
 *
 * 这里在显示前统一转换，把标点降级成半角，绕开字库缺失。
 * 不转换的字符原样拷贝，超过 dst_len 就截断。
 */
void chat_punct_halfwidth(const char *src, char *dst, int dst_len);

#endif /* CHAT_UI_COMMON_H */