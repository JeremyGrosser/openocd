# SPDX-License-Identifier: GPL-2.0-or-later

BIN2C = ../../../../src/helper/bin2char.sh

CROSS_COMPILE ?= arm-none-eabi-

CC=$(CROSS_COMPILE)gcc
OBJCOPY=$(CROSS_COMPILE)objcopy
OBJDUMP=$(CROSS_COMPILE)objdump
NM=$(CROSS_COMPILE)nm

AFLAGS = -static -nostartfiles -nostdlib -mlittle-endian -Wa,-EL -Wl,-Ttext=0

all: f021_write.inc

.PHONY: clean

.INTERMEDIATE: f021_write.elf f021_write.bin

%.elf: %.S
	$(CC) $(AFLAGS) $< -o $@

%.lst: %.elf
	$(OBJDUMP) -S $< > $@

%.bin: %.elf
	$(OBJCOPY) -Obinary $< $@

%.inc: %.bin %.elf
	$(BIN2C) < $< > $@
	printf '#define F021_WRITE_EXIT_OFFSET 0x%s\n' `$(NM) $*.elf | sed -n 's/^\([0-9a-f]*\) T exit$$/\1/p'` >> $@

clean:
	-rm -f *.elf *.lst *.bin *.inc
