# Cross-build an x86-64 freestanding ELF from Termux/Android (host may be AArch64).
TARGET  := x86_64-unknown-elf
CC      := clang
LD      := ld.lld
OBJCOPY := llvm-objcopy
NM      := llvm-nm
BUILD   := .build
INITRAMFS := $(BUILD)/initramfs.cpio

CFLAGS  := --target=$(TARGET) -std=gnu11 -O2 -g -Wall -Wextra -Werror \
           -Iinclude -ffreestanding -fno-builtin -fno-pic -fno-pie \
           -mno-red-zone -mno-sse -mno-mmx -mgeneral-regs-only \
           -fno-stack-protector -fno-asynchronous-unwind-tables \
           -fno-unwind-tables -mcmodel=small
ASFLAGS := --target=$(TARGET) -g
USER_CFLAGS := --target=$(TARGET) -std=gnu11 -O2 -Wall -Wextra -Werror \
               -Iuser -ffreestanding -fno-builtin -fno-pic -fno-pie \
               -mno-red-zone -mno-sse -mno-mmx -mgeneral-regs-only \
               -fno-stack-protector -fno-asynchronous-unwind-tables \
               -fno-unwind-tables -mcmodel=small
LDFLAGS := -T linker.ld -nostdlib -static --build-id=none \
           -z max-page-size=0x1000 -z noexecstack

C_SRCS := $(wildcard kernel/*.c)
S_SRCS := $(wildcard arch/x86_64/*.S)
OBJS   := $(patsubst %.c,$(BUILD)/%.o,$(C_SRCS)) \
          $(patsubst %.S,$(BUILD)/%.o,$(S_SRCS))
TEST_OBJS := $(filter-out $(BUILD)/kernel/main.o $(BUILD)/kernel/lib.o,$(OBJS))

.PHONY: all clean run iso check test help user initramfs
all: kernel.elf $(INITRAMFS)

user: $(BUILD)/user/user.elf

initramfs: $(INITRAMFS)

kernel.elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJS)
	@llvm-readelf -h $@ | grep -E 'Class:|Machine:|Entry point'

$(BUILD)/%.o: %.c include/ukern.h include/initramfs.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: %.S
	@mkdir -p $(@D)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/user/main.o: user/main.c user/user.h
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD)/user/start.o: user/start.S
	@mkdir -p $(@D)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/user/user.elf: $(BUILD)/user/main.o $(BUILD)/user/start.o user/linker.ld
	$(LD) -T user/linker.ld -nostdlib -static --build-id=none \
		-z max-page-size=0x1000 -z noexecstack -o $@ \
		$(BUILD)/user/start.o $(BUILD)/user/main.o
	@llvm-readelf -h -l $@ | grep -E 'Class:|Machine:|Entry point|LOAD'

$(INITRAMFS): $(BUILD)/user/user.elf tools/mkinitramfs.py tools/check_initramfs.py rootfs/etc/motd
	@mkdir -p $(@D)
	python3 tools/mkinitramfs.py $@ bin/init=$(BUILD)/user/user.elf etc/motd=rootfs/etc/motd
	python3 tools/check_initramfs.py $@

check: kernel.elf $(INITRAMFS)
	python3 tools/check_multiboot.py kernel.elf
	python3 tools/check_initramfs.py $(INITRAMFS)
	@llvm-readelf -l kernel.elf

# The run/test path uses a tiny BIOS first stage plus a second-stage loader
# only as a local QEMU harness. It fabricates the Multiboot2 hand-off block.
$(BUILD)/run/kernel.bin: kernel.elf
	@mkdir -p $(@D)
	$(OBJCOPY) -O binary $< $@

$(BUILD)/run/boot.o: tools/qemu_boot/boot.S
	@mkdir -p $(@D)
	$(CC) --target=i386-unknown-elf -m16 -c $< -o $@

$(BUILD)/run/stage2.o: tools/qemu_boot/stage2.S $(BUILD)/run/kernel.bin $(INITRAMFS) kernel.elf
	@bytes=$$(wc -c < $(BUILD)/run/kernel.bin); \
	sectors=$$((($$bytes + 511) / 512)); \
	module_bytes=$$(wc -c < $(INITRAMFS)); \
	module_sectors=$$((($$module_bytes + 511) / 512)); \
	entry=$$($(NM) kernel.elf | awk '$$3 == "_start" { print "0x" $$1 }'); \
	test -n "$$entry" || { echo "cannot resolve _start"; exit 1; }; \
	$(CC) --target=i386-unknown-elf -m16 -DSTAGE2_SECTORS=4 -DKERNEL_BYTES=$$bytes \
		-DKERNEL_SECTORS=$$sectors -DKERNEL_ENTRY=$$entry \
		-DINITRAMFS_BYTES=$$module_bytes -DINITRAMFS_SECTORS=$$module_sectors \
		-c tools/qemu_boot/stage2.S -o $@

$(BUILD)/run/boot.bin: $(BUILD)/run/boot.o
	$(LD) -m elf_i386 --image-base=0x7000 -Ttext 0x7c00 --oformat binary -e boot_start -o $@ $<

$(BUILD)/run/stage2.bin: $(BUILD)/run/stage2.o
	$(LD) -m elf_i386 --image-base=0x7000 -Ttext 0x8000 --oformat binary -e boot_start -o $@ $<

$(BUILD)/run/disk.img: $(BUILD)/run/boot.bin $(BUILD)/run/stage2.bin $(BUILD)/run/kernel.bin $(INITRAMFS) tools/build_test_disk.py
	python3 tools/build_test_disk.py $(BUILD)/run/boot.bin $(BUILD)/run/stage2.bin $(BUILD)/run/kernel.bin $(INITRAMFS) $@

$(BUILD)/test/main.o: kernel/main.c include/ukern.h include/initramfs.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -DUKERN_QEMU_TEST -c $< -o $@

$(BUILD)/test/lib.o: kernel/lib.c include/ukern.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -DUKERN_QEMU_TEST -c $< -o $@

$(BUILD)/test/kernel.elf: $(TEST_OBJS) $(BUILD)/test/main.o $(BUILD)/test/lib.o linker.ld
	$(LD) $(LDFLAGS) -o $@ $(TEST_OBJS) $(BUILD)/test/lib.o $(BUILD)/test/main.o

$(BUILD)/test/kernel.bin: $(BUILD)/test/kernel.elf
	python3 tools/check_multiboot.py $<
	$(OBJCOPY) -O binary $< $@

$(BUILD)/test/boot.o: tools/qemu_boot/boot.S
	@mkdir -p $(@D)
	$(CC) --target=i386-unknown-elf -m16 -c $< -o $@

$(BUILD)/test/stage2.o: tools/qemu_boot/stage2.S $(BUILD)/test/kernel.bin $(BUILD)/test/kernel.elf $(INITRAMFS)
	@bytes=$$(wc -c < $(BUILD)/test/kernel.bin); \
	sectors=$$((($$bytes + 511) / 512)); \
	module_bytes=$$(wc -c < $(INITRAMFS)); \
	module_sectors=$$((($$module_bytes + 511) / 512)); \
	entry=$$($(NM) $(BUILD)/test/kernel.elf | awk '$$3 == "_start" { print "0x" $$1 }'); \
	test -n "$$entry" || { echo "cannot resolve _start"; exit 1; }; \
	$(CC) --target=i386-unknown-elf -m16 -DSTAGE2_SECTORS=4 -DKERNEL_BYTES=$$bytes \
		-DKERNEL_SECTORS=$$sectors -DKERNEL_ENTRY=$$entry \
		-DINITRAMFS_BYTES=$$module_bytes -DINITRAMFS_SECTORS=$$module_sectors \
		-c tools/qemu_boot/stage2.S -o $@

$(BUILD)/test/boot.bin: $(BUILD)/test/boot.o
	$(LD) -m elf_i386 --image-base=0x7000 -Ttext 0x7c00 --oformat binary -e boot_start -o $@ $<

$(BUILD)/test/stage2.bin: $(BUILD)/test/stage2.o
	$(LD) -m elf_i386 --image-base=0x7000 -Ttext 0x8000 --oformat binary -e boot_start -o $@ $<

$(BUILD)/test/disk.img: $(BUILD)/test/boot.bin $(BUILD)/test/stage2.bin $(BUILD)/test/kernel.bin $(INITRAMFS) tools/build_test_disk.py
	python3 tools/build_test_disk.py $(BUILD)/test/boot.bin $(BUILD)/test/stage2.bin $(BUILD)/test/kernel.bin $(INITRAMFS) $@

run: $(BUILD)/run/disk.img
	qemu-system-x86_64 -machine pc -cpu qemu64,+nx -m 256M \
		-drive file=$(BUILD)/run/disk.img,format=raw,if=ide -boot order=c \
		-serial stdio -display none -monitor none -no-reboot

test: check $(BUILD)/test/disk.img
	@set -eu; \
	for mode in xapic x2apic legacy; do \
		case "$$mode" in \
			xapic) cpu='qemu64,+nx,+apic,-x2apic'; expected='timer: Local APIC xAPIC at 100 Hz' ;; \
			x2apic) cpu='qemu64,+nx,+apic,+x2apic'; expected='timer: Local APIC x2APIC at 100 Hz' ;; \
			legacy) cpu='qemu64,+nx,-apic'; expected='timer: fallback PIT 100 Hz' ;; \
		esac; \
		log=$(BUILD)/test/serial-$$mode.log; \
		echo "=== QEMU $$mode integration test ==="; \
		set +e; timeout 20s qemu-system-x86_64 -machine pc -cpu "$$cpu" -m 256M \
			-drive file=$(BUILD)/test/disk.img,format=raw,if=ide -boot order=c \
			-serial stdio -display none -monitor none -no-reboot \
			-device isa-debug-exit,iobase=0xf4,iosize=0x04 >"$$log" 2>&1; rc=$$?; set -e; \
		cat "$$log"; \
		if [ "$$rc" -ne 33 ]; then echo "$$mode QEMU failed (exit $$rc; expected debug-exit 33)"; exit 1; fi; \
		grep -q "ALL M10 KERNEL SELF-TESTS PASSED" "$$log"; \
		grep -q "$$expected" "$$log"; \
		if [ "$$mode" = legacy ]; then grep -q "PASS: legacy PIC/PIT fallback path selected" "$$log"; fi; \
	done

iso: kernel.elf $(INITRAMFS)
	@command -v grub-mkrescue >/dev/null || { echo "grub-mkrescue is required for ISO output"; exit 1; }
	mkdir -p iso/boot/grub
	cp kernel.elf iso/boot/kernel.elf
	cp $(INITRAMFS) iso/boot/initramfs.cpio
	printf 'set timeout=0\nset default=0\nmenuentry "ukern" { multiboot2 /boot/kernel.elf; module2 /boot/initramfs.cpio initramfs; boot }\n' > iso/boot/grub/grub.cfg
	grub-mkrescue -o ukern.iso iso

clean:
	rm -rf $(BUILD) kernel.elf ukern.iso iso/boot/kernel.elf iso/boot/initramfs.cpio qemu.log

help:
	@echo "make         - cross-build x86_64 kernel.elf"
	@echo "make user    - build the freestanding x86-64 user ELF"
	@echo "make initramfs - build and validate the external CPIO newc boot module"
	@echo "make check   - validate Multiboot2 header and ELF"
	@echo "make test    - boot QEMU xAPIC + x2APIC + legacy PIC/PIT and run self-tests"
	@echo "make run     - run kernel in QEMU (serial on stdio)"
	@echo "make iso     - create a GRUB bootable ISO (requires grub-mkrescue)"
