# PartMgr.efi - build with gnu-efi (Arch: pacman -S gnu-efi; Debian/Ubuntu: apt install gnu-efi)
EFIINC ?= /usr/include/efi
EFILIB ?= /usr/lib
CFLAGS = -I$(EFIINC) -I$(EFIINC)/x86_64 -DGNU_EFI_USE_MS_ABI -fno-stack-protector -fpic -fshort-wchar \
         -mno-red-zone -maccumulate-outgoing-args -ffreestanding -Os -Wall -Wno-pointer-sign -Wno-misleading-indentation
LDFLAGS = -nostdlib -znocombreloc -shared -Bsymbolic -T $(EFILIB)/elf_x86_64_efi.lds
CRT0 = $(firstword $(wildcard $(EFILIB)/crt0-efi-x86_64.o $(EFILIB)/gnuefi/crt0-efi-x86_64.o))
LDS  = $(firstword $(wildcard $(EFILIB)/elf_x86_64_efi.lds $(EFILIB)/gnuefi/elf_x86_64_efi.lds))

PartMgr.efi: PartMgr.so
	objcopy -j .text -j .sdata -j .data -j .rodata -j .dynamic -j .dynsym -j .rel -j .rela -j '.rel.*' -j '.rela.*' \
	        -j .reloc --target efi-app-x86_64 --subsystem=10 $< $@
OBJS = PartMgr.o gui.o fat32.o ext4.o ntfs.o fsutil.o
PartMgr.so: $(OBJS)
	ld -nostdlib -znocombreloc -shared -Bsymbolic -T $(LDS) $(CRT0) $(OBJS) -o $@ -L$(EFILIB) -L$(EFILIB)/gnuefi -lgnuefi -lefi
%.o: %.c fs.h ui.h font.h icons.h
	gcc $(CFLAGS) -c $< -o $@
clean:
	rm -f *.o PartMgr.so PartMgr.efi
.PHONY: clean
