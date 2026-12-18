# dblv_shmem: shared memory for RDMA in a confidential VM. See dblv_shmem.c.
#   make            builds dblv_shmem.ko for the running kernel
#   make KDIR=...   for another kernel's build directory
obj-m := dblv_shmem.o

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
