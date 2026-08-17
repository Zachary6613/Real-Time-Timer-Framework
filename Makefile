PHONY: all kernel user_lib test clean install remove

all: kernel user_lib

kernel:
	$(MAKE) -C kernel_module

user_lib:
	$(MAKE) -C user_lib

test: user_lib
	$(MAKE) -C test

install:
	$(MAKE) -C kernel_module install

remove:
	$(MAKE) -C kernel_module remove

clean:
	$(MAKE) -C kernel_module clean
	$(MAKE) -C user_lib clean
	$(MAKE) -C test clean