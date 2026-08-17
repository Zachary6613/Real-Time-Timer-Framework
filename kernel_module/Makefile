obj-m := rt_timer.o
rt_timer-y := rt_timer_core.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

install:
	sudo insmod rt_timer.ko

remove:
	sudo rmmod rt_timer.ko