# gubrstack for the GBA. Runs inside the GBA homebrew toolchain image (devkitARM r68 + libtonc 1.4.5,
# roms/homebrew-gba/Dockerfile); use ../../build-gba.sh from the host. Output: build/gubrstack.gba.
DEVKITPRO ?= /opt/devkitpro
CC      := arm-none-eabi-gcc
OBJCOPY := arm-none-eabi-objcopy
ARCH    := -mcpu=arm7tdmi -mtune=arm7tdmi -mthumb-interwork
CFLAGS  := $(ARCH) -O2 -std=gnu17 -Wall -Wextra -Wno-unused-parameter -ffunction-sections -fdata-sections \
           -I$(DEVKITPRO)/libtonc/include -ffile-prefix-map=$(CURDIR)=gubrstack $(EXTRA)
LDFLAGS := $(ARCH) -mthumb -specs=gba.specs -Wl,--gc-sections -Wl,--build-id=none -Wl,-Map,build/gubrstack.map \
           -L$(DEVKITPRO)/libtonc/lib
OBJS    := build/main.iwram.o build/bg.o build/sound.o build/render.iwram.o

all: build/gubrstack.gba

build/%.o: %.c gs.h Makefile
	@mkdir -p build
	$(CC) $(CFLAGS) -mthumb -c $< -o $@

# ARM code in IWRAM: the renderer, and the per-frame game code (main.c; the linker script places every
# *iwram.* object there).
build/render.iwram.o: render.iwram.c gs.h Makefile
	@mkdir -p build
	$(CC) $(CFLAGS) -marm -mlong-calls -c $< -o $@

build/main.iwram.o: main.c gs.h Makefile
	@mkdir -p build
	$(CC) $(CFLAGS) -marm -mlong-calls -c $< -o $@

build/gubrstack.elf: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) -ltonc -lm

build/gubrstack.gba: build/gubrstack.elf
	$(OBJCOPY) -O binary $< $@
	gbafix $@ '-tGUBRSTACK RX' -cGSTE -m00 -r0

clean:
	rm -rf build

.PHONY: all clean
