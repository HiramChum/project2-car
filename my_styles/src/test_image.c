#include "lvgl/lvgl.h"
#include <stdio.h>

void test_image_1(void)
{
    lv_obj_t * screen = lv_scr_act();
    lv_obj_t * img    = lv_img_create(screen);
    lv_img_set_src(img, "A:images/wink.png");
    printf("test_image_png\n");

    lv_obj_t * img1 = lv_img_create(screen);
    lv_img_set_src(img1, "A:images/small_image.sjpg");
    lv_obj_set_pos(img1, 100, 100);
    printf("test_image_sjpg\n");

    lv_obj_t * gif = lv_gif_create(screen);
    lv_gif_set_src(gif, "A:images/bulb.gif");
    lv_obj_set_pos(gif, 200, 200);
    printf("test_image_gif\n");

    LV_IMG_DECLARE(myimage);
    lv_obj_t * img3 = lv_img_create(screen);
    lv_img_set_src(img3, &myimage);
    lv_obj_set_pos(img3, 600, 100);
    printf("test_image_c_png\n");
}

void test_font(void)
{
    lv_obj_t * screen = lv_scr_act();
    lv_obj_t * box    = lv_obj_create(screen);
    lv_obj_set_size(box, 500, 500);
    lv_obj_set_pos(box, 100, 100);

    static lv_style_t style;
    lv_style_init(&style);
    lv_style_set_bg_color(&style, lv_color_make(255, 0, 0));
    lv_obj_add_style(box, &style, 0);

    lv_obj_t * label = lv_label_create(box);
    lv_label_set_recolor(label, true);
    lv_label_set_text(label, LV_SYMBOL_OK "#0000ff Hel你123好lo#  #ffffff Wor世456界欢迎光临ld#!");

    // SourceHanSansCN_Light_14

    static lv_style_t style1;
    lv_style_init(&style1);
    LV_FONT_DECLARE(SourceHanSansCN_Light_14);
    lv_style_set_text_font(&style1, &SourceHanSansCN_Light_14);
    lv_obj_add_style(label, &style1, 0);
}