#
# Makefile - 用户态静态库构建
#

AR      := ar
CC      := gcc
CFLAGS  := -Wall -Wextra -O2 -I../include
ARFLAGS := rcs

LIB_SRC := rt_timer_lib.c
LIB_OBJ := $(LIB_SRC:.c=.o)
LIB     := librt_timer.a

.PHONY: all clean

all: $(LIB)

$(LIB_OBJ): $(LIB_SRC)
	$(CC) $(CFLAGS) -c -o $@ $<

$(LIB): $(LIB_OBJ)
	$(AR) $(ARFLAGS) $@ $^

clean:
	rm -f $(LIB_OBJ) $(LIB)