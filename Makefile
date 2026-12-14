CC      := gcc
LD      := ld
CFLAGS  := -std=gnu11 -O2 -g -Wall -Wextra -Iinclude -ffreestanding -fno-pic -fno-pie \
           -mno-red-zone -mno-sse -mno-mmx -mgeneral-regs-only -fno-stack-protector \
           -fno-asynchronous-unwind-tables -mcmodel=small
ASFLAGS := -g
LDFLAGS := -nostdlib -static -no-pie -z max-page-size=0x1000 -z noexecstack -T linker.ld

OBJS := arch/x86_64/boot.o arch/x86_64/isr.o arch/x86_64/switch.o \
        kernel/main.o kernel/serial.o kernel/lib.o kernel/idt.o \
        kernel/pmm.o kernel/sched.o kernel/ipc.o

all: kernel.elf

kernel.elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJS)

%.o: %.c include/ukern.h
	$(CC) $(CFLAGS) -c $< -o $@
%.o: %.S
	$(CC) $(ASFLAGS) -c $< -o $@

iso: kernel.elf
	cp kernel.elf iso/boot/kernel.elf
	grub-mkrescue -o ukern.iso iso

run: iso
	qemu-system-x86_64 -cdrom ukern.iso -serial stdio -display none -m 256M -no-reboot -d int,cpu_reset -D qemu.log

clean:
	rm -f $(OBJS) kernel.elf ukern.iso iso/boot/kernel.elf qemu.log
.PHONY: all iso run clean
