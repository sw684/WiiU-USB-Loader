# Builds the code the app puts into IOSU (patch.c) and writes it to ../source/ios_patch_bin.h. Needs devkitARM.
# The header is in the repository, so this is only needed after changing patch.c or the structures in ios_patch.h.
CC      := $(or $(DEVKITARM),/opt/devkitpro/devkitARM)/bin/arm-none-eabi-gcc
OBJCOPY := $(or $(DEVKITARM),/opt/devkitpro/devkitARM)/bin/arm-none-eabi-objcopy
FLAGS   := -std=gnu11 -Os -Wall -Wextra -Werror -mbig-endian -mcpu=arm926ej-s -marm -mfloat-abi=soft -fpie \
           -fno-builtin -fno-tree-loop-distribute-patterns -fno-jump-tables -ffreestanding -nostdlib -Wl,-T,link.ld

../source/ios_patch_bin.h: patch.c link.ld Makefile ../source/ios_patch.h
	$(CC) $(FLAGS) -Wl,--defsym=BASE=0 patch.c -o a.elf -lgcc
	$(CC) $(FLAGS) -Wl,--defsym=BASE=0x1D000000 patch.c -o b.elf -lgcc
	$(OBJCOPY) -O binary a.elf a.bin
	$(OBJCOPY) -O binary b.elf b.bin
	cmp a.bin b.bin # the same code at two addresses: it runs anywhere
	(echo "// Made from ios/patch.c by make -C ios. Don't edit."; \
	 echo "static const unsigned char ios_patch_bin[] __attribute__((aligned(0x40))) = {"; \
	 od -An -v -tx1 a.bin | sed 's/ \([0-9a-f][0-9a-f]\)/0x\1,/g'; echo "};") > $@

clean:
	rm -f a.elf b.elf a.bin b.bin
