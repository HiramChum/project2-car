/*
 * 拼音词库数据表
 *
 * 排序无所谓（查找是线性扫描，200 条的量级完全感觉不到）。
 * 收录原则：日常聊天 + 昵称 + 签名里真正会打到的字，
 * 而不是把新华字典搬进来。
 *
 * 每条 hz 字段里前几个字出现频率最高，所以候选条把第一个字排在最左，
 * 空格键选中的也是第一个字（拼音输入法的通用习惯）。
 */

#include "pinyin_dict.h"

#include <stdbool.h>
#include <string.h>

const py_item_t g_py_dict[] = {
    /* ===== 单字：日常高频 ===== */
    {"a",     "啊阿"},
    {"ai",    "爱哀挨唉"},
    {"an",    "安按暗案岸"},
    {"ang",   "昂"},
    {"ao",    "奥熬傲"},
    {"ba",    "八把爸吧拔巴"},
    {"bai",   "白百拜败摆"},
    {"ban",   "半办板班般版"},
    {"bang",  "帮棒榜绑"},
    {"bao",   "包报保宝抱暴"},
    {"bei",   "被北备背悲杯"},
    {"ben",   "本笨奔"},
    {"beng",  "崩蹦"},
    {"bi",    "比必笔毕闭鼻逼"},
    {"bian",  "边变便遍编"},
    {"biao",  "表标彪"},
    {"bie",   "别憋"},
    {"bin",   "宾滨"},
    {"bing",  "并病冰兵饼"},
    {"bo",    "波播博薄拨"},
    {"bu",    "不步部布补捕"},
    {"cai",   "才菜彩财采猜"},
    {"can",   "参残餐惨"},
    {"cang",  "藏仓"},
    {"cao",   "草操糙"},
    {"ce",    "测策侧册"},
    {"ceng",  "层曾"},
    {"cha",   "查茶差插叉"},
    {"chan",  "产缠馋"},
    {"chang", "长常场唱尝肠"},
    {"chao",  "超朝吵潮"},
    {"che",   "车撤扯"},
    {"chen",  "陈沉晨尘"},
    {"cheng", "成城程称承诚"},
    {"chi",   "吃迟池持尺"},
    {"chong", "重冲虫充"},
    {"chou",  "抽愁丑臭"},
    {"chu",   "出处初除厨"},
    {"chuan", "传船穿川"},
    {"chuang","床创窗闯"},
    {"chun",  "春纯唇"},
    {"ci",    "次此词刺磁"},
    {"cong",  "从聪葱"},
    {"cu",    "粗促醋"},
    {"cun",   "存寸村"},
    {"cuo",   "错措搓"},
    {"da",    "大打达答"},
    {"dai",   "带代待戴袋"},
    {"dan",   "单但蛋担淡胆"},
    {"dang",  "当党挡档"},
    {"dao",   "到道倒刀导"},
    {"de",    "的地得德"},
    {"deng",  "等灯登凳"},
    {"di",    "地低第弟底敌"},
    {"dian",  "点电店典垫"},
    {"diao",  "掉调雕吊"},
    {"die",   "跌叠蝶"},
    {"ding",  "定顶订丁钉"},
    {"diu",   "丢"},
    {"dong",  "动东懂冬洞"},
    {"dou",   "都斗豆抖"},
    {"du",    "读度独毒肚"},
    {"duan",  "短段断锻"},
    {"dui",   "对队堆"},
    {"dun",   "顿蹲吨"},
    {"duo",   "多朵夺躲"},
    {"e",     "饿额鹅"},
    {"en",    "恩"},
    {"er",    "二而耳儿尔"},
    {"fa",    "发法罚乏"},
    {"fan",   "反饭犯翻凡烦"},
    {"fang",  "方房放防仿"},
    {"fei",   "飞非费肥废"},
    {"fen",   "分份粉奋纷"},
    {"feng",  "风封丰疯峰"},
    {"fo",    "佛"},
    {"fou",   "否"},
    {"fu",    "服副付复父富福"},
    {"gai",   "改该盖概"},
    {"gan",   "干感赶敢甘"},
    {"gang",  "刚钢岗港"},
    {"gao",   "高告搞稿"},
    {"ge",    "个各格哥歌割"},
    {"gei",   "给"},
    {"gen",   "跟根"},
    {"geng",  "更耕梗"},
    {"gong",  "工公共功攻供"},
    {"gou",   "够狗构沟购"},
    {"gu",    "古故顾股鼓骨"},
    {"gua",   "挂瓜刮"},
    {"guai",  "怪乖拐"},
    {"guan",  "关管观官馆"},
    {"guang", "光广逛"},
    {"gui",   "贵归鬼规柜"},
    {"gun",   "滚棍"},
    {"guo",   "过国果锅郭"},
    {"ha",    "哈"},
    {"hai",   "还海害孩嗨"},
    {"han",   "汉寒喊含汗"},
    {"hang",  "行航杭"},
    {"hao",   "好号豪耗浩"},
    {"he",    "和合河喝何盒"},
    {"hei",   "黑嘿"},
    {"hen",   "很恨狠"},
    {"heng",  "横恒"},
    {"hong",  "红洪宏"},
    {"hou",   "后厚候猴"},
    {"hu",    "户呼胡湖护"},
    {"hua",   "话花化画划"},
    {"huai",  "坏怀"},
    {"huan",  "还换欢环缓"},
    {"huang", "黄皇慌晃"},
    {"hui",   "会回灰挥恢"},
    {"hun",   "混婚昏"},
    {"huo",   "火或活货获"},
    {"ji",    "几机级计记既急"},
    {"jia",   "家加假价佳"},
    {"jian",  "见件简建间减"},
    {"jiang", "将讲江降奖"},
    {"jiao",  "叫教交较脚角"},
    {"jie",   "接解结街姐借"},
    {"jin",   "进今金近紧尽"},
    {"jing",  "经京精静竟惊"},
    {"jiong", "窘"},
    {"jiu",   "就九久酒旧救"},
    {"ju",    "局据举巨句具"},
    {"juan",  "卷捐"},
    {"jue",   "觉决绝角"},
    {"jun",   "军均君俊"},
    {"ka",    "卡咖"},
    {"kai",   "开"},
    {"kan",   "看砍刊"},
    {"kang",  "抗康扛"},
    {"kao",   "考靠烤"},
    {"ke",    "可克客课刻"},
    {"ken",   "肯"},
    {"kong",  "空控恐孔"},
    {"kou",   "口扣"},
    {"ku",    "哭苦库酷"},
    {"kua",   "夸跨"},
    {"kuai",  "快块筷"},
    {"kuan",  "宽款"},
    {"kuang", "况狂矿框"},
    {"kui",   "亏愧"},
    {"kun",   "困昆"},
    {"kuo",   "阔扩"},
    {"la",    "拉啦辣"},
    {"lai",   "来赖"},
    {"lan",   "蓝懒烂篮"},
    {"lang",  "浪狼朗"},
    {"lao",   "老劳牢"},
    {"le",    "了乐勒"},
    {"lei",   "类累雷泪"},
    {"leng",  "冷"},
    {"li",    "里理力立离利"},
    {"lian",  "连联脸练恋"},
    {"liang", "两亮量凉良"},
    {"liao",  "了料聊疗"},
    {"lie",   "列烈裂"},
    {"lin",   "林临邻"},
    {"ling",  "领零另灵铃"},
    {"liu",   "六流留刘"},
    {"long",  "龙隆"},
    {"lou",   "楼漏"},
    {"lu",    "路录露陆"},
    {"luan",  "乱"},
    {"lun",   "论轮"},
    {"luo",   "落罗络"},
    {"lv",    "绿旅律"},
    {"ma",    "吗马妈码骂"},
    {"mai",   "买卖麦"},
    {"man",   "满慢"},
    {"mang",  "忙盲茫"},
    {"mao",   "毛猫冒帽"},
    {"me",    "么"},
    {"mei",   "没每美妹梅"},
    {"men",   "们门闷"},
    {"meng",  "梦猛蒙"},
    {"mi",    "米密迷秘"},
    {"mian",  "面免棉眠"},
    {"miao",  "秒妙苗"},
    {"mie",   "灭"},
    {"min",   "民敏"},
    {"ming",  "明名命鸣"},
    {"mo",    "摸磨墨模默"},
    {"mou",   "某"},
    {"mu",    "目木母幕墓"},
    {"na",    "那拿哪纳"},
    {"nai",   "奶耐"},
    {"nan",   "难南男"},
    {"nao",   "脑闹"},
    {"ne",    "呢"},
    {"nei",   "内"},
    {"neng",  "能"},
    {"ni",    "你妮尼泥拟"},
    {"nian",  "年念粘"},
    {"niang", "娘"},
    {"niao",  "鸟尿"},
    {"nin",   "您"},
    {"ning",  "宁拧"},
    {"niu",   "牛扭"},
    {"nong",  "弄农浓"},
    {"nu",    "努怒奴"},
    {"nuan",  "暖"},
    {"nuo",   "诺挪"},
    {"nv",    "女"},
    {"o",     "哦"},
    {"ou",    "欧偶"},
    {"pa",    "怕爬趴"},
    {"pai",   "拍排牌派"},
    {"pan",   "盘判盼"},
    {"pang",  "旁胖"},
    {"pao",   "跑泡炮"},
    {"pei",   "陪配赔"},
    {"pen",   "喷盆"},
    {"peng",  "朋碰鹏"},
    {"pi",    "批皮屁疲"},
    {"pian",  "片篇偏"},
    {"piao",  "票漂飘"},
    {"pin",   "品拼贫"},
    {"ping",  "平评苹瓶"},
    {"po",    "破婆迫"},
    {"pu",    "普扑铺"},
    {"qi",    "起气七期其"},
    {"qia",   "恰"},
    {"qian",  "前钱千签浅"},
    {"qiang", "强墙抢"},
    {"qiao",  "巧桥敲"},
    {"qie",   "切且"},
    {"qin",   "亲琴勤"},
    {"qing",  "情清请青轻"},
    {"qiong", "穷"},
    {"qiu",   "求球秋"},
    {"qu",    "去取区趣"},
    {"quan",  "全权圈劝"},
    {"que",   "却确缺"},
    {"qun",   "群"},
    {"ran",   "然染燃"},
    {"rang",  "让"},
    {"rao",   "绕扰"},
    {"re",    "热"},
    {"ren",   "人认任忍仁"},
    {"reng",  "仍"},
    {"ri",    "日"},
    {"rong",  "容荣融"},
    {"rou",   "肉柔"},
    {"ru",    "如入"},
    {"ruan",  "软"},
    {"rui",   "锐瑞"},
    {"run",   "润"},
    {"ruo",   "若弱"},
    {"sa",    "撒洒"},
    {"sai",   "赛腮"},
    {"san",   "三散伞"},
    {"sang",  "桑嗓"},
    {"sao",   "扫嫂"},
    {"se",    "色涩"},
    {"sen",   "森"},
    {"sha",   "沙杀傻"},
    {"shai",  "晒"},
    {"shan",  "山善闪衫"},
    {"shang", "上商伤赏"},
    {"shao",  "少烧稍"},
    {"she",   "社设舍蛇"},
    {"shen",  "深身神甚什"},
    {"sheng", "生声省胜升"},
    {"shi",   "是时十事实"},
    {"shou",  "手收受首守"},
    {"shu",   "书数输树术"},
    {"shua",  "刷"},
    {"shuai", "帅摔"},
    {"shuan", "栓"},
    {"shuang","双爽"},
    {"shui",  "水谁睡税"},
    {"shun",  "顺"},
    {"shuo",  "说"},
    {"si",    "四死思司丝"},
    {"song",  "送松宋"},
    {"sou",   "搜"},
    {"su",    "素速苏诉"},
    {"suan",  "算酸"},
    {"sui",   "虽随岁碎"},
    {"sun",   "孙损"},
    {"suo",   "所锁索缩"},
    {"ta",    "他她它塔"},
    {"tai",   "太台抬态"},
    {"tan",   "谈弹探坦"},
    {"tang",  "糖躺汤堂"},
    {"tao",   "套讨逃桃"},
    {"te",    "特"},
    {"teng",  "疼腾"},
    {"ti",    "题提体替踢"},
    {"tian",  "天田甜添"},
    {"tiao",  "条跳调"},
    {"tie",   "铁贴"},
    {"ting",  "听停挺厅"},
    {"tong",  "同通痛统童"},
    {"tou",   "头投偷"},
    {"tu",    "图土突途"},
    {"tuan",  "团"},
    {"tui",   "退推腿"},
    {"tun",   "吞"},
    {"tuo",   "拖脱托"},
    {"wa",    "挖娃哇"},
    {"wai",   "外歪"},
    {"wan",   "完万晚玩弯"},
    {"wang",  "王往忘网望"},
    {"wei",   "为位未味威微"},
    {"wen",   "问文闻温稳"},
    {"weng",  "翁"},
    {"wo",    "我握窝"},
    {"wu",    "无五物务武午"},
    {"xi",    "西系喜细希洗"},
    {"xia",   "下夏吓虾"},
    {"xian",  "先现显线闲"},
    {"xiang", "想相向像香"},
    {"xiao",  "小笑消效晓"},
    {"xie",   "写些谢鞋协"},
    {"xin",   "心新信辛"},
    {"xing",  "行性星型醒"},
    {"xiong", "兄熊胸"},
    {"xiu",   "修秀休"},
    {"xu",    "需许续须"},
    {"xuan",  "选宣悬"},
    {"xue",   "学雪血"},
    {"xun",   "寻训迅"},
    {"ya",    "呀压牙押"},
    {"yan",   "眼言严烟演"},
    {"yang",  "样养阳洋"},
    {"yao",   "要药摇腰"},
    {"ye",    "也夜业叶野"},
    {"yi",    "一已以意易"},
    {"yin",   "因音银引印"},
    {"ying",  "应英影赢迎"},
    {"yo",    "哟"},
    {"yong",  "用永勇拥"},
    {"you",   "有又由右友"},
    {"yu",    "与于语雨育"},
    {"yuan",  "元员远原圆"},
    {"yue",   "月越约悦"},
    {"yun",   "云运允"},
    {"za",    "咋杂扎"},
    {"zai",   "在再载"},
    {"zan",   "赞暂咱"},
    {"zang",  "脏"},
    {"zao",   "早造遭澡"},
    {"ze",    "则责"},
    {"zei",   "贼"},
    {"zen",   "怎"},
    {"zeng",  "增赠"},
    {"zha",   "炸扎眨"},
    {"zhai",  "摘窄债"},
    {"zhan",  "站占战展"},
    {"zhang", "张长章掌涨"},
    {"zhao",  "找照招兆"},
    {"zhe",   "这着者折"},
    {"zhen",  "真阵振针"},
    {"zheng", "正整政争证"},
    {"zhi",   "之只知直指"},
    {"zhong", "中重钟终众"},
    {"zhou",  "周州轴皱"},
    {"zhu",   "主住注助祝"},
    {"zhua",  "抓"},
    {"zhuan", "转专赚"},
    {"zhuang","装壮状"},
    {"zhui",  "追坠"},
    {"zhun",  "准"},
    {"zhuo",  "桌着捉"},
    {"zi",    "子自字紫资"},
    {"zong",  "总宗纵"},
    {"zou",   "走奏"},
    {"zu",    "组族足祖"},
    {"zuan",  "钻"},
    {"zui",   "最嘴醉"},
    {"zun",   "尊遵"},
    {"zuo",   "做作坐左座"},
};

/*
 * 词组表：hz 才是真正的一个词（"nihao" -> "你好"）。
 *
 * 为什么必须和上面的单字表分开：
 *   单字表的 hz 是"同一个拼音的多个候选字"，比如 "ya" -> "呀压牙押"，
 *   它本身就有 12 个字节；如果靠"hz 超过 3 字节就是词组"来判断，
 *   这张候选字串会被当成一个词组，整个 "呀压牙押" 就挤进一个按钮里。
 *   所以判定依据只能是"在哪张表"，不能是字符串长度。
 *
 * 要加词就在这张表里加一行。
 */
static const py_item_t g_py_words[] = {
    {"nihao",      "你好"},
    {"xiexie",     "谢谢"},
    {"zaijian",    "再见"},
    {"duibuqi",    "对不起"},
    {"meiguanxi",  "没关系"},
    {"wanan",      "晚安"},
    {"zaoan",      "早安"},
    {"pengyou",    "朋友"},
    {"xihuan",     "喜欢"},
    {"keai",       "可爱"},
    {"piaoliang",  "漂亮"},
    {"meili",      "美丽"},
    {"jianchi",    "坚持"},
    {"jiayou",     "加油"},
    {"xinku",      "辛苦"},
    {"mafan",      "麻烦"},
    {"bangmang",   "帮忙"},
    {"zhichi",     "支持"},
    {"lihai",      "厉害"},
    {"haode",      "好的"},
    {"shenme",     "什么"},
    {"zenme",      "怎么"},
    {"weishenme",  "为什么"},
    {"xianzai",    "现在"},
    {"mingtian",   "明天"},
    {"zuotian",    "昨天"},
    {"jintian",    "今天"},
    {"shijian",    "时间"},
    {"gongzuo",    "工作"},
    {"xuexi",      "学习"},
    {"shenghuo",   "生活"},
    {"jiaqi",      "假期"},
    {"lvxing",     "旅行"},
    {"yinyue",     "音乐"},
    {"dianying",   "电影"},
    {"youxi",      "游戏"},
    {"cheliang",   "车辆"},
    {"daohang",    "导航"},
    {"tianqi",     "天气"},
    {"yubao",      "预报"},
    {"wendu",      "温度"},
    {"zhongguo",   "中国"},
    {"jiaotong",   "交通"},
    {"chushi",     "厨师"},
    {"meishi",     "美食"},
    {"heping",     "和平"},
    {"shengri",    "生日"},
    {"zhufu",      "祝福"},
    {"kaixin",     "开心"},
    {"gaoxing",    "高兴"},
    {"nanguo",     "难过"},
    {"shengqi",    "生气"},
    {"danxin",     "担心"},
    {"fangxin",    "放心"},
    {"ziji",       "自己"},
    {"dajia",      "大家"},
    {"xiongdi",    "兄弟"},
    {"tongshi",    "同事"},
    {"laoban",     "老板"},
    {"kehu",       "客户"},
    {"xiangmu",    "项目"},
    {"jihua",      "计划"},
    {"wenti",      "问题"},
    {"banfa",      "办法"},
    {"jieguo",     "结果"},
    {"yuanyin",    "原因"},
    {"qingkuang",  "情况"},
    {"fangfa",     "方法"},
    {"mubiao",     "目标"},
    {"jinbu",      "进步"},
    {"nuli",       "努力"},
    {"chenggong",  "成功"},
    {"shibai",     "失败"},
    {"jixu",       "继续"},
    {"kaishi",     "开始"},
    {"jieshu",     "结束"},
    {"dengdai",    "等待"},
    {"huanying",   "欢迎"},
    {"guanzhu",    "关注"},
    {"fenxiang",   "分享"},
    {"liuyan",     "留言"},
    {"xiaoxi",     "消息"},
    {"lianxi",     "联系"},
    {"dianhua",    "电话"},
    {"shouji",     "手机"},
    {"diannao",    "电脑"},
    {"wangluo",    "网络"},
    {"fuwuqi",     "服务器"},
    {"shuju",      "数据"},
    {"chengxu",    "程序"},
    {"daima",      "代码"},
    {"kaifa",      "开发"},
    {"ceshi",      "测试"},
    {"wanzheng",   "完整"},
    {"jiance",     "检测"},
    {"guzhang",    "故障"},
    {"weixiu",     "维修"},
    {"shengji",    "升级"},
    {"banben",     "版本"},
    {"xiazai",     "下载"},
    {"anzhuang",   "安装"},
    {"peizhi",     "配置"},
    {"shezhi",     "设置"},
    {"denglu",     "登录"},
    {"zhuce",      "注册"},
    {"mima",       "密码"},
    {"zhanghao",   "账号"},
    {"yonghu",     "用户"},
    {"mingzi",     "名字"},
    {"touxiang",   "头像"},
    {"qianming",   "签名"},
    {"biaoqing",   "表情"},
    {"zhuangtai",  "状态"},
    {"shuaxin",    "刷新"},
    {"guanbi",     "关闭"},
    {"dakai",      "打开"},
    {"baocun",     "保存"},
    {"quxiao",     "取消"},
    {"queren",     "确认"},
    {"tijiao",     "提交"},
    {"fason",      "发送"},
    {"jieshou",    "接收"},
    {"zaixian",    "在线"},
    {"lixian",     "离线"},
    {"jiahao",     "加号"},
    {"shanchu",    "删除"},
    {"tianjia",    "添加"},
    {"xiugai",     "修改"},
    {"bianji",     "编辑"},
    {"chakan",     "查看"},
    {"fanhui",     "返回"},
    {"shouye",     "首页"},
    {"zhuyao",     "主要"},
    {"zhuyi",      "注意"},
    {"zhunbei",    "准备"},
    {"yixia",      "一下"},
    {"yijing",     "已经"},
    {"haizai",     "还在"},
    {"zhende",     "真的"},
    {"queshi",     "确实"},
    {"dangran",    "当然"},
    {"qishi",      "其实"},
    {"suoyi",      "所以"},
    {"danshi",     "但是"},
    {"erqie",      "而且"},
    {"huozhe",     "或者"},
    {"yinhang",    "银行"},
    {"gongsi",     "公司"},
    {"xuexiao",    "学校"},
    {"yiyuan",     "医院"},
    {"jiudian",    "酒店"},
    {"canting",    "餐厅"},
    {"chaoshi",    "超市"},
    {"chepai",     "车牌"},
    {"sudi",       "速度"},
    {"lucheng",    "路程"},
    {"ranliao",    "燃料"},
    {"jiayouzhan", "加油站"},
};

const int g_py_dict_n = (int)(sizeof(g_py_dict) / sizeof(g_py_dict[0]));
static const int g_py_words_n =
    (int)(sizeof(g_py_words) / sizeof(g_py_words[0]));

/*
 * 精确匹配只查词组表。
 *
 * 单字表不能进这里：它的 hz 是"同一拼音的一串候选字"，
 * 打 "ya" 时返回 "呀压牙押" 会被调用方当成一个词整个上屏。
 * 单字要走 pinyin_prefix_collect，那里会把候选字拆成一个个独立的字。
 */
const char *pinyin_lookup(const char *py)
{
    int i;
    if (py == NULL || py[0] == '\0')
        return NULL;

    for (i = 0; i < g_py_words_n; i++) {
        if (strcmp(g_py_words[i].py, py) == 0)
            return g_py_words[i].hz;
    }
    return NULL;
}

/*
 * 前缀匹配：扫单字表，把每个命中项的候选字串拆成单个汉字往 out 里放。
 *
 * 关键改动是"拆"：以前直接 memcpy 3 字节，只取每项的第一个字，
 * 而且把 hz 不是 3 字节的项整条跳过 —— 结果几乎全部单字项都被跳过了，
 * 打 "y" 只能剩一个 "哟"。现在逐字拆开，候选才完整。
 */
int pinyin_prefix_collect(const char *py, char *out, int out_len, int max)
{
    int i;
    int cnt  = 0;
    int used = 0;
    size_t n;

    if (py == NULL || out == NULL || out_len < 4 || max <= 0)
        return 0;

    n = strlen(py);

    for (i = 0; i < g_py_dict_n && cnt < max; i++) {
        const py_item_t *it = &g_py_dict[i];
        int j;

        if (strncmp(it->py, py, n) != 0)
            continue;

        /* hz 里每个汉字都是独立候选，逐个处理 */
        for (j = 0; it->hz[j] != '\0' && cnt < max; j += 3) {
            int k;
            bool dup = false;

            /* 同一个字可能在多个拼音项里出现，去重 */
            for (k = 0; k < used; k += 3) {
                if (memcmp(out + k, it->hz + j, 3) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup)
                continue;

            if (used + 4 > out_len) {
                /* 装不下了，先把字符串收尾再退出，避免 out 没有终止符 */
                out[used] = '\0';
                return cnt;
            }

            memcpy(out + used, it->hz + j, 3);
            used += 3;
            cnt++;
        }
    }

    out[used] = '\0';
    return cnt;
}

int pinyin_word_prefix(const char *py, const char **out, int max)
{
    int i;
    int cnt = 0;
    size_t n;

    if (py == NULL || py[0] == '\0' || out == NULL || max <= 0)
        return 0;

    n = strlen(py);

    /* 只扫词组表，这里不再需要靠长度判断"是不是词" */
    for (i = 0; i < g_py_words_n && cnt < max; i++) {
        if (strncmp(g_py_words[i].py, py, n) != 0)
            continue;

        out[cnt++] = g_py_words[i].hz;
    }

    return cnt;
}