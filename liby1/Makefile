# Compatibility wrapper Makefile: liby1 has been superseded by InniLib (../innilib).
# Builds InniLib and mirrors libinni.a/.so into liby1/build/liby1.a/.so for legacy callers.
DEVICE        ?= y1
CROSS_COMPILE ?= arm-linux-gnueabihf-

.PHONY: all clean examples

all:
	$(MAKE) -C ../innilib DEVICE=$(DEVICE) CROSS_COMPILE=$(CROSS_COMPILE)
	mkdir -p build
	cp -f ../innilib/build/libinni.a  build/liby1.a
	cp -f ../innilib/build/libinni.so build/liby1.so

examples:
	$(MAKE) -C ../innilib DEVICE=$(DEVICE) CROSS_COMPILE=$(CROSS_COMPILE) examples

clean:
	rm -rf build
	$(MAKE) -C ../innilib clean
