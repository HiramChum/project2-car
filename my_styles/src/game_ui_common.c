#include <stdbool.h>

#include "game_ui_common.h"

LV_FONT_DECLARE(SourceHanSansCN_Light_14);

static lv_font_t  s_font_cn;
static lv_style_t s_st_cn;
static bool       s_ready;

void game_ui_init(void)
{
    if (s_ready)
        return;

    s_ready = true;

    /*
     * 复制一份字体描述再挂 fallback。
     * 直接改 SourceHanSansCN_Light_14 的 fallback 字段是不行的：
     * 那个对象是 const 的，写它就等于写只读段，跑起来直接段错误。
     */
    s_font_cn = SourceHanSansCN_Light_14;
    s_font_cn.fallback = &lv_font_montserrat_14;

    lv_style_init(&s_st_cn);
    lv_style_set_text_font(&s_st_cn, &s_font_cn);
}

lv_style_t *game_ui_cn_style(void)
{
    return &s_st_cn;
}

lv_obj_t *game_card(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *c = lv_obj_create(parent);

    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_color(c, GAME_COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 18, 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_border_color(c, GAME_COLOR_LINE, 0);
    lv_obj_set_style_pad_all(c, GAME_CARD_PAD, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);

    return c;
}

lv_obj_t *game_panel(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *p = lv_obj_create(parent);

    lv_obj_set_pos(p, x, y);
    lv_obj_set_size(p, w, h);
    lv_obj_set_style_bg_color(p, GAME_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(p, 12, 0);
    lv_obj_set_style_border_width(p, 0, 0);
    lv_obj_set_style_pad_all(p, 12, 0);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE);

    return p;
}

lv_obj_t *game_label(lv_obj_t *parent, const char *txt, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);

    lv_obj_add_style(l, &s_st_cn, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, txt);

    return l;
}

lv_obj_t *game_hline(lv_obj_t *parent, int x, int y, int w)
{
    lv_obj_t *l = lv_obj_create(parent);

    lv_obj_set_pos(l, x, y);
    lv_obj_set_size(l, w, 1);
    lv_obj_set_style_bg_color(l, GAME_COLOR_LINE, 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(l, 0, 0);
    lv_obj_set_style_radius(l, 0, 0);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_SCROLLABLE);

    return l;
}

lv_obj_t *game_button(lv_obj_t *parent, int x, int y, int w, int h,
                      const char *txt, lv_obj_t **lbl_out)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_t *l;

    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_bg_color(btn, GAME_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, GAME_COLOR_LINE, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);

    l = game_label(btn, txt, GAME_COLOR_TEXT);
    lv_obj_center(l);

    if (lbl_out != NULL)
        *lbl_out = l;

    return btn;
}