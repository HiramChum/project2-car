#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chat_ui_common.h"

LV_FONT_DECLARE(SourceHanSansCN_Light_14);

static lv_font_t s_avatar_font;
static lv_style_t s_avatar_style;

void chat_utf8_first(const char *s, char *out, int out_len)
{
    int n = 1;
    unsigned char c;

    if (out == NULL || out_len <= 0)
        return;

    out[0] = '\0';
    if (s == NULL || s[0] == '\0')
        return;

    c = (unsigned char)s[0];

    /*
     * 按 UTF-8 首字节判断这个字符占几个字节：
     *   0xxxxxxx        1 字节（ASCII）
     *   110xxxxx        2 字节
     *   1110xxxx        3 字节（汉字在这一档）
     *   11110xxx        4 字节
     */
    if (c >= 0xF0)
        n = 4;
    else if (c >= 0xE0)
        n = 3;
    else if (c >= 0xC0)
        n = 2;

    if (n >= out_len)
        n = out_len - 1;

    memcpy(out, s, (size_t)n);
    out[n] = '\0';
}

uint32_t chat_color_parse(const char *s, uint32_t fallback)
{
    if (s == NULL || s[0] == '\0')
        return fallback;

    if (s[0] == '#')
        return (uint32_t)strtoul(s + 1, NULL, 16);

    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        return (uint32_t)strtoul(s + 2, NULL, 16);

    return (uint32_t)strtoul(s, NULL, 16);
}

void chat_color_to_str(uint32_t color, char *out, int out_len)
{
    if (out == NULL || out_len <= 0)
        return;

    snprintf(out, (size_t)out_len, "#%06X", (unsigned int)(color & 0xFFFFFF));
}

/*
 * 单个码位查表，返回替换字符串；返回 NULL 表示这个字不转换。
 * one 是一格临时缓冲，给"一个字符换一个字符"的情况用，省得写一堆常量。
 */
static const char *punct_map(unsigned int cp, char *one)
{
    /*
     * 全角 ASCII 区 U+FF01~FF5E（！到～）：
     * 这一整段是"ASCII 0x21~0x7E 整体偏移 0xFEE0"的镜像，
     * 减回去就是原字符，不用一个一个列。
     */
    if (cp >= 0xFF01 && cp <= 0xFF5E)
    {
        one[0] = (char)(cp - 0xFEE0);
        one[1] = '\0';
        return one;
    }

    switch (cp)
    {
    case 0x3000: return " ";    /* 全角空格 */
    case 0x3001: return ",";    /* 、 */
    case 0x3002: return ".";    /* 。 */
    case 0x3008: case 0x300A: case 0x3014: return "<";  /* 〈 《 〔 */
    case 0x3009: case 0x300B: case 0x3015: return ">";  /* 〉 》 〕 */
    case 0x300C: case 0x300E: case 0x201C: return "\""; /* 「 『 “ */
    case 0x300D: case 0x300F: case 0x201D: return "\""; /* 」 』 ” */
    case 0x3010: return "[";    /* 【 */
    case 0x3011: return "]";    /* 】 */
    case 0x2018: case 0x2019: return "'"; /* ‘ ’ */
    case 0x2026: return "...";  /* … */
    case 0x2014: case 0x2013: return "-"; /* — – */
    case 0x00B0: return NULL;   /* ° 走 fallback 英文字体，不转换 */
    default:     return NULL;
    }
}

/*
 * 取一个 3 字节 UTF-8 字符的码位；不是 3 字节序列就返回 0。
 * 只在省略号合并那一处用得上，所以不做通用实现。
 */
static unsigned int utf8_cp3(const char *s)
{
    unsigned char a = (unsigned char)s[0];

    if (a < 0xE0 || a >= 0xF0)
        return 0;
    if (((unsigned char)s[1] & 0xC0) != 0x80 ||
        ((unsigned char)s[2] & 0xC0) != 0x80)
        return 0;

    return ((unsigned int)(a & 0x0F) << 12) |
           ((unsigned int)((unsigned char)s[1] & 0x3F) << 6) |
           ((unsigned int)((unsigned char)s[2] & 0x3F));
}

void chat_punct_halfwidth(const char *src, char *dst, int dst_len)
{
    int i = 0;
    int o = 0;

    if (dst == NULL || dst_len <= 0)
        return;

    dst[0] = '\0';
    if (src == NULL)
        return;

    while (src[i] != '\0')
    {
        unsigned char c = (unsigned char)src[i];
        unsigned int cp = 0;
        const char *rep = NULL;
        char one[2];
        int n = 1;
        int rl;

        /* 按首字节定长度，和 chat_utf8_first 用同一套判定 */
        if (c >= 0xF0)
            n = 4;
        else if (c >= 0xE0)
            n = 3;
        else if (c >= 0xC0)
            n = 2;

        if (n == 3)
        {
            cp = ((unsigned int)(c & 0x0F) << 12) |
                 ((unsigned int)((unsigned char)src[i + 1] & 0x3F) << 6) |
                 ((unsigned int)((unsigned char)src[i + 2] & 0x3F));
            rep = punct_map(cp, one);
        }

        if (rep != NULL)
        {
            rl = (int)strlen(rep);
            if (o + rl > dst_len - 1)
                break;
            memcpy(dst + o, rep, (size_t)rl);
            o += rl;

            /*
             * 中文里的"……"是两个 U+2026，每个都换成 "..." 会变成六个点，
             * 很难看。所以后面紧跟的省略号直接吞掉，只留一份。
             */
            if (cp == 0x2026)
            {
                i += n;
                while (utf8_cp3(src + i) == 0x2026)
                    i += 3;
                continue;
            }
        }
        else
        {
            /* 不转换：原样拷贝，注意别把截断截在半个汉字上 */
            if (o + n > dst_len - 1)
                break;
            memcpy(dst + o, src + i, (size_t)n);
            o += n;
        }

        i += n;
    }

    dst[o] = '\0';
}

lv_obj_t *chat_avatar_create(lv_obj_t *parent, int size,
                             const char *nick, uint32_t color)
{
    lv_obj_t *box;
    lv_obj_t *txt;
    char first[8];

    if (parent == NULL)
        return NULL;

    s_avatar_font = SourceHanSansCN_Light_14;
    s_avatar_font.fallback = &lv_font_montserrat_14;

    lv_style_init(&s_avatar_style);
    lv_style_set_text_font(&s_avatar_style, &s_avatar_font);
    lv_style_set_text_color(&s_avatar_style, lv_color_white());

    box = lv_obj_create(parent);
    lv_obj_set_size(box, size, size);
    lv_obj_set_style_bg_color(box, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    chat_utf8_first(nick, first, sizeof(first));

    txt = lv_label_create(box);
    lv_obj_add_style(txt, &s_avatar_style, 0);
    lv_label_set_text(txt, first);
    lv_obj_center(txt);

    return box;
}