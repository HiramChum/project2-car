/*
 * 游戏页公共样式与控件（井字棋 / 弹球共用）
 *
 * 两个游戏页必须长得一样：配色、圆角、字号统一。
 * 各写一套的话改一处漏一处，最后两个页面看起来像两个 App 拼的。
 *
 * 配色刻意跟 car_ui.c 保持一致，游戏页和主页、聊天页放在一起才不会割裂 ——
 * 理想车机那种风格的关键就是全局只有一套色板。
 */

#ifndef GAME_UI_COMMON_H
#define GAME_UI_COMMON_H

#include "lvgl/lvgl.h"

/* ===== 车机配色（与 car_ui.c 同一套） ===== */
#define GAME_COLOR_BG        lv_color_hex(0xF4F2EF)
#define GAME_COLOR_CARD      lv_color_hex(0xFFFFFF)
#define GAME_COLOR_LINE      lv_color_hex(0xE3DED8)
#define GAME_COLOR_TEXT      lv_color_hex(0x2B2B2B)
#define GAME_COLOR_TEXT_DIM  lv_color_hex(0x8A8580)
#define GAME_COLOR_ACCENT    lv_color_hex(0xC08A3E)
#define GAME_COLOR_CELL      lv_color_hex(0xFAF8F5)
#define GAME_COLOR_CELL_HL   lv_color_hex(0xF6EEDF)
#define GAME_COLOR_OK        lv_color_hex(0x5B8C5A)
#define GAME_COLOR_WARN      lv_color_hex(0xB05A4A)
#define GAME_COLOR_MARK_X    lv_color_hex(0xC08A3E)
#define GAME_COLOR_MARK_O    lv_color_hex(0x4A7C8C)

#define GAME_CARD_PAD        16

/*
 * 初始化中文字体与样式。多次调用安全，只有第一次真正干活。
 *
 * 字体要复制一份再挂 fallback：本工程的中文字体是 lv_font_conv 裁出来的子集，
 * 没有 ° 之类拉丁符号，挂上 montserrat_14 兜底才不会漏字形。
 */
void game_ui_init(void);

/* 中文 14px 样式，给需要在外部单独加样式的控件用 */
lv_style_t *game_ui_cn_style(void);

/* 白色圆角卡片（页面级容器） */
lv_obj_t *game_card(lv_obj_t *parent, int x, int y, int w, int h);

/* 浅灰内嵌面板（卡片里的分组块） */
lv_obj_t *game_panel(lv_obj_t *parent, int x, int y, int w, int h);

/* 中文标签，自动挂中文字体 */
lv_obj_t *game_label(lv_obj_t *parent, const char *txt, lv_color_t color);

/* 1px 分隔线 */
lv_obj_t *game_hline(lv_obj_t *parent, int x, int y, int w);

/* 带文字的按钮，lbl_out 可回传内部标签指针（用于改选中态颜色） */
lv_obj_t *game_button(lv_obj_t *parent, int x, int y, int w, int h,
                      const char *txt, lv_obj_t **lbl_out);

#endif /* GAME_UI_COMMON_H */