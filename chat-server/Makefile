CROSS_COMPILE ?=

ifeq ($(origin CC),environment)
  # 环境脚本直接 export CC 了，就用它
else ifeq ($(origin CROSS_COMPILE),environment)
  # 环境脚本 export 的是 CROSS_COMPILE 前缀，拼出编译器名
  CC := $(CROSS_COMPILE)gcc
else
  # 什么都没 source，用本机 gcc
  CC := gcc
endif

CFLAGS  ?= -Wall -Wextra -O2 -pthread

# LDFLAGS 放"链接器选项"（-static 这类），LDLIBS 放"要连的库"（-lm 这类）。
# 两者必须分开：static/host 目标会覆盖 LDFLAGS，
# 如果 -lm 也写在 LDFLAGS 里，就会被一起覆盖掉，
# 结果 cJSON.c 里的 pow/fabs/floor 全变成 undefined reference to `pow'。
LDFLAGS ?=
LDLIBS  ?= -lm -pthread

BIN    = chat_server chat_client
STAMP  = .cc_stamp

# 两个程序共用的源文件 / 头文件。
# 以后加新文件（比如 http.c）只改这两行，server 和 client 两边同时生效，
# 不会出现"改了一处、忘了另一处"。
# 头文件也必须列进依赖，否则改了 .h 之后 make 会认为不用重编，编出来还是旧代码。
COMMON_SRCS = cJSON.c
COMMON_HDRS = cJSON.h

all: $(BIN)

# 记录上次用的"编译器 + 链接方式"，两者任一变化都触发重编。
#
# 只记 $(CC) 是不够的：make 只认文件时间戳，看不见 LDFLAGS 这个变量。
# 所以以前 make 之后接 make static，会被告知 "up to date"，编出来的还是动态版，
# 拷到板子上才报 glibc 版本错，而且全程没有任何报错提示，极难排查。
# 把 LDFLAGS 一起写进 stamp，静态/动态切换就能自动重编，不必先 make clean。
$(STAMP): FORCE
	@echo '$(CC) $(LDFLAGS)' | cmp -s - $@ 2>/dev/null || echo '$(CC) $(LDFLAGS)' > $@

FORCE:

chat_server: server.c $(COMMON_SRCS) $(COMMON_HDRS) Makefile $(STAMP)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ server.c $(COMMON_SRCS) $(LDLIBS)

chat_client: client.c chat_queue.h $(COMMON_SRCS) $(COMMON_HDRS) Makefile $(STAMP)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ client.c $(COMMON_SRCS) $(LDLIBS)

# 只静态编译客户端，不会把本机的 chat_server 覆盖成交叉版本
static:
	$(MAKE) LDFLAGS="-static" chat_client

# 恢复本机 x86 版本（交叉编译后想在本机再跑服务器时用）
host:
	$(MAKE) CC=gcc LDFLAGS=

info:
	@echo "编译器 : $(CC)"
	@echo "CFLAGS : $(CFLAGS)"
	@echo "LDFLAGS: $(LDFLAGS)"
	@echo "LDLIBS : $(LDLIBS)"
	@echo "COMMON : $(COMMON_SRCS)"

clean:
	rm -f $(BIN) $(STAMP)

.PHONY: all static host info clean FORCE