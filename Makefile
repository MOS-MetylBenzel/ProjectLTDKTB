obj-m += sbpipe.o sbpipe_buggy.o
KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all: module test

module:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

test: test_sbpipe.c
	gcc -O2 -Wall -Wextra -pthread test_sbpipe.c -o test_sbpipe

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f test_sbpipe
