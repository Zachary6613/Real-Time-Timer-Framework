#
# Makefile - 测试用例构建
#

CC      := gcc
CFLAGS  := -Wall -Wextra -O2 -I../include
LDFLAGS := -L../user_lib -lrt_timer -lpthread

TEST_SRCS := $(wildcard *.c)
TEST_BINS := $(TEST_SRCS:.c=)

.PHONY: all clean

all: $(TEST_BINS)

%: %.c ../user_lib/librt_timer.a
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) -lm

clean:
	rm -f $(TEST_BINS)