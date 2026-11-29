/*
 * 极简拼音词库（全拼 -> 汉字）
 *
 * 为什么不用网上的开源拼音输入法（比如 Google pinyinime）？
 *   那些方案带完整词典 + 语言模型，词库 1~2MB、代码几万行 C++，
 *   还要移植内存池和编码转换。对"打个昵称/签个名"这个需求来说，
 *   投入产出比完全不成比例。
 *
 * 这里用的是最土但最可靠的做法：一张静态数组表。
 *   精确命中 -> 直接给候选字串
 *   只打了前缀 -> 把所有以该前缀开头的拼音的首字收集起来
 *
 * 体积：一张表编译进 .rodata，几十 KB，无 malloc、无文件 IO。
 * 要加词就加一行，改完重编即可，不用碰任何逻辑代码。
 */

#ifndef PINYIN_DICT_H
#define PINYIN_DICT_H

/*
 * py：全拼小写，如 "ni"
 * hz：UTF-8 汉字
 *
 * 表里分两类，靠"在哪张表"区分，不靠字符串长度：
 *   单字表：hz 是同一个拼音下的多个候选字，如 "ya" -> "呀压牙押"，
 *           每个汉字都是一个独立候选，前缀匹配时逐字拆开。
 *   词组表：hz 是完整的一个词，如 "nihao" -> "你好"，只做精确/前缀出词。
 */
typedef struct {
    const char *py;
    const char *hz;
} py_item_t;

extern const py_item_t g_py_dict[];
extern const int       g_py_dict_n;

/*
 * 精确匹配：打完整拼音才命中。找不到返回 NULL。
 * 词组项也在这里返回，所以 "nihao" 能直接出 "你好"。
 */
const char *pinyin_lookup(const char *py);

/*
 * 前缀匹配：把以 py 开头的单字拼音的首字收集到 out。
 * 最多收 max 个，返回实际收集数量。
 * 用于"刚打了一两个字母、还没打完"的中间状态。
 */
int pinyin_prefix_collect(const char *py, char *out, int out_len, int max);

/*
 * 词组前缀预测：把拼音以 py 开头的词组指针收进 out，最多 max 个，返回实际数量。
 * 用途：还没打完就能看到词组，比如打 "nih" 候选里就已经有 "你好"。
 * 只收词组（两个及以上汉字），单字让 pinyin_prefix_collect 管，避免重复。
 */
int pinyin_word_prefix(const char *py, const char **out, int max);

#endif /* PINYIN_DICT_H */