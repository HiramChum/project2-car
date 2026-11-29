#
# Makefile
#
CROSS_COMPILE ?=
ifeq ($(origin CC),environment)
else ifeq ($(origin CROSS_COMPILE),environment)
  CC := $(CROSS_COMPILE)gcc
else
  CC := gcc
endif
LVGL_DIR_NAME ?= lvgl
LVGL_DIR ?= ${shell pwd}
CFLAGS ?= -O3 -g0 -I$(LVGL_DIR)/ -I$(LVGL_DIR)/my_styles/inc/ -I$(LVGL_DIR)/ui/ -Wall -Wshadow -Wundef -Wmissing-prototypes -Wno-discarded-qualifiers -Wall -Wextra -Wno-unused-function -Wno-error=strict-prototypes -Wpointer-arith -fno-strict-aliasing -Wno-error=cpp -Wuninitialized -Wmaybe-uninitialized -Wno-unused-parameter -Wno-missing-field-initializers -Wtype-limits -Wsizeof-pointer-memaccess -Wno-format-nonliteral -Wno-cast-qual -Wunreachable-code -Wno-switch-default -Wreturn-type -Wmultichar -Wformat-security -Wno-ignored-qualifiers -Wno-error=pedantic -Wno-sign-compare -Wno-error=missing-prototypes -Wdouble-promotion -Wclobbered -Wdeprecated -Wempty-body -Wtype-limits -Wshift-negative-value -Wstack-usage=2048 -Wno-unused-value -Wno-unused-parameter -Wno-missing-field-initializers -Wuninitialized -Wmaybe-uninitialized -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wtype-limits -Wsizeof-pointer-memaccess -Wno-format-nonliteral -Wpointer-arith -Wno-cast-qual -Wmissing-prototypes -Wunreachable-code -Wno-switch-default -Wreturn-type -Wmultichar -Wno-discarded-qualifiers -Wformat-security -Wno-ignored-qualifiers -Wno-sign-compare
LDFLAGS ?= -lm -pthread
# -pthread 同时要加到 CFLAGS：它会让编译器定义 _REENTRANT，
# 打开 glibc 里线程安全的那套宏。只加在链接是不够的。
CFLAGS += -pthread
BIN = demo

# ---- 显示后端选择 ----
#   make          -> fbdev，直接刷 /dev/fb0（板子上用）
#   make SDL=1    -> SDL 窗口，桌面里开个窗口（PC 上调试用）
# 两者共用同一份 UI 代码，只是驱动层不同。
SDL ?= 0
ifeq ($(SDL),1)
  CFLAGS += -DUSE_SDL=1 -DUSE_FBDEV=0 -DUSE_EVDEV=0
  LDFLAGS += -lSDL2
endif

# ============ 常用命令速查 ============
# 下面三条覆盖了你日常所有场景。共同的前提：新开终端或重连 SSH 后，
# 都要先敲一次切工具链的脚本（rk3568），否则 CC 还是本机 gcc，
# 会静默编出 x86 版本，拷到板子上根本跑不起来。
#
#   1) 本机开窗口调试（SDL 后端，x86）
#        make clean && make SDL=1
#
#   2) 编板子用的动态版（快，几分钟）
#        rk3568
#        make clean && make
#
#   3) 编板子用的静态版（慢，全量重编）
#        rk3568
#        make static
#
# 为什么每条都要带 clean：
#   这个 Makefile 没有 chat 那套 .cc_stamp 机制，make 只看 .o 的时间戳。
#   切换编译器之后旧的 .o 不会被判定失效，于是拿 x86 的 .o 去链接 aarch64，
#   报 "architecture of input file is incompatible"。clean 是唯一的解法。
#   反方向（板子 -> 本机）尤其容易忘，因为 static 目标内部自带 clean，
#   而 make SDL=1 不带，必须自己加。
#
# 该用 2 还是 3：
#   先试 2。板子系统若和工具链是同一套 buildroot 配出来的，glibc 版本天然一致，
#   动态版直接能跑。只有板子上报 "GLIBC_2.xx not found" 时才需要 3。
#   静态链接 glibc 会刷一堆 getpwnam 之类的 warning，那是正常的，不是错误。
#
# 验证产物（编完必查，这是唯一能确认没编错的办法）：
#   file demo
#   要看到 ARM aarch64。用 static 编的还应带 statically linked。
#   注意产物叫 demo，但 demo 不是目标名（它只是 BIN 变量的值），
#   所以只能写 make 或 make all，写 make demo 会报 No rule to make target。
# ======================================

#Collect the files to compile
MAINSRC = ./main.c

include $(LVGL_DIR)/lvgl/lvgl.mk
include $(LVGL_DIR)/lv_drivers/lv_drivers.mk

# lvgl.mk 会连带 include demos/lv_demos.mk，而它是用 find 扫整个 demos 目录，
# 把 benchmark/music/stress/keypad 也全扫进来。可 lv_conf.h 里这四个开关都是 0，
# 它们的 .c 内部有 #if 保护，编出来是空对象 —— 白白多编 50 多个文件。
# 更要命的是：这些 .o 一旦被 clean 删掉、make 又没及时补编，链接阶段就会报
# "xxx.o: 没有那个文件或目录"。干脆不要它们。
# widgets 保留：lv_conf.h 里 LV_USE_DEMO_WIDGETS=1。
#
# 注意：每个 filter-out 必须写成独立的一行。
# 把多个 pattern 用反斜杠续行塞进一个 filter-out 里，make 会把续行后面的
# pattern 当成"正文"的一部分，CSRCS 里于是混进 ".../demos/music/%," 这种
# 伪文件名，链接时报"没有规则可制作目标 .../music/%,"。已实测确认。
CSRCS := $(filter-out $(LVGL_DIR)/$(LVGL_DIR_NAME)/demos/benchmark/%,$(CSRCS))
CSRCS := $(filter-out $(LVGL_DIR)/$(LVGL_DIR_NAME)/demos/music/%,$(CSRCS))
CSRCS := $(filter-out $(LVGL_DIR)/$(LVGL_DIR_NAME)/demos/stress/%,$(CSRCS))
CSRCS := $(filter-out $(LVGL_DIR)/$(LVGL_DIR_NAME)/demos/keypad_encoder/%,$(CSRCS))

# lv_drivers.mk 的 wildcard 不包含 sdl/ 目录，这里补上。
# sdl.c 内部有 #if USE_SDL 保护，SDL=0 时编出来是空文件，无害。
CSRCS += $(wildcard $(LVGL_DIR)/lv_drivers/sdl/*.c)

CSRCS +=$(LVGL_DIR)/mouse_cursor_icon.c 
# CSRCS += $(LVGL_DIR)/lvgl/my_styles/src/test_ani_style_1.c
CSRCS += $(wildcard $(LVGL_DIR)/my_styles/src/*.c)
CSRCS += $(wildcard $(LVGL_DIR)/ui/*.c)
CSRCS += $(wildcard $(LVGL_DIR)/ui/screens/*.c)

OBJEXT ?= .o

AOBJS = $(ASRCS:.S=$(OBJEXT))
COBJS = $(CSRCS:.c=$(OBJEXT))

MAINOBJ = $(MAINSRC:.c=$(OBJEXT))

SRCS = $(ASRCS) $(CSRCS) $(MAINSRC)
OBJS = $(AOBJS) $(COBJS)

## MAINOBJ -> OBJFILES

all: default

# -MMD -MP：让编译器顺手生成 .d 依赖文件。
# 没有这个，改了 lv_conf.h 这种头文件，make 会认为 .o 都是新的，
# 一个都不重编，最后链接出来的还是旧代码 —— 改了半天等于没改。
%.o: %.c
	@$(CC)  $(CFLAGS) -MMD -MP -c $< -o $@
	@echo "CC $<"
    
default: $(AOBJS) $(COBJS) $(MAINOBJ)
	$(CC) -o $(BIN) $(MAINOBJ) $(AOBJS) $(COBJS) $(LDFLAGS)

DEP = $(COBJS:.o=.d) $(MAINOBJ:.o=.d)

# 静态链接版：板子上 glibc 版本和工具链不一致时用。
# 三件事必须注意：
#   1. 这个 Makefile 没有 chat 那套 .cc_stamp 机制，切换编译器后 .o 不会自动失效，
#      所以先 clean，否则会拿 x86 的 .o 去链接 aarch64，报 architecture 不兼容。
#   2. LDFLAGS 里本来就装着 -lm -pthread，命令行赋值是整体覆盖，
#      必须把它们一起写回来，否则 pow 又会找不到。
#   3. 这里写 all 而不是 demo：这个 Makefile 没有名为 demo 的目标，
#      demo 只是 BIN 变量的值（产物文件名）。
static:
	$(MAKE) clean
	$(MAKE) LDFLAGS="-static -lm -pthread" all

clean:
	rm -f $(BIN) $(AOBJS) $(COBJS) $(MAINOBJ) $(DEP)
-include $(DEP)