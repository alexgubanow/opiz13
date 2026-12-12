# Out-of-tree build against the running kernel's headers
# (Armbian: sudo apt install linux-headers-current-sunxi64).
KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install: all
	sudo $(MAKE) -C $(KDIR) M=$(CURDIR) modules_install
	sudo depmod -a
