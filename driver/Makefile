# Makefile cho sbpipe.ko
#
#   make                 -> sbpipe.ko (ban dung)
#   make faults          -> build/fault{1,2,3}/sbpipe.ko (ban loi co chu dich)
#   make W=1             -> bat them canh bao cua Kbuild
#
# Mac dinh build cheo cho QEMU ARM64 (virt) voi kernel Linux 7.0.
# Co the ghi de: make KDIR=/lib/modules/$(uname -r)/build ARCH= CROSS_COMPILE=

ifneq ($(KERNELRELEASE),)
# --- duoc Kbuild goi lai ---
obj-m := sbpipe.o
SBPIPE_FAULT ?= 0
ccflags-y += -DSBPIPE_FAULT=$(SBPIPE_FAULT)

else
# --- goi tu dong lenh ---
KDIR          ?= $(HOME)/sbpipe-env/linux-7.0.14
ARCH          ?= arm64
CROSS_COMPILE ?= aarch64-linux-gnu-
FAULTS        := 1 2 3
KMAKE          = $(MAKE) -C $(KDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE)

.PHONY: all faults clean

all:
	$(KMAKE) M=$(CURDIR) modules

faults:
	@for f in $(FAULTS); do \
		mkdir -p build/fault$$f && \
		cp sbpipe.c build/fault$$f/ && \
		echo 'obj-m := sbpipe.o' > build/fault$$f/Makefile && \
		$(KMAKE) M=$(CURDIR)/build/fault$$f \
			ccflags-y=-DSBPIPE_FAULT=$$f modules || exit 1; \
	done

clean:
	$(KMAKE) M=$(CURDIR) clean
	rm -rf build
endif
