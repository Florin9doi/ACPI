CC      = gcc
CFLAGS  = -std=c11 -O2 -Wall -Wextra -ffreestanding -fPIE -fvisibility=hidden \
          -mno-red-zone -mgeneral-regs-only -fno-stack-protector -fcf-protection=none \
          -fno-asynchronous-unwind-tables -fno-tree-loop-distribute-patterns $(EXTRA)

unlock.efi: unlock.c reloc.S efi.lds
	$(CC) $(CFLAGS) -c unlock.c -o unlock.o
	$(CC) -c reloc.S -o reloc.o
	ld -nostdlib -static -z noexecstack -z max-page-size=4096 -T efi.lds unlock.o reloc.o -o unlock.elf
	objcopy -O efi-app-x86_64 -j .text -j .data -j .reloc unlock.elf $@
	rm -f unlock.o reloc.o unlock.elf

clean:
	rm -f unlock.efi unlock.o reloc.o unlock.elf
