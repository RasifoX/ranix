# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
ARCH  ?= aarch64
BOARD ?= raspi4

MUSL_CC_AARCH64 ?= $(HOME)/opt/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc
MUSL_CC_X86_64  ?= $(HOME)/opt/x86_64-linux-musl-cross/bin/x86_64-linux-musl-gcc
MUSL_CC_MIPS32  ?= $(HOME)/opt/mips-linux-musl-cross/bin/mips-linux-musl-gcc

ifeq ($(ARCH),aarch64)
    MUSL_CC = $(MUSL_CC_AARCH64)
    MUSL_SYSROOT = $(HOME)/opt/aarch64-linux-musl-cross/aarch64-linux-musl
else ifeq ($(ARCH),mips32)
    MUSL_CC = $(MUSL_CC_MIPS32)
    MUSL_SYSROOT = $(HOME)/opt/mips-linux-musl-cross/mips-linux-musl
else ifeq ($(ARCH),x86_64)
    MUSL_CC = $(MUSL_CC_X86_64)
    MUSL_SYSROOT = $(HOME)/opt/x86_64-linux-musl-cross/x86_64-linux-musl
endif

# musl's ld-musl-*.so.1 IS both the dynamic linker and libc; ship it where
# PT_INTERP points. We use Alpine's musl 1.2.5 loader (extracted from the cached
# musl.apk) rather than the cross-toolchain's 1.2.2 libc.so: 1.2.5 understands
# DT_RELR relative relocations, so modern Alpine binaries run in-place. musl's
# ABI is stable, so userspace built against the 1.2.2 toolchain runs unchanged.
LDSO_NAME = ld-musl-$(ARCH).so.1
LDSO_SRC  = $(APK_DIR)/lib/$(LDSO_NAME)

# Stock glibc smoke test: a trivial binary built with a stock glibc gcc, shipped
# alongside the real ld.so + libc.so.6 it dynamically links to, so the suite
# exercises a genuine glibc ld.so/__libc_start_main startup. x86_64 uses the host
# gcc; aarch64 uses the cross glibc toolchain + its sysroot ld.so/libc.
ifeq ($(ARCH),aarch64)
    GLIBC_HOST_CC = aarch64-linux-gnu-gcc
    GLIBC_LDSO    = /usr/aarch64-linux-gnu/lib/ld-linux-aarch64.so.1
    GLIBC_LIBC    = /usr/aarch64-linux-gnu/lib/libc.so.6
    GLIBC_LIBM    = /usr/aarch64-linux-gnu/lib/libm.so.6
    GLIBC_LDSO_DST = lib/ld-linux-aarch64.so.1
    GLIBC_LIBC_DST = lib/libc.so.6
    GLIBC_LIBM_DST = lib/libm.so.6
else
    GLIBC_HOST_CC = gcc
    GLIBC_LDSO    = /lib64/ld-linux-x86-64.so.2
    GLIBC_LIBC    = /lib/x86_64-linux-gnu/libc.so.6
    GLIBC_LIBM    = /lib/x86_64-linux-gnu/libm.so.6
    GLIBC_LDSO_DST = lib64/ld-linux-x86-64.so.2
    GLIBC_LIBC_DST = lib/x86_64-linux-gnu/libc.so.6
    GLIBC_LIBM_DST = lib/x86_64-linux-gnu/libm.so.6
    # A musl host has no glibc to copy: take Debian's (scripts/glibc-sysroot.sh)
    ifeq ($(wildcard $(GLIBC_LDSO)),)
        GLIBC_SYSROOT = $(CURDIR)/.cache/glibc-sysroot-amd64
        GLIBC_LDSO    = $(GLIBC_SYSROOT)/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2
        GLIBC_LIBC    = $(GLIBC_SYSROOT)/lib/x86_64-linux-gnu/libc.so.6
        GLIBC_LIBM    = $(GLIBC_SYSROOT)/lib/x86_64-linux-gnu/libm.so.6
        GLIBC_CFLAGS  = --sysroot=$(GLIBC_SYSROOT) -B$(GLIBC_SYSROOT)/usr/lib/x86_64-linux-gnu \
                        -isystem $(GLIBC_SYSROOT)/usr/include/x86_64-linux-gnu \
                        -fno-stack-protector -U_FORTIFY_SOURCE \
                        -Wl,--dynamic-linker=/lib64/ld-linux-x86-64.so.2
        GLIBC_SYSROOT_DEP = $(GLIBC_SYSROOT)/.stamp
    endif
endif
GLIBC_TEST_SRC = userspace/c_glibc.c
GLIBC_TEST_BIN = $(BUILD_DIR)/c-glibc
GLIBC_SPAWN_SRC = userspace/c_glibcspawn.c
GLIBC_SPAWN_BIN = $(BUILD_DIR)/c-glibcspawn

# Stock GNU coreutils proof: ship an unmodified host coreutils binary (echo),
# which dynamically links the same glibc shipped above. Exercises the full
# __libc_start_main path (locale, argv/environ) beyond the trivial c-glibc.
GNU_COREUTILS_BIN = $(if $(GLIBC_SYSROOT),$(GLIBC_SYSROOT)/bin/echo,/bin/echo)

# the arch's clang target (its name when the two agree; arch blocks below set
# CLANG_TARGET where they differ, as mips32 -> mips)
CLANG_TARGET = $(ARCH)
CC  = clang --target=$(CLANG_TARGET)-none-elf
AS  = clang --target=$(CLANG_TARGET)-none-elf
LD  = ld.lld

BUILD_DIR = build
TARGET    = $(BUILD_DIR)/ranix.elf
# the script the test VM runs as /test.sh; a boot test may bring its own
TEST_SCRIPT ?= tests/ranix_test.sh

# ── build configuration (Kconfig-style) ─────────────────────────────────────
# .config (KEY=value) is the single source of truth. genconfig.sh turns it into
# a C header (CONFIG_* #defines, pulled in via include/kernel/config.h) and a
# Make fragment (CONFIG_* variables, included below so SRCS_* can drop gated
# sources). A missing .config seeds from defconfig — the full build. `make
# defconfig` / `make tinyconfig` switch presets. Both generated files are
# git-ignored; defconfig + tinyconfig are committed.
DOTCONFIG   = .config
AUTOCONF_H  = include/generated/autoconf.h
AUTOCONF_MK = $(BUILD_DIR)/auto.conf

$(DOTCONFIG):
	@cp defconfig $@
	@echo "[OK] seeded $@ from defconfig"

$(AUTOCONF_H) $(AUTOCONF_MK) &: $(DOTCONFIG) scripts/genconfig.sh
	@sh scripts/genconfig.sh $(DOTCONFIG) $(AUTOCONF_H) $(AUTOCONF_MK)

# Housekeeping/preset goals must not pull in (and thus regenerate) the config,
# nor may a run made only of goals that build nothing (help, install, ...).
CONFIG_FREE_GOALS = help install headers_install kernelrelease
ifeq ($(filter clean defconfig tinyconfig,$(MAKECMDGOALS)),)
ifneq ($(if $(MAKECMDGOALS),$(filter-out $(CONFIG_FREE_GOALS),$(MAKECMDGOALS)),default),)
-include $(AUTOCONF_MK)
endif
endif

INCLUDES = -Iinclude -Idrivers -I. -Iarch/$(ARCH)/include -I$(BUILD_DIR)

ifeq ($(ARCH),aarch64)
    # ARMv8.0: the Pi 4's Cortex-A72 has no LSE atomics. Compiler atomics become
    # LL/SC loops inline (ldaxr/stlxr), like kernel/sync.c; no outline helpers.
    ARCH_CFLAGS = -mgeneral-regs-only -mcmodel=large -march=armv8-a -mno-outline-atomics
    ifeq ($(BOARD),raspi4)
        MACH_DIR    = arch/aarch64/mach-bcm2711
        LINKER      = arch/aarch64/linker_raspi4.ld
        QEMU_CMD    = qemu-system-aarch64 -M raspi4b -cpu cortex-a72
        QEMU_KERNEL = $(TARGET)
        ARCH_CFLAGS += -DBOARD_RASPI4=1
    else
        MACH_DIR    = arch/aarch64/mach-virt
        LINKER      = arch/aarch64/linker.ld
        QEMU_CMD    = qemu-system-aarch64 -M virt -cpu cortex-a72
        QEMU_KERNEL = $(BUILD_DIR)/ranix.bin
        QEMU_NET    = -netdev user,id=n0 -device virtio-net-device,netdev=n0
    endif
    SRCS_ARCH = \
        arch/aarch64/exceptions.c \
        arch/aarch64/irq.c \
        arch/aarch64/cpu.c \
        arch/aarch64/cpufeature.c \
        arch/aarch64/fpsimd.c \
        arch/aarch64/ptrace.c \
        arch/aarch64/signal.c \
        arch/aarch64/mmu.c \
        arch/aarch64/vm.c \
        arch/aarch64/tlb.c \
        arch/aarch64/smp.c \
        $(MACH_DIR)/board.c
    SRCS_ARCH_ASM = \
        arch/aarch64/boot.S \
        arch/aarch64/exceptions_asm.S \
        arch/aarch64/fpsimd_asm.S \
        arch/aarch64/mmu_asm.S \
        arch/aarch64/memory.S
    SRCS_DRIVERS = \
        drivers/tty/serial/pl011/pl011.c \
        drivers/irqchip/gic400/gic400.c \
        drivers/irqchip/gicv2m/gicv2m.c \
        drivers/irqchip/gicv3/gicv3.c \
        drivers/irqchip/arm-timer/arm_timer.c \
        drivers/pci/ecam.c \
        drivers/pci/setup.c \
        drivers/virtio/queue.c \
        drivers/virtio/mmio.c \
        drivers/virtio/pci.c \
        drivers/virtio/blk.c \
        drivers/virtio/net.c \
        drivers/mailbox/bcm2711_mbox.c \
        drivers/block/sdhost_pi4.c \
        drivers/net/bcmgenet.c
else ifeq ($(ARCH),mips32)
    # MIPS32r2 big-endian, o32: QEMU's Malta now, the BCM63168 (BMIPS4350)
    # modem next. No FPU in the kernel; kseg0 addressing needs no GOT.
    CLANG_TARGET = mips
    ARCH_CFLAGS = -march=mips32 -mabi=32 -msoft-float -mno-abicalls -fno-pic -G0
    LDFLAGS_ARCH = -m elf32btsmip
    LINKER      = arch/mips32/linker.ld
    ifeq ($(BOARD),bcm63168)
        # the ZTE H168N modem: started from RAM by the serial loader
        MACH_DIR    = arch/mips32/mach-bcm63168
        MIPS_UART   = drivers/serial/bcm63xx/bcm63xx_uart.c drivers/net/bcm63xx_enetsw.c
    else
        MACH_DIR    = arch/mips32/mach-malta
        MIPS_UART   = drivers/serial/uart16550/uart16550.c
        QEMU_CMD    = qemu-system-mips -M malta -m 64
        QEMU_KERNEL = $(TARGET)
    endif
    SRCS_ARCH = \
        arch/mips32/cpu.c \
        arch/mips32/lib64.c \
        arch/mips32/errno.c \
        arch/mips32/abi.c \
        arch/mips32/exceptions.c \
        arch/mips32/irq.c \
        arch/mips32/vm.c \
        arch/mips32/smp.c \
        arch/mips32/ptrace.c \
        arch/mips32/signal.c \
        arch/mips32/kexec.c \
        $(MACH_DIR)/board.c
    SRCS_ARCH_ASM = \
        arch/mips32/boot.S \
        arch/mips32/exceptions_asm.S \
        arch/mips32/kexec_stub.S
    SRCS_DRIVERS = \
        $(MIPS_UART) \
        drivers/watchdog/wdog_core.c \
        drivers/irqchip/mips-cpu/mips_cpu.c
else ifeq ($(ARCH),x86_64)
    ARCH_CFLAGS = -mno-sse -mno-avx -mno-red-zone -m64 -mcmodel=kernel
    LINKER      = arch/x86_64/linker.ld
    QEMU_CMD    = qemu-system-x86_64 -cpu max -device isa-debug-exit,iobase=0x501,iosize=1
    # three NICs for the routing tests: eth0 10.0.2.15 and eth1 10.0.3.15 on two
    # subnets; eth2 10.0.2.16 on eth0's subnet behind its own slirp (cable and
    # Wi-Fi at home). Only eth0's slirp echoes TCP at 10.0.2.100:7 (cat).
    QEMU_NET    = -netdev user,id=n0,guestfwd=tcp:10.0.2.100:7-cmd:cat -device virtio-net-pci,netdev=n0 \
                  -netdev user,id=n1,net=10.0.3.0/24 -device virtio-net-pci,netdev=n1 \
                  -netdev user,id=n2,net=10.0.2.0/24,dhcpstart=10.0.2.16 -device virtio-net-pci,netdev=n2
    QEMU_KERNEL = $(TARGET)
    SRCS_ARCH = \
        arch/x86_64/absent.c \
        arch/x86_64/cpu.c \
        arch/x86_64/crc32c.c \
        arch/x86_64/kstack.c \
        arch/x86_64/pci.c \
        arch/x86_64/ptrace.c \
        arch/x86_64/signal.c \
        arch/x86_64/hwdiag.c \
        arch/x86_64/irq.c \
        arch/x86_64/gdt.c \
        arch/x86_64/segment.c \
        arch/x86_64/ioperm.c \
        arch/x86_64/ldt.c \
        arch/x86_64/idt.c \
        arch/x86_64/mmu.c \
        arch/x86_64/vm.c \
        arch/x86_64/exceptions.c \
        arch/x86_64/nmi_watchdog.c \
        arch/x86_64/smp.c \
        arch/x86_64/tsc_sync.c \
        arch/x86_64/mach-pc/board.c \
        arch/x86_64/mach-pc/pstore.c \
        arch/x86_64/mach-pc/smbios.c \
        arch/x86_64/acpi.c \
        arch/x86_64/acpi_events.c \
        arch/x86_64/sleep.c \
        arch/x86_64/multiboot2.c \
        arch/x86_64/pvh.c \
        arch/x86_64/kexec.c \
        arch/x86_64/kvm.c \
        arch/x86_64/kvm_cpuid.c \
        arch/x86_64/kvm_emul.c \
        arch/x86_64/kvm_ept.c \
        arch/x86_64/kvm_ioev.c \
        arch/x86_64/kvm_irq.c \
        arch/x86_64/kvm_lapic.c \
        arch/x86_64/kvm_msr.c \
        arch/x86_64/vmx.c \
        arch/x86_64/vmx_state.c
    SRCS_ARCH_ASM = \
        arch/x86_64/boot.S \
        arch/x86_64/exceptions_asm.S \
        arch/x86_64/trampoline.S \
        arch/x86_64/wakeup.S \
        arch/x86_64/vmx_entry.S \
        arch/x86_64/kexec_stub.S
    SRCS_DRIVERS = \
        drivers/serial/uart16550/uart16550.c \
        drivers/irqchip/pic8259/pic8259.c \
        drivers/irqchip/pit/pit.c \
        drivers/watchdog/itco.c \
        drivers/watchdog/wdog_core.c \
        drivers/input/ps2/ps2.c \
        drivers/input/ps2/set1.c \
        drivers/input/ps2/synaptics.c \
        drivers/input/ec_hotkey.c \
        drivers/input/ec_keys.c \
        drivers/block/virtio_blk.c \
        drivers/block/ahci.c \
        drivers/block/ata_sat.c \
        drivers/block/ata.c \
        drivers/block/nvme.c \
        drivers/block/nvmeq.c \
        drivers/usb/xhci.c \
        drivers/usb/hid_kbd.c \
        drivers/usb/hid_kbdmap.c \
        drivers/usb/usb_bot.c \
        drivers/usb/ehci_route.c \
        drivers/usb/uhci.c \
        drivers/usb/userial_proto.c \
        drivers/usb/usbnet_proto.c \
        drivers/net/virtio_net.c \
        drivers/virtio/virtio_pci.c \
        drivers/net/rtl8168.c \
        drivers/net/rtl8168_fam.c \
        drivers/net/e1000.c \
        drivers/net/iwx/iwx.c \
        drivers/net/iwx/iwx_fw.c \
        drivers/net/iwx/iwx_mac.c \
        drivers/net/iwx/iwx_rx.c \
        drivers/net/iwx/iwx_sta.c \
        drivers/i2c/dwiic.c \
        drivers/i2c/ihidev.c \
        drivers/i2c/hid.c \
        drivers/i2c/hidmt.c \
        drivers/i2c/i2c_touchpad.c \
        drivers/i2c/lpss_touchpad.c \
        drivers/net/rtw8723.c \
        drivers/net/mt7922.c \
        drivers/net/mt7922_hw.c \
        drivers/net/mt7922_fw.c \
        drivers/net/mt7922_mcu.c \
        drivers/gpu/nvidia/nv_chip.c \
        drivers/gpu/nvidia/nv_probe.c
endif

# Auto-discovered: every .c in kernel/net is compiled (no textual-includes here).
# in one order everywhere: wildcard alone sorts by the language of whoever builds, and the
# order of the objects is part of the kernel a module is made for (its build id)
files = $(sort $(wildcard $(1)))
SRCS_NET = $(call files,kernel/net/*.c)
SRCS_ACPI = $(if $(filter x86_64,$(ARCH)),$(call files,drivers/acpi/*.c) $(filter-out %/rsdump.c %/rsdumpinfo.c,$(call files,drivers/acpi/acpica/*/*.c)))

# Optional filesystems: dropped from the build when CONFIG_FS_x != y (their
# *_register() calls in vfs.c are #if IS_ENABLED(CONFIG_FS_x)-guarded so the
# kernel still links). Anything not listed here is always built.
FS_GATED_OFF =
ifneq ($(CONFIG_FS_EXT2),y)
    FS_GATED_OFF += kernel/fs/ext2.c kernel/fs/ext4_csum.c kernel/fs/ext4_xattr.c
endif
ifneq ($(CONFIG_FS_FAT),y)
    FS_GATED_OFF += kernel/fs/fat.c kernel/fs/exfat.c
endif
ifneq ($(CONFIG_FS_ISO9660),y)
    FS_GATED_OFF += kernel/fs/iso9660.c
endif
ifneq ($(CONFIG_FS_OVERLAY),y)
    FS_GATED_OFF += kernel/fs/overlay.c
endif
ifneq ($(CONFIG_FS_TMPFS),y)
    FS_GATED_OFF += kernel/fs/tmpfs.c
endif

# Domains (kernel/domain.c): code the kernel runs outside itself. Each image is
# domain/NAME.c with the runtime, linked on its own and carried in the kernel as
# bytes. On an arch without a way into a domain (ARCH_HAS_DOMAINS, asm/arch.h)
# or with CONFIG_DOMAIN off, neither they nor domain.c are built.
DOMAIN_IMAGES =
DOMAIN_GATED_OFF = kernel/domain.c
ifeq ($(CONFIG_DOMAIN)$(ARCH),yx86_64)
    DOMAIN_IMAGES = selftest virtio_net virtio_blk nvme
    DOMAIN_GATED_OFF =
    SRCS_ARCH += arch/x86_64/domain.c
    SRCS_DRIVERS += drivers/net/nic.c drivers/net/vnet.c drivers/block/disk.c drivers/block/vblk.c
    SRCS_ARCH_ASM += arch/x86_64/domain_entry.S
endif

# Kernel code from files (CONFIG_MODULE_LOAD): where the arch can place it
MODULE_LOAD_HERE = n
MODULE_GATED_OFF = kernel/module.c
ifeq ($(CONFIG_MODULE_LOAD)$(ARCH),yx86_64)
    MODULE_LOAD_HERE = y
    MODULE_GATED_OFF =
    SRCS_ARCH += arch/x86_64/module.c
endif

# Auto-discovered. proc.c + signal.c are textual-#included by sched.c, and
# mm/mmu.c is not built standalone, so they are filtered out. kernel/sys/*.c
# (syscall_*.c) are #included by syscall.c and live in a subdir the kernel/*.c
# glob doesn't reach. New files under kernel/{,fs,mm,lib,tty} are picked up
# automatically — no hand-editing this list.
SRCS_KERNEL = $(filter-out kernel/proc.c kernel/signal.c $(DOMAIN_GATED_OFF) $(MODULE_GATED_OFF),$(call files,kernel/*.c)) \
    $(filter-out $(FS_GATED_OFF),$(call files,kernel/fs/*.c)) \
    $(filter-out kernel/mm/mmu.c,$(call files,kernel/mm/*.c)) \
    $(call files,kernel/lib/*.c) \
    $(call files,kernel/tty/*.c) \
    drivers/video/fbdev.c \
    drivers/video/backlight.c \
    drivers/video/scanout.c \
    drivers/block/zram.c \
    drivers/block/loop.c \
    drivers/block/dm.c \
    $(call files,drivers/gpu/drm/*.c drivers/gpu/drm/i915/*.c drivers/gpu/drm/virtio/*.c drivers/thermal/*.c drivers/platform/*.c) $(SRCS_ACPI) \
    drivers/input/input_core.c \
    drivers/input/input_dev.c \
    drivers/input/input_sysfs.c \
    drivers/input/uinput.c \
    drivers/input/hidjoy.c

# Sound: /dev/dsp alone, or with CONFIG_SND the core with ALSA's devices and its drivers
ifeq ($(CONFIG_SND),y)
    SRCS_SOUND = $(call files,drivers/sound/snd_*.c)
    ifeq ($(ARCH),x86_64)
        SRCS_SOUND += $(call files,drivers/sound/hda_*.c)
    endif
else ifeq ($(ARCH),x86_64)
    SRCS_SOUND = drivers/sound/hda.c
endif

# Optional parts (Kconfig has the list with what each is): their sources leave the
# build when .config says "# CONFIG_X is not set", and the names the rest of the
# kernel uses of them come from kernel/absent.c and arch/*/absent.c, doing nothing.
# A .config that does not mention an option, one from before it, keeps the part.
OPT_USB               = drivers/usb/%
OPT_DRM               = drivers/gpu/drm/%
OPT_NVIDIA_PROBE      = drivers/gpu/nvidia/nv_%
OPT_WLAN              = drivers/net/rtw8723.c drivers/net/mt7922% kernel/net/wifi% kernel/net/nl80211% kernel/net/genetlink.c drivers/net/iwx/%
OPT_SOUND             = drivers/sound/hda%
OPT_LAPTOP            = drivers/platform/% drivers/thermal/% drivers/input/ec_% kernel/power_supply.c
OPT_INPUT_EVDEV       = drivers/input/input_dev.c drivers/input/input_sysfs.c drivers/input/uinput.c drivers/input/hidjoy.c
OPT_ATA               = drivers/block/ahci.c drivers/block/ata.c drivers/block/ata_sat.c
OPT_SCSI_SG           = kernel/scsi_sg.c
OPT_BLK_DEV_NVME      = drivers/block/nvme.c drivers/block/nvmeq.c
OPT_BLK_DEV_LOOP      = drivers/block/loop.c
OPT_ZRAM              = drivers/block/zram.c
OPT_E1000             = drivers/net/e1000.c
OPT_IWX               = drivers/net/iwx/%
OPT_I2C_TOUCHPAD      = drivers/i2c/%
OPT_ACPI_BATTERY      = drivers/acpi/%
OPT_R8169             = drivers/net/rtl8168%
OPT_KVM               = arch/x86_64/kvm% arch/x86_64/vmx%
OPT_SUSPEND           = kernel/suspend.c arch/x86_64/sleep.c arch/x86_64/wakeup.S
OPT_KEXEC             = kernel/kexec.c arch/x86_64/kexec.c arch/x86_64/kexec_stub.S
OPT_BOOT_SPLASH       = kernel/tty/splash.c
OPT_NETFILTER         = kernel/net/netfilter.c kernel/net/nat.c
OPT_NETCONSOLE        = kernel/net/netconsole.c
OPT_COREDUMP          = kernel/coredump.c
OPT_IO_URING          = kernel/io_uring.c
OPT_SECURITY_LANDLOCK = kernel/landlock.c
OPT_RESCUE            = kernel/rescue.c
OPT_CLAIM             = kernel/claim.c
OPT_FS_NTFS           = kernel/fs/ntfs%
OPT_FS_FUSE           = kernel/fs/fuse%
OPT_BINFMT_MISC       = kernel/fs/binfmt_misc.c
OPTIONS  = $(patsubst OPT_%,%,$(filter OPT_%,$(.VARIABLES)))
LEFT_OUT = $(foreach o,$(OPTIONS),$(if $(filter n,$(CONFIG_$(o))),$(OPT_$(o))))

SRCS_C   = $(filter-out $(LEFT_OUT),$(SRCS_KERNEL) $(SRCS_SOUND) $(SRCS_NET) $(SRCS_ARCH) $(SRCS_DRIVERS))

# ACPICA, as Intel wrote it: its own headers, and none of our warnings
$(BUILD_DIR)/drivers/acpi/%.o: CFLAGS += -D__RANIX__ -DACPI_USE_BUILTIN_STDARG -DACPI_USE_SYSTEM_CLIBRARY -Idrivers/acpi -Idrivers/acpi/acpica/include -Idrivers/acpi/acpica/include/platform -Wno-unused-parameter -Wno-unused-but-set-variable -Wno-format-nonliteral -Wno-error=format-nonliteral

# i915 GT code ported from Linux (MIT) builds against the LinuxKPI shim headers
$(BUILD_DIR)/drivers/gpu/drm/i915/%.o: CFLAGS += -Idrivers/gpu/linuxkpi/include -Idrivers/gpu/drm/i915
SRCS_ASM = $(filter-out $(LEFT_OUT),$(SRCS_ARCH_ASM))

# -fno-strict-aliasing, as Linux: kernel code reads records and frames through
# pointers of another type, and under strict aliasing the compiler may drop the
# stores those reads depend on (seccomp_data's args were lost that way).
# A kernel stack is 16 KB and an interrupt runs on top of whatever task it
# lands on: no function may take more than 2.25 KB of it (c-umountbusy ran off
# the end, 11-27: sys_mount 8.3 KB + a timer interrupt at 4.8 KB). The goal is 2 KB.
# Every kernel stack variable starts zeroed, padding included (Linux
# CONFIG_INIT_STACK_ALL_ZERO): a structure, array or frame copied to user space
# can never carry bytes an earlier call left on the stack, whichever field a
# path forgets. clang before 16 takes the option only with its enabler.
# tools/gate.sh keeps this in place.
AUTOINIT := -ftrivial-auto-var-init=zero $(if $(shell $(CC) -Werror -ftrivial-auto-var-init=zero -fsyntax-only -x c /dev/null 2>/dev/null && echo y),,-enable-trivial-auto-var-init-zero-knowing-it-will-be-removed-from-clang)
# CONFIG_CC_OPTIMIZE_FOR_SIZE: smaller code instead of faster.
# CONFIG_LD_DEAD_CODE_DATA_ELIMINATION: every function and object in a section of
# its own, and the linker leaves out what nothing refers to; a section that is
# found by its place, not by name, needs KEEP in the linker script.
CC_LEVEL    = $(if $(filter y,$(CONFIG_CC_OPTIMIZE_FOR_SIZE)),-Os,-O2)
GC_SECTIONS = $(filter y,$(CONFIG_LD_DEAD_CODE_DATA_ELIMINATION))
# __KERNEL__: headers give the kernel its inline per-CPU access; a host test, built without it, stubs the calls
CFLAGS = -D__KERNEL__ -ffreestanding -nostdlib -nostdinc $(CC_LEVEL) $(if $(GC_SECTIONS),-ffunction-sections -fdata-sections) -fno-strict-aliasing -Wall -Wformat=2 -Werror=format -Werror=format-nonliteral -Werror=int-conversion -fno-omit-frame-pointer -Wframe-larger-than=2304 -Werror=frame-larger-than $(AUTOINIT) $(ARCH_CFLAGS) $(INCLUDES) -MMD -MP
LDFLAGS = -nostdlib $(if $(GC_SECTIONS),--gc-sections) $(LDFLAGS_ARCH)

OBJS  = $(SRCS_C:%.c=$(BUILD_DIR)/%.o)

# Library files that not every kernel needs: linked when something calls them, left
# out when nothing does. No function in them may replace a WEAK one: the linker
# keeps the weak one then, without a word.
SRCS_LIB = kernel/lib/poly1305.c kernel/lib/chacha20poly1305.c kernel/lib/blake2s.c kernel/lib/curve25519.c
OBJS_LIB = $(SRCS_LIB:%.c=$(BUILD_DIR)/%.o)
LINK_OBJS = $(filter-out $(OBJS_LIB),$(OBJS)) --start-lib $(OBJS_LIB) --end-lib
# The images: user-privilege code at a low address, so the small code model
# instead of the kernel's; the rest is what the kernel is built with. The loader
# copies them, so their file needs no page alignment (12 KB of padding each).
DOMAIN_CFLAGS = $(filter-out -mcmodel=kernel,$(CFLAGS)) -mcmodel=small
DOMAIN_ELFS = $(DOMAIN_IMAGES:%=$(BUILD_DIR)/domain/%.elf)
$(BUILD_DIR)/domain/%.o: domain/%.c $(AUTOCONF_H)
	@mkdir -p $(dir $@)
	$(CC) $(DOMAIN_CFLAGS) -c $< -o $@
$(BUILD_DIR)/domain/%.elf: $(BUILD_DIR)/domain/%.o $(BUILD_DIR)/domain/rt.o domain/domain.lds
	$(LD) -nostdlib -static -s -z max-page-size=16 -Map=$@.map -T domain/domain.lds $(filter %.o,$^) -o $@
.PRECIOUS: $(BUILD_DIR)/domain/%.o
# Drivers in files of their own, for insmod: domain/drivers/NAME.c
$(BUILD_DIR)/domain/%.ko: domain/drivers/%.c $(BUILD_DIR)/domain/rt.o domain/domain.lds domain/rt.h $(AUTOCONF_H)
	@mkdir -p $(@D)
	$(CC) $(DOMAIN_CFLAGS) -Idomain -c $< -o $(@:.ko=.ext.o)
	$(LD) -nostdlib -static -s -z max-page-size=16 -T domain/domain.lds $(@:.ko=.ext.o) $(BUILD_DIR)/domain/rt.o -o $@
.PHONY: domain-drivers
domain-drivers: $(patsubst domain/drivers/%.c,$(BUILD_DIR)/domain/%.ko,$(wildcard domain/drivers/*.c))
$(BUILD_DIR)/domain_images.h: $(DOMAIN_ELFS) Makefile
	@mkdir -p $(BUILD_DIR)
	@{ for n in $(DOMAIN_IMAGES); do \
	     printf 'static const unsigned char domain_image_%s[] = {\n' $$n; \
	     od -An -v -tx1 $(BUILD_DIR)/domain/$$n.elf | sed 's/[0-9a-f][0-9a-f]/0x&,/g'; printf '};\n'; done; \
	   printf 'static const domain_image_t domain_images[] = {\n'; \
	   for n in $(DOMAIN_IMAGES); do printf '\t{ "%s", domain_image_%s, sizeof domain_image_%s },\n' $$n $$n $$n; done; \
	   printf '};\n'; } > $@
$(BUILD_DIR)/kernel/domain.o: $(BUILD_DIR)/domain_images.h
-include $(wildcard $(BUILD_DIR)/domain/*.d)

# /proc/config.gz: the Linux options Ranix answers to (kernel/linux.config) and
# its architecture's, gzip'ed without a timestamp so the build is reproducible
IKCONFIG_ARCH = $(if $(filter x86_64,$(ARCH)),X86_64,$(if $(filter mips32,$(ARCH)),MIPS,ARM64))
$(BUILD_DIR)/ikconfig.gz: kernel/linux.config Makefile
	@mkdir -p $(BUILD_DIR)
	{ cat kernel/linux.config; echo "CONFIG_$(IKCONFIG_ARCH)=y"; } | gzip -9n > $@
$(BUILD_DIR)/kernel/ikconfig.o: $(BUILD_DIR)/ikconfig.gz
OBJS += $(SRCS_ASM:%.S=$(BUILD_DIR)/%.o)
# The .S files are built with -MMD too: their headers (asm/sleep.h offsets in
# wakeup.S, autoconf) count, or a stale object links against a changed layout.
DEPS  = $(SRCS_C:%.c=$(BUILD_DIR)/%.d) $(SRCS_ASM:%.S=$(BUILD_DIR)/%.d)
-include $(DEPS)

# Alpine's packages, fetched on the HOST at build time in the version the
# repository has today, checked against its index: busybox-static; apk.static
# (statically-linked musl apk-tools) with a tiny target package and its only
# dependency (musl), shipped into the initramfs so the package-install path can
# be exercised on-device, offline; the package-signing public keys, shipped into
# /etc/apk/keys so a live `apk add` verifies the signed APKINDEX + packages
# without --allow-untrusted; and the Mozilla CA bundle, shipped to /etc/ssl/certs
# so a live `apk add` over HTTPS verifies the mirror's TLS cert (apk-tools'
# OpenSSL looks under OPENSSLDIR=/etc/ssl).
FETCH_APK = python3 -I scripts/fetch-apk.py $(ARCH)

# Debian (glibc) package path: dpkg + a tiny target package (hello) and the
# runtime-library closure, fetched as .deb files on the HOST at build time and
# shipped into the initramfs so `dpkg -i` can run on-device, offline. The
# binaries are amd64 ELF + interp /lib64/ld-linux-x86-64.so.2, so this only
# applies to the x86_64 build (mirrors the x86_64-only gnu-echo); aarch64 skips.
DEB_SUITE          = bookworm
DEB_PKGS           = dpkg hello
# apt itself + its dependency closure (libapt-pkg, gpgv, the http/https/file
# methods, ...) plus the target package `tree`. Staged into the same Debian
# rootfs as dpkg so `apt-get install` runs on-device against a local file repo
# (offline, deterministic) and, when the network is up, against deb.debian.org.
DEB_APT_TARGET     = tree
DEB_APT_PKGS       = apt debian-archive-keyring

# Arch Linux (glibc) package path: pacman + its runtime closure run under a
# self-contained /opt/arch prefix against ARCH'S OWN glibc 2.43 (the Arch
# toolchain links >= glibc 2.42, newer than the host glibc Ranix ships for the
# Debian path). Fetched as .pkg.tar.zst on the HOST and shipped into the
# initramfs so `pacman -U`/`-S` runs on-device, offline. x86_64 only; aarch64
# skips (the payload is amd64 ELF). ARCH_PKG_TARGET is the package installed.
ARCH_PKG_TARGET    = tree

BASH_VER           = 5.2.37
BASH_SRC_URL       = https://ftp.gnu.org/gnu/bash/bash-$(BASH_VER).tar.gz

CURL_VER           = 8.11.1
CURL_SRC_URL       = https://curl.se/download/curl-$(CURL_VER).tar.gz
# strace, so the try image can show what a program asks of the kernel. The
# tarball is pinned: its maintainer's signature (Dmitry V. Levin, key
# A8041FA839E16E36) was checked once when the hash was taken.
STRACE_VER         = 6.12
STRACE_SRC_URL     = https://strace.io/files/$(STRACE_VER)/strace-$(STRACE_VER).tar.xz
STRACE_SHA256      = c47da93be45b6055f4dc741d7f20efaf50ca10160a5b100c109b294fd9c0bdfe

PY_VER             = 3.12.3
PY_XY              = 3.12
PY_SRC_URL         = https://www.python.org/ftp/python/$(PY_VER)/Python-$(PY_VER).tgz

.PHONY: all clean qemu image initramfs bash-static curl python apk-static test persisttest oomboottest dfboottest kcanaryboottest kdeepboottest irqdeepboottest reclaimboottest slowusbboottest kmutexboottest kspinholdboottest kspinstopboottest panicstopboottest smallmemboottest nmistrayboottest ideboottest serialstallboottest scriptinitboottest initramfsboottest rootboottest oldcpuboottest e1000boottest multidevboottest blockflushboottest diskslowboottest multidiskboottest bootscreentest acpieventstest suspendtest hostpowertest hostnvtest hostwifitest hostunpacktest safeboottest flakehunt vdso defconfig tinyconfig

# Switch the active .config to a committed preset and drop the stale generated
# files so the next build regenerates them. defconfig = full build; tinyconfig =
# minimal bootable core.
defconfig tinyconfig:
	@cp $@ $(DOTCONFIG)
	@rm -f $(AUTOCONF_H) $(AUTOCONF_MK)
	@echo "[OK] .config <- $@"

# Run the suite N times, report any test that isn't 100% green (flake hunter).
flakehunt:
	@ITERS=$(or $(ITERS),20) ARCH=$(ARCH) BOARD=$(BOARD) bash tests/flakehunt.sh

# vDSO: a freestanding PIC shared object the kernel maps into every process for
# syscall-free clock_gettime/gettimeofday. Linked with a version script and no
# relocations so it can be mapped without a dynamic loader. (Kernel wiring —
# mapping + vvar updater + AT_SYSINFO_EHDR — lands separately.)
VDSO_SO = $(BUILD_DIR)/vdso-$(ARCH).so
vdso: $(VDSO_SO)
# The vDSO is a user-mode shared object, so it needs a compiler that links one:
# the musl cross compiler when it is installed, else clang and ld.lld for the
# Linux target, so that `make kernel` needs no musl toolchain.
VDSO_HAVE_MUSL = $(shell command -v $(MUSL_CC) 2>/dev/null)
VDSO_CC = $(if $(VDSO_HAVE_MUSL),$(MUSL_CC),clang --target=$(CLANG_TARGET)-linux-gnu -fuse-ld=lld)
VDSO_NM = $(if $(VDSO_HAVE_MUSL),$(MUSL_CC:gcc=nm),llvm-nm)
# MIPS orders .dynsym by its GOT, which .gnu.hash cannot describe
VDSO_HASH = $(if $(filter mips%,$(ARCH)),sysv,both)
$(VDSO_SO): vdso/vdso.c vdso/vdso_$(ARCH).lds vdso/vdso_layout.lds include/uapi/vdso.h
	@mkdir -p $(BUILD_DIR)
	$(VDSO_CC) -ffreestanding -shared -fPIC -fno-stack-protector -nostdlib -O2 -Iinclude \
	    -Wl,--version-script=vdso/vdso_$(ARCH).lds -Wl,-T,vdso/vdso_layout.lds \
	    -Wl,-soname,linux-vdso.so.1 -Wl,--hash-style=$(VDSO_HASH) -Wl,-Bsymbolic \
	    -Wl,-z,max-page-size=4096 -o $@ vdso/vdso.c
	@echo "[OK] $@ ($$($(VDSO_NM) -D $@ 2>/dev/null | grep -c @@) vDSO symbols, no relocs)"

# Embed the vDSO image as a byte array for the kernel to map.
$(BUILD_DIR)/vdso_image.h: $(VDSO_SO)
	@printf 'static const unsigned char vdso_image[] = {\n' > $@
	@od -An -v -tx1 $(VDSO_SO) | sed 's/[0-9a-f][0-9a-f]/0x&,/g' >> $@
	@printf '};\nstatic const unsigned long vdso_image_len = sizeof(vdso_image);\n' >> $@
	@$(VDSO_NM) -D $(VDSO_SO) | sed -n 's/^\([0-9a-f]*\) T __\(kernel\|vdso\)_rt_sigreturn.*/#define VDSO_SIGRETURN_OFF 0x\1UL/p' >> $@

$(BUILD_DIR)/kernel/vdso.o: $(BUILD_DIR)/vdso_image.h

all: initramfs $(TARGET)

# Userspace programs in the initramfs. Core always ships; tests ship unless DEMO=1,
# and a DEMO build does not compile them either (some need glibc headers).
USER_CORE_BINS = userspace/init userspace/hello userspace/echo_server userspace/httpd_test userspace/ranix-sess userspace/ranix-agent userspace/slot userspace/uname
# Auto-discovered: the bench harness plus every userspace/test_*.c. Adding a
# test_*.c is enough — no hand-editing this list (and no more merge conflicts
# from everyone appending to it).
USER_TEST_BINS = userspace/bench $(patsubst %.c,%,$(wildcard userspace/test_*.c)) userspace/test_wximagedyn

initramfs: $(BUILD_DIR)/initramfs.cpio

# The machine the cross builds run on, named for config.guess's sake: it knows
# uname's sysname only as Linux, so on Ranix ("Ranix") dropbear, bash and curl
# stopped at "cannot guess build type". The tools here are Linux-ABI ones.
CONFIGURE_BUILD := $(shell uname -m)-pc-linux-gnu

CACHE_DIR          = .cache
BUSYBOX_APK_CACHED = $(CACHE_DIR)/busybox-$(ARCH).apk
BUSYBOX_EXTRACT    = $(CACHE_DIR)/busybox-$(ARCH)
APK_DIR            = $(CACHE_DIR)/apk-$(ARCH)
APK_STATIC_BIN     = $(APK_DIR)/apk.static
APK_PKGS           = $(APK_DIR)/musl.apk $(APK_DIR)/tree.apk
APK_KEYS_DIR       = $(APK_DIR)/keys
APK_CACERTS        = $(APK_DIR)/ca-certificates.crt
BASH_CACHED        = $(CACHE_DIR)/bash-dynamic-$(ARCH)
CURL_BIN           = $(CACHE_DIR)/curl-$(ARCH)/src/curl
STRACE_BIN         = $(CACHE_DIR)/strace-$(ARCH)/src/strace
STRACE_DEP         = $(if $(filter x86_64,$(ARCH)),$(STRACE_BIN))   # x86_64 images only, for now
SSL_SERVER_BIN     = $(CACHE_DIR)/mbedtls-$(ARCH)/ssl_server
PYTHON_HOST        = $(CACHE_DIR)/python-host/python
PYTHON_BIN         = $(CACHE_DIR)/python-$(ARCH)/python
PYTHON_ZIP         = $(CACHE_DIR)/python-$(ARCH)/python$(subst .,,$(PY_XY)).zip
# Debian dpkg staging (x86_64 only). DEB_ROOTFS is the extracted .deb closure
# laid out at real multiarch paths (/usr/bin, /bin, /lib/x86_64-linux-gnu, ...)
# ready to copy straight into the initramfs; the marker file gates the rule.
DEB_DIR            = $(CACHE_DIR)/deb-amd64
DEB_ROOTFS         = $(CACHE_DIR)/deb-rootfs-amd64
# A staged rootfs is rebuilt when the script that stages it changes. The stamp's
# name carries the script's content hash, not its mtime: trees are unpacked with
# fresh mtimes and share .cache, so an mtime rule would restage every build, and
# no rule at all kept a pacman wrapper fixed in stage-arch.sh out of every image.
DEB_STAMP          = $(DEB_ROOTFS)/.stamp-$(shell cat scripts/fetch-deb.sh scripts/stage-apt.sh scripts/deb-repo-index.py | sha256sum | cut -c1-12)
# Arch pacman staging (x86_64 only): ARCH_ROOTFS holds the /opt/arch prefix +
# pacman wrapper + local file repo, ready to copy into the initramfs.
ARCH_ROOTFS        = $(CACHE_DIR)/arch-rootfs-x86_64
ARCH_STAMP         = $(ARCH_ROOTFS)/.stamp-$(shell cat scripts/stage-arch.sh scripts/fetch-arch.sh | sha256sum | cut -c1-12)

# mbedTLS — userspace TLS/HTTPS, cross-built static like bash/busybox
MBEDTLS_VER    = 3.6.2
MBEDTLS_URL    = https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$(MBEDTLS_VER)/mbedtls-$(MBEDTLS_VER).tar.bz2
MBEDTLS_TAR    = $(CACHE_DIR)/mbedtls-$(MBEDTLS_VER).tar.bz2
MBEDTLS_DIR    = $(CACHE_DIR)/mbedtls-$(ARCH)
MBEDTLS_A      = $(MBEDTLS_DIR)/library/libmbedtls.a
MUSL_AR        = $(MUSL_CC:gcc=ar)

# dropbear — SSH server + client (dbclient), cross-built static multi-binary.
# Self-contained crypto (libtomcrypt/libtommath), no external deps.
DROPBEAR_VER    = 2026.91
DROPBEAR_URL    = https://matt.ucc.asn.au/dropbear/releases/dropbear-$(DROPBEAR_VER).tar.bz2
DROPBEAR_TAR    = $(CACHE_DIR)/dropbear-$(DROPBEAR_VER).tar.bz2
DROPBEAR_DIR    = $(CACHE_DIR)/dropbear-$(ARCH)
DROPBEAR_BIN    = $(DROPBEAR_DIR)/dropbearmulti

dropbear: $(DROPBEAR_BIN)
$(DROPBEAR_BIN):
	@mkdir -p $(CACHE_DIR)
	@if [ ! -f "$(DROPBEAR_TAR)" ]; then echo "Downloading dropbear $(DROPBEAR_VER)..."; \
		wget -q "$(DROPBEAR_URL)" -O "$(DROPBEAR_TAR)" || { rm -f "$(DROPBEAR_TAR)"; echo "ERROR: dropbear download failed"; exit 1; }; fi
	@rm -rf "$(DROPBEAR_DIR)"; mkdir -p "$(DROPBEAR_DIR)"
	@tar xjf "$(DROPBEAR_TAR)" -C "$(DROPBEAR_DIR)" --strip-components=1
	@echo "Building dropbear (static multi) for $(ARCH)..."
	@cd "$(DROPBEAR_DIR)" && CC="$(MUSL_CC)" ./configure --host=$(ARCH)-linux-musl --build=$(CONFIGURE_BUILD) \
		--disable-zlib --disable-syslog --disable-lastlog --disable-utmp --disable-utmpx --disable-wtmp >/dev/null 2>&1
	@cd "$(DROPBEAR_DIR)" && $(MAKE) CC="$(MUSL_CC)" MULTI=1 STATIC=1 \
		PROGRAMS="dropbear dbclient dropbearkey scp" -j$$(nproc) >/dev/null 2>&1
	@llvm-strip "$@" 2>/dev/null || true
	@echo "[OK] dropbear $(DROPBEAR_VER) for $(ARCH) ($$(du -h $@ | cut -f1))"

# doom — the try image's game (DEMO=1, x86_64): fbDOOM, a Chocolate Doom port
# that draws on /dev/fb0 and reads the console keyboard in K_MEDIUMRAW, with
# Freedoom Phase 1 as its game data. Both are third-party and keep their
# licences (fbDOOM GPL-2.0-or-later, Freedoom BSD-3-Clause): their sources are
# fetched pinned by hash, and `make doom-sources` puts them, the patch and the
# licence texts in build/doom-sources/ for the release's third-party sources
# set. The tree holds only userspace/fbdoom/: the patch (GPL, like fbDOOM) and
# the `doom` wrapper. id's shareware DOOM1.WAD is not used: its README asks for
# distribution but grants no licence to bundle it into another product.
# DOOM_CACHE: where the downloads are kept (a shared CACHE_DIR stays untouched).
DOOM_CACHE     ?= $(CACHE_DIR)
FBDOOM_REV      = e52885ff8a4cba99586c33b09339a9a56a69c041
FBDOOM_URL      = https://codeload.github.com/maximevince/fbDOOM/tar.gz/$(FBDOOM_REV)
FBDOOM_SHA256   = 216901bd4afeb0d37fd0100e986c909d8b4300d9c4eb9feeabe569b1e8b0551e
FBDOOM_TAR      = $(DOOM_CACHE)/fbDOOM-$(FBDOOM_REV).tar.gz
FBDOOM_DIR      = $(BUILD_DIR)/fbdoom
FBDOOM_BIN      = $(FBDOOM_DIR)/fbdoom/fbdoom
FREEDOOM_VER    = 0.13.0
FREEDOOM_URL    = https://github.com/freedoom/freedoom/releases/download/v$(FREEDOOM_VER)/freedoom-$(FREEDOOM_VER).zip
FREEDOOM_SHA256 = 3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59
FREEDOOM_ZIP    = $(DOOM_CACHE)/freedoom-$(FREEDOOM_VER).zip
FREEDOOM_DIR    = $(BUILD_DIR)/freedoom
GPL2_URL        = https://raw.githubusercontent.com/spdx/license-list-data/v3.25.0/text/GPL-2.0-or-later.txt
GPL2_SHA256     = aaf135472f81c5b4a0dca9367e5bb5e9750032b5bebe5442b36e4c0a47430df3
GPL2_TXT        = $(DOOM_CACHE)/GPL-2.0-or-later.txt
DOOM_DEP        = $(if $(and $(DEMO),$(filter x86_64,$(ARCH))),$(FBDOOM_BIN) $(FREEDOOM_DIR)/.stamp)

# doom_fetch URL FILE SHA256: download once, refuse a file whose hash differs
define doom_fetch
	@mkdir -p $(DOOM_CACHE)
	@if [ ! -s "$(2)" ]; then echo "Downloading $(notdir $(2))..."; \
		wget -q "$(1)" -O "$(2).part" && mv "$(2).part" "$(2)" || { rm -f "$(2).part"; echo "ERROR: $(1) download failed"; exit 1; }; fi
	@echo "$(3)  $(2)" | sha256sum -c --quiet - || { echo "ERROR: $(2): sha256 is not $(3)"; exit 1; }
endef

$(FBDOOM_TAR):
	$(call doom_fetch,$(FBDOOM_URL),$@,$(FBDOOM_SHA256))
$(FREEDOOM_ZIP):
	$(call doom_fetch,$(FREEDOOM_URL),$@,$(FREEDOOM_SHA256))
$(GPL2_TXT):
	$(call doom_fetch,$(GPL2_URL),$@,$(GPL2_SHA256))

$(FBDOOM_BIN): $(FBDOOM_TAR) userspace/fbdoom/fbdoom-ranix.patch
	@rm -rf "$(FBDOOM_DIR)"; mkdir -p "$(FBDOOM_DIR)"
	@tar xzf "$(FBDOOM_TAR)" -C "$(FBDOOM_DIR)" --strip-components=1
	@cd "$(FBDOOM_DIR)" && patch -s -p1 < "$(CURDIR)/userspace/fbdoom/fbdoom-ranix.patch"
	@echo "Building fbDOOM for $(ARCH)..."
	@$(MAKE) -C "$(FBDOOM_DIR)/fbdoom" NOSDL=1 CC="$(MUSL_CC)" CROSS_COMPILE= \
		CFLAGS="-O2 -Wall -DNORMALUNIX -DLINUX -DSNDSERV" LDFLAGS="-static -Wl,--gc-sections" \
		-j$$(nproc) >$(FBDOOM_DIR)/build.log 2>&1; [ -x "$@" ] || { tail -20 $(FBDOOM_DIR)/build.log; exit 1; }
	@llvm-strip "$@" 2>/dev/null || strip "$@" 2>/dev/null || true
	@echo "[OK] fbDOOM for $(ARCH) ($$(du -h $@ | cut -f1))"

# freedoom1.wad gzip'ed without a timestamp; the doom wrapper unpacks it once
$(FREEDOOM_DIR)/.stamp: $(FREEDOOM_ZIP) $(GPL2_TXT)
	@rm -rf "$(FREEDOOM_DIR)"; mkdir -p "$(FREEDOOM_DIR)"
	@python3 -I -c 'import sys, zipfile; z = zipfile.ZipFile(sys.argv[1]); \
		[open(sys.argv[2] + "/" + n.split("/")[-1], "wb").write(z.read(n)) for n in z.namelist() \
		 if n.split("/")[-1] in ("freedoom1.wad", "COPYING.txt", "CREDITS.txt")]' "$(FREEDOOM_ZIP)" "$(FREEDOOM_DIR)"
	@gzip -9n "$(FREEDOOM_DIR)/freedoom1.wad"
	@touch $@

.PHONY: doom doom-sources
doom: $(FBDOOM_BIN) $(FREEDOOM_DIR)/.stamp

# The corresponding sources of what a DEMO image's doom is made of
doom-sources: $(FBDOOM_TAR) $(FREEDOOM_ZIP) $(GPL2_TXT)
	@rm -rf $(BUILD_DIR)/doom-sources; mkdir -p $(BUILD_DIR)/doom-sources
	@cp $(FBDOOM_TAR) $(FREEDOOM_ZIP) $(GPL2_TXT) userspace/fbdoom/fbdoom-ranix.patch $(BUILD_DIR)/doom-sources/
	@printf 'fbDOOM %s (GPL-2.0-or-later) %s\nFreedoom %s (BSD-3-Clause) %s\npatch: fbdoom-ranix.patch\n' \
		$(FBDOOM_REV) $(FBDOOM_URL) $(FREEDOOM_VER) $(FREEDOOM_URL) > $(BUILD_DIR)/doom-sources/SOURCES
	@echo "[OK] build/doom-sources"

bash-static: $(BASH_CACHED)

$(BASH_CACHED):
	@mkdir -p $(CACHE_DIR)
	@if [ ! -f "$(CACHE_DIR)/bash-$(BASH_VER).tar.gz" ]; then \
		echo "Downloading bash $(BASH_VER) source..."; \
		wget -q "$(BASH_SRC_URL)" -O "$(CACHE_DIR)/bash-$(BASH_VER).tar.gz" || \
		    { rm -f "$(CACHE_DIR)/bash-$(BASH_VER).tar.gz"; echo "ERROR: bash download failed"; exit 1; }; \
	fi
	@echo "Building dynamic bash for $(ARCH)..."
	@rm -rf "$(CACHE_DIR)/bash-build-$(ARCH)"
	@mkdir -p "$(CACHE_DIR)/bash-build-$(ARCH)"
	@tar xzf "$(CACHE_DIR)/bash-$(BASH_VER).tar.gz" -C "$(CACHE_DIR)/bash-build-$(ARCH)" --strip-components=1
	@cd "$(CACHE_DIR)/bash-build-$(ARCH)" && \
	    CC="$(MUSL_CC)" \
	    CFLAGS="-O2" \
	    ./configure --host=$(ARCH)-linux-musl --build=$(CONFIGURE_BUILD) \
	                --without-bash-malloc \
	                --disable-nls \
	                > /dev/null 2>&1 && \
	    $(MAKE) -j$$(nproc) > /dev/null 2>&1
	@cp "$(CACHE_DIR)/bash-build-$(ARCH)/bash" "$@"
	@llvm-strip "$@" 2>/dev/null || strip "$@" 2>/dev/null || true
	@echo "[OK] bash-dynamic for $(ARCH) ready ($$(du -h $@ | cut -f1)), interp $$(readelf -l "$@" 2>/dev/null | grep -o '/lib/ld-musl[^]]*' | head -1)"

apk-static: $(APK_STATIC_BIN)

$(APK_STATIC_BIN):
	@mkdir -p $(APK_DIR)
	@for p in apk-tools-static musl tree; do \
		[ -s "$(APK_DIR)/$$p.apk" ] || $(FETCH_APK) $$p "$(APK_DIR)/$$p.apk" || exit 1; \
	done
	@tar xzf "$(APK_DIR)/apk-tools-static.apk" -C "$(APK_DIR)" sbin/apk.static 2>/dev/null
	@cp "$(APK_DIR)/sbin/apk.static" "$@"
	@chmod +x "$@"
	@echo "[OK] apk.static for $(ARCH) ready ($$(du -h $@ | cut -f1))"

# Alpine signing keys for the target arch, extracted from the cached alpine-keys
# apk. The per-arch set under usr/share/apk/keys/$(ARCH) carries the key that
# signs the v3.21 APKINDEX, so a live `apk add` verifies without --allow-untrusted.
$(APK_KEYS_DIR):
	@mkdir -p "$(APK_DIR)"
	@[ -s "$(APK_DIR)/alpine-keys.apk" ] || $(FETCH_APK) alpine-keys "$(APK_DIR)/alpine-keys.apk"
	@rm -rf "$@" "$(APK_DIR)/usr" && mkdir -p "$@"
	@gzip -dc "$(APK_DIR)/alpine-keys.apk" 2>/dev/null | \
	    tar x -C "$(APK_DIR)" usr/share/apk/keys 2>/dev/null
	@cp "$(APK_DIR)"/usr/share/apk/keys/$(ARCH)/*.rsa.pub "$@/"

# Mozilla CA bundle extracted from Alpine's ca-certificates-bundle apk, cached for
# the initramfs so live HTTPS package fetches verify the mirror certificate.
$(APK_CACERTS):
	@mkdir -p "$(APK_DIR)"
	@[ -s "$(APK_DIR)/ca-certificates-bundle.apk" ] || $(FETCH_APK) ca-certificates-bundle "$(APK_DIR)/ca-certificates-bundle.apk"
	@tar xzf "$(APK_DIR)/ca-certificates-bundle.apk" -C "$(APK_DIR)" etc/ssl/certs/ca-certificates.crt 2>/dev/null
	@cp "$(APK_DIR)/etc/ssl/certs/ca-certificates.crt" "$@"

# Debian dpkg + closure: fetch the .deb set on the host, extract it into a rootfs
# laid out at real multiarch paths, and seed a minimal /var/lib/dpkg admin dir so
# `dpkg -i` can configure packages offline. libc6 is pre-marked installed (Ranix
# ships the host glibc, which satisfies the libc6 dependency); ldconfig and
# start-stop-daemon are no-op stubs dpkg requires on PATH. x86_64 only.
$(DEB_STAMP):
ifeq ($(ARCH),x86_64)
	@if command -v dpkg-deb >/dev/null 2>&1; then \
		sh scripts/fetch-deb.sh "$(CACHE_DIR)" "$(DEB_SUITE)" amd64 $(DEB_PKGS) >/dev/null || \
		    { echo "[skip] dpkg: Debian package fetch failed"; exit 0; }; \
		rm -rf "$(DEB_ROOTFS)"; mkdir -p "$(DEB_ROOTFS)"; \
		for d in "$(DEB_DIR)"/*.deb; do \
			case "$$d" in *hello_*) continue;; esac; \
			dpkg-deb -x "$$d" "$(DEB_ROOTFS)" 2>/dev/null; \
		done; \
		mkdir -p "$(DEB_ROOTFS)/sbin"; \
		printf '#!/bin/sh\nexit 0\n' > "$(DEB_ROOTFS)/sbin/ldconfig"; \
		printf '#!/bin/sh\nexit 0\n' > "$(DEB_ROOTFS)/sbin/start-stop-daemon"; \
		chmod +x "$(DEB_ROOTFS)/sbin/ldconfig" "$(DEB_ROOTFS)/sbin/start-stop-daemon"; \
		mkdir -p "$(DEB_ROOTFS)/var/lib/dpkg/info" "$(DEB_ROOTFS)/var/lib/dpkg/updates" \
		         "$(DEB_ROOTFS)/var/lib/dpkg/triggers" "$(DEB_ROOTFS)/var/log"; \
		printf 'Package: libc6\nStatus: install ok installed\nPriority: required\nSection: libs\nMaintainer: Ranix <root@ranix>\nArchitecture: amd64\nVersion: 2.36-9\nDescription: GNU C Library shared libraries (provided by Ranix host glibc)\n\n' \
		    > "$(DEB_ROOTFS)/var/lib/dpkg/status"; \
		: > "$(DEB_ROOTFS)/var/lib/dpkg/available"; \
		cp "$(DEB_DIR)"/hello_*.deb "$(DEB_ROOTFS)/hello.deb"; \
		rm -rf "$(DEB_ROOTFS)/.hellosrc"; \
		dpkg-deb --raw-extract "$(DEB_ROOTFS)/hello.deb" "$(DEB_ROOTFS)/.hellosrc" >/dev/null 2>&1 && \
		    dpkg-deb -Zgzip --build "$(DEB_ROOTFS)/.hellosrc" "$(DEB_ROOTFS)/hello-gz.deb" >/dev/null 2>&1; \
		rm -rf "$(DEB_ROOTFS)/.hellosrc"; \
		sh scripts/stage-apt.sh "$(CACHE_DIR)" "$(DEB_SUITE)" "$(DEB_DIR)" "$(DEB_ROOTFS)" \
		    $(DEB_APT_TARGET) $(DEB_APT_PKGS) || { echo "[skip] apt: staging failed"; }; \
		touch "$@"; \
		echo "[OK] Debian dpkg rootfs staged (x86_64)"; \
	else echo "[skip] dpkg: dpkg-deb not on host, Debian package path unavailable"; fi
else
	@true
endif

# Arch pacman + closure: fetch the .pkg.tar.zst set on the host, build the
# self-contained /opt/arch prefix (Arch glibc + pacman + libalpm closure), the
# pacman wrapper, an empty local db and a local file repo over the target
# package. Needs python3 (drives libzstd via ctypes — the host has no zstd CLI)
# and network to a package mirror; skips cleanly otherwise. x86_64 only.
$(ARCH_STAMP):
ifeq ($(ARCH),x86_64)
	@if command -v python3 >/dev/null 2>&1; then \
		rm -rf "$(ARCH_ROOTFS)"; mkdir -p "$(ARCH_ROOTFS)"; \
		if sh scripts/stage-arch.sh "$(CACHE_DIR)" "$(ARCH_ROOTFS)" $(ARCH_PKG_TARGET); then \
			touch "$@"; echo "[OK] Arch pacman rootfs staged (x86_64)"; \
		else echo "[skip] pacman: Arch staging failed (mirror down?)"; fi; \
	else echo "[skip] pacman: python3 not on host, Arch package path unavailable"; fi
else
	@true
endif

# Extract the musl 1.2.5 ld-musl loader from the cached Alpine musl.apk; this is
# the system loader (LDSO_SRC) shipped to /lib. Depends on apk-static, which
# downloads musl.apk.
$(LDSO_SRC): $(APK_STATIC_BIN)
	@tar xzf "$(APK_DIR)/musl.apk" -C "$(APK_DIR)" lib/$(LDSO_NAME) 2>/dev/null
	@chmod +x "$@"

ifdef GLIBC_SYSROOT
$(GLIBC_SYSROOT_DEP):
	@sh scripts/glibc-sysroot.sh "$(CACHE_DIR)" "$(DEB_SUITE)" "$(GLIBC_SYSROOT)"
endif

$(GLIBC_TEST_BIN): $(GLIBC_TEST_SRC) $(GLIBC_SYSROOT_DEP)
	@if command -v $(GLIBC_HOST_CC) >/dev/null && [ -e $(GLIBC_LDSO) ] && [ -e $(GLIBC_LIBC) ]; then \
		$(GLIBC_HOST_CC) $(GLIBC_CFLAGS) -O2 -o $@ $< && \
		echo "[OK] c-glibc (stock glibc) built for $(ARCH)"; \
	else echo "[skip] c-glibc: stock glibc toolchain/loader unavailable"; fi

$(GLIBC_SPAWN_BIN): $(GLIBC_SPAWN_SRC) $(GLIBC_SYSROOT_DEP)
	@if command -v $(GLIBC_HOST_CC) >/dev/null && [ -e $(GLIBC_LDSO) ] && [ -e $(GLIBC_LIBC) ]; then \
		$(GLIBC_HOST_CC) $(GLIBC_CFLAGS) -O2 -pthread -o $@ $< && \
		echo "[OK] c-glibcspawn (stock glibc) built for $(ARCH)"; \
	else echo "[skip] c-glibcspawn: stock glibc toolchain/loader unavailable"; fi
GLIBC_TEST_DEP = $(GLIBC_TEST_BIN) $(GLIBC_SPAWN_BIN)
ifeq ($(ARCH),x86_64)
DEB_DEP = $(DEB_STAMP)
ARCH_DEP = $(ARCH_STAMP)
endif

# The staging tree starts empty every time, and which kind it is (DEMO=1 or
# the test one) is a prerequisite: a DEMO ISO built after a suite run kept every
# test binary still sitting in build/initramfs (352 MB instead of 186) and, with
# no file newer, could even be the test image itself with /test.sh in it.
INITRAMFS_MODE = $(BUILD_DIR)/initramfs-$(if $(DEMO),demo,full)$(if $(NO_ARCH_TREE),-noarch,).mode
$(INITRAMFS_MODE):
	@mkdir -p $(BUILD_DIR)
	@rm -f $(BUILD_DIR)/initramfs-*.mode
	@touch $@

# The console keymaps the image's loadkeys loads through busybox loadkmap
# (KDSKBENT): scripts/mkbmap.c writes them from the kernel's own tables.
KEYMAP_BMAPS = $(BUILD_DIR)/keymaps/us.bmap $(BUILD_DIR)/keymaps/tr.bmap

$(BUILD_DIR)/host/mkbmap: scripts/mkbmap.c kernel/tty/keymaps.c include/kernel/tty/keymaps.h
	@mkdir -p $(dir $@)
	@cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude scripts/mkbmap.c kernel/tty/keymaps.c -o $@

$(BUILD_DIR)/keymaps/%.bmap: $(BUILD_DIR)/host/mkbmap
	@mkdir -p $(dir $@)
	@$< $* > $@.part && mv $@.part $@

$(BUILD_DIR)/initramfs.cpio: $(USER_CORE_BINS) $(if $(DEMO),,$(USER_TEST_BINS)) $(DOOM_DEP) $(KEYMAP_BMAPS) userspace/loadkeys $(BASH_CACHED) $(DROPBEAR_BIN) $(CURL_BIN) $(STRACE_DEP) $(SSL_SERVER_BIN) $(PYTHON_BIN) $(APK_STATIC_BIN) $(APK_KEYS_DIR) $(APK_CACERTS) $(LDSO_SRC) $(GLIBC_TEST_DEP) $(DEB_DEP) $(ARCH_DEP) $(wildcard $(TEST_SCRIPT)) $(INITRAMFS_MODE)
	@rm -rf $(BUILD_DIR)/initramfs
	@mkdir -p $(BUILD_DIR)/initramfs/bin $(BUILD_DIR)/initramfs/etc \
	           $(BUILD_DIR)/initramfs/home/test $(CACHE_DIR)
	@cp $(USER_CORE_BINS) $(BUILD_DIR)/initramfs/bin/
	@ln -sf ranix-agent $(BUILD_DIR)/initramfs/bin/ranix-ajan   # its old name, for scripts that still call it
	@if [ -z "$(DEMO)" ]; then cp $(USER_TEST_BINS) $(BUILD_DIR)/initramfs/bin/; fi
	@if [ -z "$(DEMO)" ] && [ -f $(BUILD_DIR)/initramfs/bin/test_suidhelper ]; then \
		chmod u+s $(BUILD_DIR)/initramfs/bin/test_suidhelper; fi
	@mkdir -p $(BUILD_DIR)/initramfs/lib
	@cp $(LDSO_SRC) $(BUILD_DIR)/initramfs/lib/$(LDSO_NAME)
	@if [ -z "$(DEMO)" ]; then cp userspace/libfoo.so $(BUILD_DIR)/initramfs/lib/; fi
	@if [ ! -s "$(BUSYBOX_APK_CACHED)" ]; then \
		$(FETCH_APK) busybox-static "$(BUSYBOX_APK_CACHED)" && \
		mkdir -p "$(BUSYBOX_EXTRACT)" && \
		tar xzf "$(BUSYBOX_APK_CACHED)" -C "$(BUSYBOX_EXTRACT)" 2>/dev/null; \
	fi
	@cp "$(BUSYBOX_EXTRACT)/bin/busybox.static" $(BUILD_DIR)/initramfs/bin/busybox
	@# what the image was made of on this day, for whoever reads a test's result later
	@python3 -I scripts/fetch-apk.py --versions "$(BUSYBOX_APK_CACHED)" "$(APK_DIR)"/*.apk > $(BUILD_DIR)/initramfs/etc/alpine-packages
	@chmod +x $(BUILD_DIR)/initramfs/bin/busybox
	@for cmd in sh ls cat touch mkdir rmdir rm cp mv ln chmod grep sed find \
	            ps kill df free top head tail wc echo printf vi \
	            reboot poweroff halt mount umount dmesg \
	            awk sort uniq cut tr rev xargs dd stat du diff \
	            env tee seq sleep date id whoami hostname \
	            true false dirname basename pwd uptime nproc \
	            timeout test expr yes which readlink ping nc wget ip \
	            su login passwd mkswap swapon swapoff clear; do \
		ln -sf busybox $(BUILD_DIR)/initramfs/bin/$$cmd; \
	done
	@chmod u+s $(BUILD_DIR)/initramfs/bin/su
	@for cmd in loadkmap dumpkmap kbd_mode showkey; do ln -sf busybox $(BUILD_DIR)/initramfs/bin/$$cmd; done
	@mkdir -p $(BUILD_DIR)/initramfs/usr/share/keymaps
	@cp $(KEYMAP_BMAPS) $(BUILD_DIR)/initramfs/usr/share/keymaps/
	@install -m 755 userspace/loadkeys $(BUILD_DIR)/initramfs/bin/loadkeys
	@cp "$(BASH_CACHED)" $(BUILD_DIR)/initramfs/bin/bash
	@chmod +x $(BUILD_DIR)/initramfs/bin/bash
	@cp "$(CURL_BIN)" $(BUILD_DIR)/initramfs/bin/curl
	@if [ -n "$(STRACE_DEP)" ]; then mkdir -p $(BUILD_DIR)/initramfs/usr/bin && cp "$(STRACE_BIN)" $(BUILD_DIR)/initramfs/usr/bin/strace; fi
	@chmod +x $(BUILD_DIR)/initramfs/bin/curl
	@if [ -z "$(DEMO)" ]; then cp "$(SSL_SERVER_BIN)" $(BUILD_DIR)/initramfs/bin/ssl_server; \
		chmod +x $(BUILD_DIR)/initramfs/bin/ssl_server; fi    # the curl test's, with mbedTLS's public test key
	@if [ -x "$(PYTHON_BIN)" ]; then \
		cp "$(PYTHON_BIN)" $(BUILD_DIR)/initramfs/bin/python3; \
		chmod +x $(BUILD_DIR)/initramfs/bin/python3; \
		ln -sf python3 $(BUILD_DIR)/initramfs/bin/python; \
		mkdir -p $(BUILD_DIR)/initramfs/usr/lib; \
		cp "$(PYTHON_ZIP)" $(BUILD_DIR)/initramfs/usr/lib/python$(subst .,,$(PY_XY)).zip; \
	fi
	@if [ -x "$(GLIBC_TEST_BIN)" ]; then \
		cp "$(GLIBC_TEST_BIN)" $(BUILD_DIR)/initramfs/bin/c-glibc; \
		chmod +x $(BUILD_DIR)/initramfs/bin/c-glibc; \
		mkdir -p $(BUILD_DIR)/initramfs/$(dir $(GLIBC_LDSO_DST)) $(BUILD_DIR)/initramfs/$(dir $(GLIBC_LIBC_DST)); \
		cp "$(GLIBC_LDSO)" $(BUILD_DIR)/initramfs/$(GLIBC_LDSO_DST); \
		cp "$(GLIBC_LIBC)" $(BUILD_DIR)/initramfs/$(GLIBC_LIBC_DST); \
		[ -e "$(GLIBC_LIBM)" ] && cp "$(GLIBC_LIBM)" $(BUILD_DIR)/initramfs/$(GLIBC_LIBM_DST); \
		if [ "$(ARCH)" = "x86_64" ] && [ -x "$(GNU_COREUTILS_BIN)" ]; then \
			cp "$(GNU_COREUTILS_BIN)" $(BUILD_DIR)/initramfs/bin/gnu-echo; \
			chmod +x $(BUILD_DIR)/initramfs/bin/gnu-echo; \
		fi; \
		if [ -x "$(GLIBC_SPAWN_BIN)" ]; then \
			cp "$(GLIBC_SPAWN_BIN)" $(BUILD_DIR)/initramfs/bin/c-glibcspawn; \
			chmod +x $(BUILD_DIR)/initramfs/bin/c-glibcspawn; \
		fi; \
	fi
	@if [ "$(ARCH)" = "x86_64" ] && [ -f "$(DEB_STAMP)" ]; then \
		(cd "$(DEB_ROOTFS)" && find . \( -path ./hello.deb -o -name '.stamp*' \) -prune -o -print | cpio -pdu --quiet "$(CURDIR)/$(BUILD_DIR)/initramfs" 2>/dev/null); \
		mkdir -p $(BUILD_DIR)/initramfs/var/cache; \
		cp "$(DEB_ROOTFS)/hello.deb" $(BUILD_DIR)/initramfs/var/cache/hello.deb; \
		[ -f "$(DEB_ROOTFS)/hello-gz.deb" ] && cp "$(DEB_ROOTFS)/hello-gz.deb" $(BUILD_DIR)/initramfs/var/cache/hello-gz.deb; \
	fi
	@# NO_ARCH_TREE=1: an image without the Arch userland (pacman), e.g. one
	@# published with its third-party sources alongside, whose Arch part has none
	@if [ "$(ARCH)" = "x86_64" ] && [ -f "$(ARCH_STAMP)" ] && [ -z "$(NO_ARCH_TREE)" ]; then \
		rm -rf $(BUILD_DIR)/initramfs/opt/arch $(BUILD_DIR)/initramfs/srv/pacmanrepo \
		       $(BUILD_DIR)/initramfs/var/cache/pacman; \
		(cd "$(ARCH_ROOTFS)" && find . -name '.stamp*' -prune -o -print | cpio -pdu --quiet "$(CURDIR)/$(BUILD_DIR)/initramfs" 2>/dev/null); \
	fi
	@if [ -x "$(APK_STATIC_BIN)" ]; then \
		cp "$(APK_STATIC_BIN)" $(BUILD_DIR)/initramfs/bin/apk.static; \
		chmod +x $(BUILD_DIR)/initramfs/bin/apk.static; \
		mkdir -p $(BUILD_DIR)/initramfs/etc/apk/keys \
		         $(BUILD_DIR)/initramfs/var/apkrepo; \
		echo "$(ARCH)" > $(BUILD_DIR)/initramfs/etc/apk/arch; \
		cp "$(APK_DIR)/musl.apk" $(BUILD_DIR)/initramfs/var/apkrepo/musl.apk; \
		cp "$(APK_DIR)/tree.apk" $(BUILD_DIR)/initramfs/var/apkrepo/tree.apk; \
		cp "$(APK_KEYS_DIR)"/*.rsa.pub $(BUILD_DIR)/initramfs/etc/apk/keys/ 2>/dev/null; \
		if [ -f "$(APK_CACERTS)" ]; then \
			mkdir -p $(BUILD_DIR)/initramfs/etc/ssl/certs; \
			cp "$(APK_CACERTS)" $(BUILD_DIR)/initramfs/etc/ssl/certs/ca-certificates.crt; \
			cp "$(APK_CACERTS)" $(BUILD_DIR)/initramfs/etc/ssl/cert.pem; \
		fi; \
	fi
	@if [ -n "$(DOOM_DEP)" ]; then \
		mkdir -p $(BUILD_DIR)/initramfs/usr/games $(BUILD_DIR)/initramfs/usr/share/games/doom \
		         $(BUILD_DIR)/initramfs/usr/share/doc/fbdoom $(BUILD_DIR)/initramfs/usr/share/doc/freedoom; \
		cp "$(FBDOOM_BIN)" $(BUILD_DIR)/initramfs/usr/games/fbdoom; \
		cp "$(FREEDOOM_DIR)/freedoom1.wad.gz" $(BUILD_DIR)/initramfs/usr/share/games/doom/; \
		cp userspace/fbdoom/doom $(BUILD_DIR)/initramfs/bin/doom; chmod 755 $(BUILD_DIR)/initramfs/bin/doom; \
		cp "$(GPL2_TXT)" $(BUILD_DIR)/initramfs/usr/share/doc/fbdoom/COPYING; \
		cp userspace/fbdoom/fbdoom-ranix.patch $(BUILD_DIR)/initramfs/usr/share/doc/fbdoom/; \
		printf 'fbDOOM %s, https://github.com/maximevince/fbDOOM\nGPL-2.0-or-later (COPYING), changed for Ranix (fbdoom-ranix.patch)\n' \
			$(FBDOOM_REV) > $(BUILD_DIR)/initramfs/usr/share/doc/fbdoom/README; \
		cp "$(FREEDOOM_DIR)/COPYING.txt" "$(FREEDOOM_DIR)/CREDITS.txt" $(BUILD_DIR)/initramfs/usr/share/doc/freedoom/; \
	fi
	@cp "$(DROPBEAR_BIN)" $(BUILD_DIR)/initramfs/bin/dropbearmulti
	@chmod +x $(BUILD_DIR)/initramfs/bin/dropbearmulti
	@for c in dropbear dbclient dropbearkey scp ssh; do ln -sf dropbearmulti $(BUILD_DIR)/initramfs/bin/$$c; done
	@mkdir -p $(BUILD_DIR)/initramfs/etc/dropbear $(BUILD_DIR)/initramfs/root/.ssh
	@if [ -z "$(DEMO)" ] && [ -f $(TEST_SCRIPT) ]; then cp $(TEST_SCRIPT) $(BUILD_DIR)/initramfs/test.sh; fi
	@# _apt: apt drops to it for downloads ("No sandbox user '_apt'" otherwise), as on Debian
	@printf 'root:x:0:0:root:/root:/bin/bash\ntest:x:1000:1000:Test User:/home/test:/bin/sh\n_apt:x:42:65534::/nonexistent:/usr/sbin/nologin\n' \
	    > $(BUILD_DIR)/initramfs/etc/passwd
	@printf '/bin/sh\n/bin/bash\n' > $(BUILD_DIR)/initramfs/etc/shells
	@# what fastfetch, neofetch and scripts read for the system's name; the version from gen_ksyms.sh, its one place
	@sh scripts/os-release.sh > $(BUILD_DIR)/initramfs/etc/os-release
	@rm -f $(BUILD_DIR)/initramfs/etc/shadow
	@# the suite logs in with these known passwords (c-login, su); a DEMO image someone
	@# downloads has both accounts locked, its shell is root already
	@if [ -n "$(DEMO)" ]; then printf 'root:!:19900:0:99999:7:::\ntest:!:19900:0:99999:7:::\n'; \
	else printf 'root:$$6$$ranixsalt$$.hGbivmRHVhZxfxORfv1MD0sy40LgabzFqZTIyXG4KhrIN/YF.rMrSGyJrMMXSi8loXADZl.uX7/8UWcfZA2q1:19900:0:99999:7:::\ntest:$$6$$testsalt1$$lXcMUCMFONojgODTdrEnx7EPsgOI/v0k3TnAx/ahXxEkWgqhD/FFSAdlwaBXL3Ofgj/mPWy5.k8RlqZTAGA1T1:19900:0:99999:7:::\n'; fi \
	    > $(BUILD_DIR)/initramfs/etc/shadow
	@chmod 640 $(BUILD_DIR)/initramfs/etc/shadow
	@printf 'root:x:0:\ntest:x:1000:\nnogroup:x:65534:\n' > $(BUILD_DIR)/initramfs/etc/group
	@mkdir -p $(BUILD_DIR)/initramfs/fstabtmp
	@printf 'tmpfs /fstabtmp tmpfs defaults 0 0\nproc /proc proc defaults 0 0\n' > $(BUILD_DIR)/initramfs/etc/fstab
	@printf 'nameserver 10.0.2.3\nsearch localdomain\noptions ndots:1 timeout:2 attempts:2\n' > $(BUILD_DIR)/initramfs/etc/resolv.conf
	@mkdir -p $(BUILD_DIR)/initramfs/etc/ssl/certs
	@if [ -f /etc/ssl/certs/ca-certificates.crt ]; then \
		cp /etc/ssl/certs/ca-certificates.crt $(BUILD_DIR)/initramfs/etc/ssl/certs/ca-certificates.crt; fi
	@mkdir -p $(BUILD_DIR)/initramfs/usr/share/zoneinfo/Europe $(BUILD_DIR)/initramfs/usr/share/zoneinfo/Etc
	@if [ -f /usr/share/zoneinfo/Europe/Istanbul ]; then \
		cp /usr/share/zoneinfo/Europe/Istanbul $(BUILD_DIR)/initramfs/usr/share/zoneinfo/Europe/Istanbul; \
		cp -L /usr/share/zoneinfo/UTC          $(BUILD_DIR)/initramfs/usr/share/zoneinfo/Etc/UTC 2>/dev/null || true; \
		cp /usr/share/zoneinfo/Europe/Istanbul $(BUILD_DIR)/initramfs/etc/localtime; \
		printf 'Europe/Istanbul\n' > $(BUILD_DIR)/initramfs/etc/timezone; \
	fi
	@cd $(BUILD_DIR)/initramfs && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../initramfs.cpio 2>/dev/null
	@echo "[OK] initramfs.cpio created"

# Header dependencies of userspace programs (asess_test.h, rx_hmac.h, uapi headers):
# each compile writes build/udeps/<name>.d, so a changed header rebuilds the tests
# that include it instead of leaving a stale binary.
UDEP = $(BUILD_DIR)/udeps
UDEPFLAGS = -MMD -MP -MF $(UDEP)/$(notdir $@).d
-include $(wildcard $(UDEP)/*.d)

# One rule for every userspace program. -lpthread is a no-op on musl (pthread
# lives in libc), so it is safe for the non-threaded ones too.
userspace/%: userspace/%.c
	@mkdir -p $(UDEP)
	$(MUSL_CC) $(UDEPFLAGS) -static -no-pie -O2 -o $@ $< -lpthread

# ranix-sess names refused system calls: { number, "name" } made from this
# arch's SYS_ARCH_* list, so the table is the kernel's own, per arch.
$(BUILD_DIR)/sysnames.h: arch/$(ARCH)/include/asm/context.h
	@mkdir -p $(BUILD_DIR)
	sed -n 's/^#define SYS_ARCH_\([A-Z0-9_]*\)[ \t]*\([0-9][0-9]*\).*/{ \2, "\1" },/p' $< | tr 'A-Z' 'a-z' > $@

userspace/ranix-sess: userspace/ranix-sess.c $(BUILD_DIR)/sysnames.h
	@mkdir -p $(UDEP)
	$(MUSL_CC) $(UDEPFLAGS) -static -no-pie -O2 -I$(BUILD_DIR) -o $@ $< -lpthread

# dynamically linked (PT_INTERP → /lib/ld-musl-*.so.1); exercises the in-kernel
# dynamic-linker loading path. Explicit rule overrides the static one above.
userspace/test_dynamic: userspace/test_dynamic.c
	@mkdir -p $(UDEP)
	$(MUSL_CC) $(UDEPFLAGS) -O2 -o $@ $<
# test_wximage, dynamically linked: the loader's segments and the program's under it
userspace/test_wximagedyn: userspace/test_wximage.c
	@mkdir -p $(UDEP)
	$(MUSL_CC) -O2 -o $@ $<
userspace/test_asess_dynprobe: userspace/test_asess_dynprobe.c
	@mkdir -p $(UDEP)
	$(MUSL_CC) $(UDEPFLAGS) -O2 -o $@ $<

# extra shared library + a load-time and a runtime (dlopen) consumer
userspace/libfoo.so: userspace/libfoo.c
	@mkdir -p $(UDEP)
	$(MUSL_CC) $(UDEPFLAGS) -shared -fPIC -O2 -Wl,-soname,libfoo.so -o $@ $<
userspace/test_sharedlib: userspace/test_sharedlib.c userspace/libfoo.so
	@mkdir -p $(UDEP)
	$(MUSL_CC) $(UDEPFLAGS) -O2 -o $@ $< -Luserspace -lfoo
userspace/test_dlopen: userspace/test_dlopen.c
	@mkdir -p $(UDEP)
	$(MUSL_CC) $(UDEPFLAGS) -O2 -o $@ $<

# mbedTLS static libs (downloaded + cross-built once per arch, cached)
$(MBEDTLS_A):
	@mkdir -p $(CACHE_DIR)
	@if [ ! -f "$(MBEDTLS_TAR)" ]; then \
		echo "Downloading mbedTLS $(MBEDTLS_VER)..."; \
		wget -q "$(MBEDTLS_URL)" -O "$(MBEDTLS_TAR)" || \
		  { rm -f "$(MBEDTLS_TAR)"; echo "ERROR: mbedTLS download failed"; exit 1; }; \
	fi
	@rm -rf $(MBEDTLS_DIR)
	@tar xjf "$(MBEDTLS_TAR)" -C $(CACHE_DIR)
	@mv $(CACHE_DIR)/mbedtls-$(MBEDTLS_VER) $(MBEDTLS_DIR)
	@$(MAKE) -C $(MBEDTLS_DIR) lib CC=$(MUSL_CC) AR=$(MUSL_AR) >/dev/null 2>&1
	@echo "[OK] mbedTLS built ($(ARCH))"

# curl — real command-line HTTP/HTTPS client, cross-built against musl + mbedTLS.
curl: $(CURL_BIN)
$(CURL_BIN): $(MBEDTLS_A)
	@mkdir -p $(CACHE_DIR)
	@if [ ! -f "$(CACHE_DIR)/curl-$(CURL_VER).tar.gz" ]; then \
		echo "Downloading curl $(CURL_VER) source..."; \
		wget -q "$(CURL_SRC_URL)" -O "$(CACHE_DIR)/curl-$(CURL_VER).tar.gz" || \
		    { rm -f "$(CACHE_DIR)/curl-$(CURL_VER).tar.gz"; echo "ERROR: curl download failed"; exit 1; }; \
	fi
	@echo "Building curl for $(ARCH)..."
	@rm -rf "$(CACHE_DIR)/curl-$(ARCH)"
	@mkdir -p "$(CACHE_DIR)/curl-$(ARCH)"
	@tar xzf "$(CACHE_DIR)/curl-$(CURL_VER).tar.gz" -C "$(CACHE_DIR)/curl-$(ARCH)" --strip-components=1
	@cd "$(CACHE_DIR)/curl-$(ARCH)" && \
	    CC="$(MUSL_CC)" \
	    CPPFLAGS="-I$(CURDIR)/$(MBEDTLS_DIR)/include" \
	    LDFLAGS="-L$(CURDIR)/$(MBEDTLS_DIR)/library" \
	    LIBS="-lmbedtls -lmbedx509 -lmbedcrypto" \
	    ./configure --host=$(ARCH)-linux-musl --build=$(CONFIGURE_BUILD) \
	                --with-mbedtls \
	                --disable-shared --enable-static \
	                --without-libpsl --without-zlib --without-nghttp2 --disable-ldap \
	                --without-brotli --without-zstd --without-libidn2 \
	                --disable-docs --disable-manual \
	                > /dev/null 2>&1 && \
	    $(MAKE) -j$$(nproc) > /dev/null 2>&1
	@llvm-strip "$@" 2>/dev/null || strip "$@" 2>/dev/null || true
	@echo "[OK] curl $(CURL_VER) for $(ARCH) ready ($$(du -h $@ | cut -f1))"

# strace — static, against musl. mpers off: one personality is all an image
# runs (the 32-bit compat decoders need a 32-bit toolchain).
strace: $(STRACE_BIN)
$(STRACE_BIN):
	@mkdir -p $(CACHE_DIR)
	@if [ ! -f "$(CACHE_DIR)/strace-$(STRACE_VER).tar.xz" ]; then \
		echo "Downloading strace $(STRACE_VER) source..."; \
		wget -q "$(STRACE_SRC_URL)" -O "$(CACHE_DIR)/strace-$(STRACE_VER).tar.xz.part" || \
		    { rm -f "$(CACHE_DIR)/strace-$(STRACE_VER).tar.xz.part"; echo "ERROR: strace download failed"; exit 1; }; \
		echo "$(STRACE_SHA256)  $(CACHE_DIR)/strace-$(STRACE_VER).tar.xz.part" | sha256sum -c >/dev/null || \
		    { rm -f "$(CACHE_DIR)/strace-$(STRACE_VER).tar.xz.part"; echo "ERROR: strace tarball hash mismatch"; exit 1; }; \
		mv "$(CACHE_DIR)/strace-$(STRACE_VER).tar.xz.part" "$(CACHE_DIR)/strace-$(STRACE_VER).tar.xz"; \
	fi
	@echo "Building strace for $(ARCH)..."
	@rm -rf "$(CACHE_DIR)/strace-$(ARCH)"
	@mkdir -p "$(CACHE_DIR)/strace-$(ARCH)"
	@tar xJf "$(CACHE_DIR)/strace-$(STRACE_VER).tar.xz" -C "$(CACHE_DIR)/strace-$(ARCH)" --strip-components=1
	@cd "$(CACHE_DIR)/strace-$(ARCH)" && \
	    CC="$(MUSL_CC)" LDFLAGS="-static" \
	    ./configure --host=$(ARCH)-linux-musl --build=$(CONFIGURE_BUILD) \
	                --enable-mpers=no --disable-gcc-Werror --without-libunwind --without-libdw \
	                > /dev/null 2>&1 && \
	    $(MAKE) -j$$(nproc) -C src > /dev/null 2>&1
	@llvm-strip "$@" 2>/dev/null || strip "$@" 2>/dev/null || true
	@echo "[OK] strace $(STRACE_VER) for $(ARCH) ready ($$(du -h $@ | cut -f1))"

# CPython — a real Python 3 interpreter. The cross-build needs a host
# interpreter of the same version (major.minor) to freeze modules. The one
# built here may not run where the tree is now (built on Debian, the cache
# copied to a Fjord whose loader is not glibc's): then the host's own python3
# of that version does, and failing both the host build is made again. Before
# this an mtime refresh (pod esitle) sent the cross-build to a host python that
# could not start, and the suite stopped at "incompatible version".
PY_MM := $(word 1,$(subst ., ,$(PY_VER))).$(word 2,$(subst ., ,$(PY_VER)))
BUILD_PYTHON := $(shell if "$(PYTHON_HOST)" -c 'import sys' >/dev/null 2>&1; then echo "$(CURDIR)/$(PYTHON_HOST)"; \
	elif python3 -c 'import sys; sys.exit("%d.%d" % sys.version_info[:2] != "$(PY_MM)")' >/dev/null 2>&1; then command -v python3; fi)
ifeq ($(BUILD_PYTHON),)
.PHONY: $(PYTHON_HOST)   # there but unable to run here: build it again
endif

$(PYTHON_HOST):
	@mkdir -p $(CACHE_DIR)
	@if [ ! -f "$(CACHE_DIR)/Python-$(PY_VER).tgz" ]; then \
		echo "Downloading CPython $(PY_VER) source..."; \
		wget -q "$(PY_SRC_URL)" -O "$(CACHE_DIR)/Python-$(PY_VER).tgz" || \
		    { rm -f "$(CACHE_DIR)/Python-$(PY_VER).tgz"; echo "ERROR: python download failed"; exit 1; }; \
	fi
	@echo "Building host CPython $(PY_VER)..."
	@rm -rf "$(CACHE_DIR)/python-host"
	@mkdir -p "$(CACHE_DIR)/python-host"
	@tar xzf "$(CACHE_DIR)/Python-$(PY_VER).tgz" -C "$(CACHE_DIR)/python-host" --strip-components=1
	@cd "$(CACHE_DIR)/python-host" && ./configure >/dev/null 2>&1 && $(MAKE) -j$$(nproc) >/dev/null 2>&1
	@test -x "$@" && echo "[OK] host CPython ready"

# Cross-build: musl, static C extensions (no shared loader search), every
# optional module needing an external lib (zlib/ssl/ctypes/curses/...) dropped.
python: $(PYTHON_BIN)
$(PYTHON_BIN): $(if $(BUILD_PYTHON),,$(PYTHON_HOST)) scripts/python-static-modules
	@echo "Building CPython $(PY_VER) for $(ARCH)..."
	@rm -rf "$(CACHE_DIR)/python-$(ARCH)"
	@mkdir -p "$(CACHE_DIR)/python-$(ARCH)"
	@tar xzf "$(CACHE_DIR)/Python-$(PY_VER).tgz" -C "$(CACHE_DIR)/python-$(ARCH)" --strip-components=1
	@# LC_ALL=C: in tr_TR [A-Z] skips I, and every module named with an I was dropped
	@{ echo '*static*'; LC_ALL=C sed 's/^@MODULE_[A-Z0-9_]*_TRUE@//' "$(CACHE_DIR)/python-$(ARCH)/Modules/Setup.stdlib.in" | \
	    grep -E "^($$(grep -v '^#' scripts/python-static-modules | paste -sd'|')) "; } > "$(CACHE_DIR)/python-$(ARCH)/Modules/Setup.local"
	@cd "$(CACHE_DIR)/python-$(ARCH)" && \
	    CC="$(MUSL_CC)" CONFIG_SITE=/dev/null \
	    PKG_CONFIG_LIBDIR=/nonexistent PKG_CONFIG_PATH= \
	    ./configure --host=$(ARCH)-linux-musl --build=$(CONFIGURE_BUILD) \
	                --with-build-python=$(or $(BUILD_PYTHON),$(CURDIR)/$(PYTHON_HOST)) \
	                --disable-test-modules --without-ensurepip \
	                --disable-shared --disable-ipv6 --prefix=/usr \
	                ac_cv_file__dev_ptmx=yes ac_cv_file__dev_ptc=no \
	                ac_cv_buggy_getaddrinfo=no ac_cv_header_zlib_h=no \
	                py_cv_module_zlib=n/a py_cv_module__ctypes=n/a \
	                py_cv_module__curses=n/a py_cv_module__curses_panel=n/a \
	                py_cv_module_readline=n/a py_cv_module__tkinter=n/a \
	                py_cv_module_nis=n/a py_cv_module_ossaudiodev=n/a \
	                py_cv_module_spwd=n/a py_cv_module__dbm=n/a \
	                py_cv_module__gdbm=n/a py_cv_module__lzma=n/a \
	                py_cv_module__bz2=n/a py_cv_module__ssl=n/a \
	                py_cv_module__hashlib=n/a py_cv_module__sqlite3=n/a \
	                py_cv_module__uuid=n/a \
	                ac_cv_header_libintl_h=no ac_cv_lib_intl_textdomain=no \
	                >/dev/null 2>&1
	@cd "$(CACHE_DIR)/python-$(ARCH)" && $(MAKE) python -j$$(nproc) >/dev/null 2>&1
	@# the host's own python3: it only packs .py files, and the bootstrap host
	@# build may lack binascii, which zipfile imports
	@python3 scripts/py_stdlib_zip.py \
	    "$(CURDIR)/$(CACHE_DIR)/python-$(ARCH)/Lib" "$(CURDIR)/$(PYTHON_ZIP)"
	@llvm-strip "$(PYTHON_BIN)" 2>/dev/null || strip "$(PYTHON_BIN)" 2>/dev/null || true
	@echo "[OK] CPython $(PY_VER) for $(ARCH) ready (bin $$(du -h $(PYTHON_BIN)|cut -f1), stdlib $$(du -h $(PYTHON_ZIP)|cut -f1))"

# mbedTLS ssl_server — a loopback HTTPS server for the offline curl test. Uses
# mbedTLS's built-in test cert/key, so no external PKI files are needed. Pinned
# to 127.0.0.1 so it doesn't bind IPv6-only (AI_PASSIVE picks :: first) and leave
# curl's IPv4 connect refused.
$(SSL_SERVER_BIN): $(MBEDTLS_A)
	@sed -i 's/mbedtls_net_bind(&listen_fd, NULL, "4433"/mbedtls_net_bind(\&listen_fd, "127.0.0.1", "4433"/' \
	    $(MBEDTLS_DIR)/programs/ssl/ssl_server.c
	$(MUSL_CC) -static -O2 -I$(MBEDTLS_DIR)/include -I$(MBEDTLS_DIR)/tests/include \
	    -I$(MBEDTLS_DIR)/library -o $@ \
	    $(MBEDTLS_DIR)/programs/ssl/ssl_server.c $(MBEDTLS_DIR)/tests/src/certs.c \
	    $(MBEDTLS_DIR)/library/libmbedtls.a \
	    $(MBEDTLS_DIR)/library/libmbedx509.a \
	    $(MBEDTLS_DIR)/library/libmbedcrypto.a
	@llvm-strip "$@" 2>/dev/null || strip "$@" 2>/dev/null || true

# HTTPS client diagnostic — statically links mbedTLS
userspace/test_tls: userspace/test_tls.c $(MBEDTLS_A)
	@mkdir -p $(UDEP)
	$(MUSL_CC) $(UDEPFLAGS) -static -O2 -I$(MBEDTLS_DIR)/include -o $@ $< \
	    $(MBEDTLS_DIR)/library/libmbedtls.a \
	    $(MBEDTLS_DIR)/library/libmbedx509.a \
	    $(MBEDTLS_DIR)/library/libmbedcrypto.a

# Two-pass link for in-kernel panic symbolization: stage1 fixes .text addresses,
# gen_ksyms emits the symbol table + build identity into .rodata (after .text,
# so addresses stay valid), and the final link folds it in.
# Both links follow the linker script: a changed layout with the old image
# left in place booted to nothing, as an incremental build once did (KUYRUK 12-06).
$(BUILD_DIR)/ranix.stage1.elf: $(OBJS) $(LINKER)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(LINKER) $(LINK_OBJS) -o $@

$(BUILD_DIR)/ksyms.o: $(BUILD_DIR)/ranix.stage1.elf scripts/gen_ksyms.sh
	KALLSYMS=$(CONFIG_KALLSYMS) MODULE_LOAD=$(MODULE_LOAD_HERE) sh scripts/gen_ksyms.sh $< $(ARCH) > $(BUILD_DIR)/ksyms_gen.c.tmp && mv $(BUILD_DIR)/ksyms_gen.c.tmp $(BUILD_DIR)/ksyms_gen.c
	$(CC) $(CFLAGS) -c $(BUILD_DIR)/ksyms_gen.c -o $@

$(TARGET): $(OBJS) $(BUILD_DIR)/ksyms.o $(LINKER)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(LINKER) $(LINK_OBJS) $(BUILD_DIR)/ksyms.o -o $@
	@if [ "$(ARCH)" = "aarch64" ] && [ "$(BOARD)" != "raspi4" ]; then \
		llvm-objcopy -O binary $@ $(BUILD_DIR)/ranix.bin; \
	fi
	@if [ "$(ARCH)" = "x86_64" ]; then echo "[OK] Ranix built → arch=$(ARCH)"; else echo "[OK] Ranix built → arch=$(ARCH) board=$(BOARD)"; fi

$(BUILD_DIR)/%.o: %.c $(AUTOCONF_H)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: %.S $(AUTOCONF_H)
	@mkdir -p $(dir $@)
	$(AS) $(CFLAGS) -c $< -o $@

# ── building and installing like a Linux kernel (docs/BUILDING.md) ─────────
# `make kernel` is the kernel image alone: no initramfs, no downloads. `make
# install` and `make headers_install` copy what is built and run nothing else.
# the release the kernel reports (scripts/gen_ksyms.sh holds it)
KERNELRELEASE := $(shell sed -n 's/.*ranix_version\[\][^0-9]*\([0-9][0-9.]*\).*/\1/p' scripts/gen_ksyms.sh)
INSTALL_PATH     ?= /boot
INSTALL_HDR_PATH ?= ./usr
.PHONY: kernel kernelrelease install headers_install help

kernel: $(TARGET)

kernelrelease:
	@echo $(KERNELRELEASE)

# /boot/ranix-VERSION and, when an nm can read the image, its symbol table as
# /boot/System.map-ranix-VERSION (the format of Linux's System.map).
install:
	@test -n "$(KERNELRELEASE)" || { echo "make install: no release found in scripts/gen_ksyms.sh" >&2; exit 1; }
	@test -f $(TARGET) || { echo "make install: $(TARGET) is not built; run 'make ARCH=... kernel' first" >&2; exit 1; }
	install -d $(DESTDIR)$(INSTALL_PATH)
	install -m 0644 $(TARGET) $(DESTDIR)$(INSTALL_PATH)/ranix-$(KERNELRELEASE)
	@map=$(DESTDIR)$(INSTALL_PATH)/System.map-ranix-$(KERNELRELEASE); \
	nm=$$(command -v llvm-nm || command -v nm); \
	if [ -n "$$nm" ] && $$nm -n $(TARGET) > $$map.tmp 2>/dev/null; then \
		chmod 0644 $$map.tmp && mv $$map.tmp $$map && echo "  INSTALL $$map"; \
	else rm -f $$map.tmp; echo "  SKIP    System.map (no nm that reads this image)"; fi
	@echo "  INSTALL $(DESTDIR)$(INSTALL_PATH)/ranix-$(KERNELRELEASE)"

# The Linux modules whose work Ranix does built in, as modules.builtin under
# the release uname -r reports, the way Linux's modules_install leaves it: kmod
# then calls them built in (docs/DISTRO.md). The list is /sys/module's.
UTS_RELEASE := $(shell sed -n 's/^\#define RANIX_LINUX_RELEASE "\(.*\)"/\1/p' kernel/ksyms.c)
modules_install:
	@test -n "$(UTS_RELEASE)" || { echo "modules_install: no release found in kernel/ksyms.c" >&2; exit 1; }
	install -d $(DESTDIR)/lib/modules/$(UTS_RELEASE)
	sh tools/modules-builtin.sh $(ARCH) $(DOTCONFIG) > $(DESTDIR)/lib/modules/$(UTS_RELEASE)/modules.builtin
	touch $(DESTDIR)/lib/modules/$(UTS_RELEASE)/modules.order
	@if command -v depmod >/dev/null 2>&1; then depmod -b $(or $(DESTDIR),/) $(UTS_RELEASE); \
	else echo "  SKIP    depmod (not found): run depmod $(UTS_RELEASE) on the target"; fi

# ranix-kernel_VERSION-1_amd64.deb: the kernel, its GRUB entry, ranix-try and
# ranix-keep for an installed Debian or Ubuntu (docs/PACKAGE.md)
.PHONY: deb
deb:
	@test "$(ARCH)" = x86_64 || { echo "make deb: x86_64 only (make ARCH=x86_64 deb)" >&2; exit 1; }
	sh scripts/deb/mkdeb.sh $(BUILD_DIR) $(KERNELRELEASE)

# Everything a module is built with, without this tree (docs/MODULES.md)
MODULE_KIT = $(BUILD_DIR)/module-kit
.PHONY: module-kit module_kit_install
module-kit: $(TARGET)
	CC='$(CC)' CFLAGS='$(CFLAGS)' sh scripts/module-kit.sh $(ARCH) $(BUILD_DIR) $(MODULE_KIT)
module_kit_install: module-kit
	install -d $(DESTDIR)/usr/src
	rm -rf $(DESTDIR)/usr/src/ranix-$(KERNELRELEASE)
	cp -r $(MODULE_KIT) $(DESTDIR)/usr/src/ranix-$(KERNELRELEASE)
	if [ -f $(MODULE_KIT)/ranix-nvidia ]; then install -D -m 755 $(MODULE_KIT)/ranix-nvidia $(DESTDIR)/usr/sbin/ranix-nvidia; fi
	@echo "  INSTALL $(DESTDIR)/usr/src/ranix-$(KERNELRELEASE)"

# Ranix's own user ABI headers as <ranix/*.h>. A libc is built against the
# Linux 6.6 UAPI headers, which Ranix keeps (docs/BUILDING.md).
headers_install:
	sh scripts/headers_install.sh include/uapi $(INSTALL_HDR_PATH)/include/ranix

help:
	@echo 'Ranix build targets (set ARCH=x86_64|aarch64|mips32; default ARCH=$(ARCH)):'
	@echo '  kernel           - the kernel image, $(TARGET) (offline: clang, ld.lld)'
	@echo '  initramfs        - $(BUILD_DIR)/initramfs.cpio, the test userland (downloads on first run)'
	@echo '  all              - initramfs + kernel'
	@echo '  install          - copy the kernel to $$(DESTDIR)$$(INSTALL_PATH)/ranix-$(KERNELRELEASE)'
	@echo '                     and its System.map (INSTALL_PATH=$(INSTALL_PATH))'
	@echo '  modules_install  - modules.builtin (the built-in Linux module names) to'
	@echo '                     $$(DESTDIR)/lib/modules/$(UTS_RELEASE), then depmod'
	@echo '  module-kit       - what a kernel module is built with, to $(MODULE_KIT)'
	@echo '                     (module_kit_install: to $$(DESTDIR)/usr/src/ranix-$(KERNELRELEASE))'
	@echo '  deb              - the kernel as a package for Debian and Ubuntu (docs/PACKAGE.md)'
	@echo '  headers_install  - Ranix UAPI headers to $$(INSTALL_HDR_PATH)/include/ranix'
	@echo '                     (INSTALL_HDR_PATH=$(INSTALL_HDR_PATH))'
	@echo '  kernelrelease    - print the release ($(KERNELRELEASE))'
	@echo '  defconfig        - .config <- defconfig (full build)'
	@echo '  tinyconfig       - .config <- tinyconfig (minimal core)'
	@echo '  iso              - ranix.iso, GRUB + kernel + initramfs (x86_64)'
	@echo '  qemu, qemu-iso   - boot in QEMU on this terminal'
	@echo '  test             - build the ISO and run the test suite in QEMU'
	@echo '  clean            - remove build outputs'
	@echo 'See docs/BUILDING.md and docs/DISTRO.md.'

clean:
	rm -rf $(BUILD_DIR) include/generated ranix.iso ranix-disk.img $(USER_CORE_BINS) $(USER_TEST_BINS) userspace/sh userspace/*_elf.h userspace/libfoo.so

qemu: $(TARGET) initramfs
	$(QEMU_CMD) $(QEMU_NET) -m 512M -nographic -kernel $(QEMU_KERNEL) -initrd $(BUILD_DIR)/initramfs.cpio

# Disks are read-only until named in ranix.disk.rw. The test VMs write to throwaway
# images, so those boots allow all; a shipped image leaves it empty.
# A DEMO ISO is someone's first look: only warnings on the console, so the
# kernel's info lines (link up, DHCP, SLAAC) do not land on the shell prompt;
# no splash, so the shell is on screen in a QEMU window as well as on serial.
ISO_CMDLINE ?= $(if $(DEMO),quiet ranix.splash=0,)
qemu-disk: ISO_CMDLINE = ranix.disk.rw=all ranix.hugepages1g=1
# ranix.test_hooks: test kernels only, lets a test make a race certain (PR_RANIX_TEST_HOOK)
test: ISO_CMDLINE = ranix.disk.rw=all ranix.hugepages1g=1 ranix.test_hooks

iso: initramfs $(TARGET)
	@mkdir -p iso/boot/grub
	@cp $(TARGET) iso/boot/ranix.elf
	@cp $(BUILD_DIR)/initramfs.cpio iso/boot/initramfs.cpio
	@sed 's|@CMDLINE@|$(ISO_CMDLINE)|' scripts/iso-grub.cfg.in > iso/boot/grub/grub.cfg
	grub-mkrescue -o ranix.iso iso/ 2>/dev/null
	@echo "[OK] ranix.iso ready"

qemu-iso: iso
	$(QEMU_CMD) -m 512M -nographic -cdrom ranix.iso

# Create a 32 MB ext2 test disk image with some files
disk-image: ranix-disk.img

ranix-disk.img:
	dd if=/dev/zero of=$@ bs=1M count=32 2>/dev/null
	mkfs.ext2 -b 1024 -L ranix-disk $@ 2>/dev/null
	@echo "[OK] ranix-disk.img ready"

# GPT-partitioned disk with an ext4 partition holding /hello.txt — used by the
# test suite to exercise GPT parsing + ext4 read and write end to end (x86_64
# only, where virtio-blk is available). mkfs.ext4's default features
# (metadata_csum, extents, flex_bg, ...) as a user's disk has them; the recipe
# file is a prerequisite so a change here rebuilds the image.
$(BUILD_DIR)/gpt-test.img: Makefile
	@mkdir -p $(BUILD_DIR)/diskseed
	@printf 'ranix-gpt-ok' > $(BUILD_DIR)/diskseed/hello.txt
	@yes ranixreadaheaddata | head -c 262144 > $(BUILD_DIR)/diskseed/seq.dat
	dd if=/dev/zero of=$(BUILD_DIR)/part.img bs=1M count=32 2>/dev/null
	mkfs.ext4 -F -q -b 1024 \
	    -d $(BUILD_DIR)/diskseed $(BUILD_DIR)/part.img >/dev/null 2>&1
	dd if=/dev/zero of=$@ bs=1M count=40 2>/dev/null
	sgdisk -n 1:2048:+32M -t 1:8300 $@ >/dev/null 2>&1
	dd if=$(BUILD_DIR)/part.img of=$@ bs=512 seek=2048 conv=notrunc 2>/dev/null
	@echo "[OK] gpt-test.img"

# Small raw image on a USB mass-storage device (xHCI), x86_64 only. A marker at
# a known sector is read back over the BOT/SCSI READ(10) path via dd /dev/usb0
# to prove enumeration + block I/O. Deliberately not a filesystem so the kernel
# auto-mounter (which owns /mnt for the disk gpt-ext4 test) ignores it.
$(BUILD_DIR)/usb-test.img:
	dd if=/dev/zero of=$@ bs=1M count=8 2>/dev/null
	printf 'RANIX-USB-DISK-OK' | dd of=$@ bs=512 seek=2 conv=notrunc 2>/dev/null
	@echo "[OK] usb-test.img"

# NVMe namespace image (x86_64 only), a second ext2 filesystem proving the ext2
# driver is multi-instance: the AHCI gpt-ext4 disk stays auto-mounted at /mnt
# while the suite mounts this one at /mnt2 (mount -t ext2 /dev/nvme0n1 /mnt2) and
# read/writes both independently. The ext2 fs occupies the first 4 MB; raw block
# markers for the NVM READ/WRITE round-trip test live past the fs at high sectors.
# More ext2s further in, reached with mount offset=: 4 KiB blocks at 8 MB,
# 2 KiB at 10 MB, 1 KiB at 11 MB.
$(BUILD_DIR)/nvme-test.img: Makefile
	@rm -rf $(BUILD_DIR)/nvmeseed
	@mkdir -p $(BUILD_DIR)/nvmeseed
	@printf 'ranix-nvme-ext2-ok' > $(BUILD_DIR)/nvmeseed/marker.txt
	dd if=/dev/zero of=$(BUILD_DIR)/nvme-fs.img bs=1M count=4 2>/dev/null
	@# -N 6144: c-ext2hard-4k's big_dir makes 5000 files; mke2fs' default for 4 MiB
	@# at 4k blocks is 1024 inodes, so it ran out of inodes (ENOSPC), not blocks.
	mkfs.ext2 -F -q -b 4096 -N 6144 -d $(BUILD_DIR)/nvmeseed $(BUILD_DIR)/nvme-fs.img >/dev/null 2>&1
	dd if=/dev/zero of=$@ bs=1M count=12 2>/dev/null
	dd if=$(BUILD_DIR)/nvme-fs.img of=$@ bs=512 conv=notrunc 2>/dev/null
	@printf 'ranix-offset-ok' > $(BUILD_DIR)/nvmeseed/marker.txt
	dd if=/dev/zero of=$(BUILD_DIR)/nvme-fs2.img bs=1M count=2 2>/dev/null
	mkfs.ext2 -F -q -b 4096 -d $(BUILD_DIR)/nvmeseed $(BUILD_DIR)/nvme-fs2.img >/dev/null 2>&1
	dd if=$(BUILD_DIR)/nvme-fs2.img of=$@ bs=1M seek=8 conv=notrunc 2>/dev/null
	@# blocks smaller than a page, for c-ext2-mmap-2k/-1k (mounted with offset=)
	dd if=/dev/zero of=$(BUILD_DIR)/nvme-fs3.img bs=1M count=1 2>/dev/null
	mkfs.ext2 -F -q -b 2048 $(BUILD_DIR)/nvme-fs3.img >/dev/null 2>&1
	dd if=$(BUILD_DIR)/nvme-fs3.img of=$@ bs=1M seek=10 conv=notrunc 2>/dev/null
	dd if=/dev/zero of=$(BUILD_DIR)/nvme-fs4.img bs=1M count=1 2>/dev/null
	mkfs.ext2 -F -q -b 1024 $(BUILD_DIR)/nvme-fs4.img >/dev/null 2>&1
	dd if=$(BUILD_DIR)/nvme-fs4.img of=$@ bs=1M seek=11 conv=notrunc 2>/dev/null
	printf 'RANIX-NVME-DISK-OK' | dd of=$@ bs=512 seek=12000 conv=notrunc 2>/dev/null
	@echo "[OK] nvme-test.img"

# A full disk rootfs (a copy of the initramfs tree) for the switch_root /
# disk-root path: init pivots into this and runs it as the real /. The marker
# script replaces the suite's test.sh. tests/diskroot.sh boots twice against it.
$(BUILD_DIR)/diskroot.img: $(BUILD_DIR)/initramfs.cpio tests/diskroot_init.sh
	@rm -rf $(BUILD_DIR)/diskroot-seed
	@cp -a $(BUILD_DIR)/initramfs $(BUILD_DIR)/diskroot-seed
	@mkdir -p $(BUILD_DIR)/diskroot-seed/oldroot $(BUILD_DIR)/diskroot-seed/dev \
	          $(BUILD_DIR)/diskroot-seed/proc $(BUILD_DIR)/diskroot-seed/sys \
	          $(BUILD_DIR)/diskroot-seed/var $(BUILD_DIR)/diskroot-seed/root
	@cp tests/diskroot_init.sh $(BUILD_DIR)/diskroot-seed/test.sh
	@printf 'RANIX_DISK_ROOT\n' > $(BUILD_DIR)/diskroot-seed/etc/diskroot-id
	@rm -f $@
	dd if=/dev/zero of=$@ bs=1M count=64 2>/dev/null
	mkfs.ext2 -F -q -b 1024 -d $(BUILD_DIR)/diskroot-seed $@ >/dev/null 2>&1
	@echo "[OK] diskroot.img"

# Boot with virtio-blk disk attached (x86_64 only)
qemu-disk: iso disk-image
	$(QEMU_CMD) -nographic -cdrom ranix.iso \
	  -drive file=ranix-disk.img,format=raw,if=virtio

image: all
	llvm-objcopy -O binary $(TARGET) kernel8.img
	@echo "[OK] kernel8.img ready"

# Minimal bash-only Ranix for Raspberry Pi 4 — no tests, just a shell.
# Output: pi4-dist/ {kernel8.img, initramfs.cpio, config.txt}. Copy onto an SD
# alongside the Pi firmware (start4.elf, fixup4.dat, bcm2711-rpi-4-b.dtb).
.PHONY: pi-demo
pi-demo:
	$(MAKE) clean
	$(MAKE) ARCH=aarch64 BOARD=raspi4 DEMO=1 image
	@rm -f $(BUILD_DIR)/initramfs.cpio
	$(MAKE) ARCH=aarch64 BOARD=raspi4 DEMO=1 initramfs
	@mkdir -p pi4-dist
	@cp kernel8.img $(BUILD_DIR)/initramfs.cpio pi4-dist/
	@printf 'arm_64bit=1\nkernel=kernel8.img\ninitramfs initramfs.cpio followkernel\nenable_uart=1\n' > pi4-dist/config.txt
	@echo "[OK] Ranix Pi demo → pi4-dist/ (kernel8.img + initramfs.cpio + config.txt)"

TEST_TIMEOUT ?= 180
# The test VM's second display: KMS takes the virtio-gpu (c-virtio-gpu). Empty
# (make test TEST_GPU=) leaves KMS on the firmware framebuffer, as on hardware.
TEST_GPU ?= -device virtio-gpu-pci,xres=1280,yres=720
TEST_LOG = $(BUILD_DIR)/serial-test.log

ifeq ($(ARCH),x86_64)
# -m 3G so the 1 GB hugepage pool reserves a block, letting c-hugepage1g
# exercise 1 GB map/write/read/unmap (fork COW needs 2 blocks → -m 6G one-off).
# hostpowertest first: the Casper EC/battery model runs where QEMU has no such EC
test: hostpowertest hostnvtest hostwifitest cmdlinedoc iso $(BUILD_DIR)/gpt-test.img $(BUILD_DIR)/usb-test.img $(BUILD_DIR)/nvme-test.img
	@rm -f $(TEST_LOG) $(BUILD_DIR)/userial
	@mkfifo $(BUILD_DIR)/userial
	timeout $(TEST_TIMEOUT) $(QEMU_CMD) $(QEMU_NET) -smp 4 -m 3G -display none \
	    -serial file:$(TEST_LOG) -boot d -cdrom ranix.iso \
	    -drive id=d0,file=$(BUILD_DIR)/gpt-test.img,format=raw,if=none \
	    -device ich9-ahci,id=ahci -device ide-hd,drive=d0,bus=ahci.0 \
	    -drive id=u0,file=$(BUILD_DIR)/usb-test.img,format=raw,if=none \
	    -device qemu-xhci,id=xhci,streams=off \
	    -device usb-storage,bus=xhci.0,drive=u0 \
	    -chardev pipe,id=ser0,path=$(BUILD_DIR)/userial \
	    -device usb-serial,bus=xhci.0,chardev=ser0 \
	    -netdev user,id=un0,net=172.22.11.0/24,host=172.22.11.2,dhcpstart=172.22.11.15,guestfwd=tcp:172.22.11.100:7-cmd:cat \
	    -device usb-net,bus=xhci.0,netdev=un0,mac=52:54:00:12:34:77 \
	    -device qemu-xhci,id=xhci2 -device usb-kbd,bus=xhci2.0 \
	    -drive file=$(BUILD_DIR)/nvme-test.img,if=none,id=nvm0,format=raw \
	    -device nvme,drive=nvm0,serial=ranix0 \
	    $(TEST_GPU) \
	    -audiodev none,id=a0 -device intel-hda,id=hda0 -device intel-hda,id=hda1 -device hda-output,bus=hda1.0,audiodev=a0 || true
else
test: initramfs $(TARGET)
	@rm -f $(TEST_LOG)
	timeout $(TEST_TIMEOUT) $(QEMU_CMD) $(QEMU_NET) -smp 4 -m 512M -display none \
	    -serial file:$(TEST_LOG) \
	    -kernel $(QEMU_KERNEL) -initrd $(BUILD_DIR)/initramfs.cpio || true
endif
	@echo "--- test output ---"
	@grep -E "^(PASS|FAIL):" $(TEST_LOG) || true
	@echo "-------------------"
	@grep "Results:" $(TEST_LOG) || echo "Results: (not found)"
	@grep -q "ALL_PASS" $(TEST_LOG) && echo "[OK] All tests passed" || \
	    { echo "[FAIL] Some tests failed"; exit 1; }

# Two-boot persistence proofs (x86_64 only, ~4 boots, kept out of the single-boot
# `test`). persist = a disk ext2 write at /mnt survives a reboot; diskroot = init
# pivots into a full disk rootfs and / itself persists. Both must print PASS.
oomboottest:
	@bash tests/oomboot.sh

dfboottest:
	@bash tests/dfboot.sh

kcanaryboottest:
	@bash tests/kcanaryboot.sh

kdeepboottest:
	@bash tests/kdeepboot.sh

irqdeepboottest:
	@bash tests/irqdeepboot.sh

reclaimboottest:
	@bash tests/reclaimboot.sh

slowusbboottest:
	@bash tests/slowusbboot.sh

kmutexboottest:
	@bash tests/kmutexboot.sh

kspinholdboottest:
	@bash tests/kspinholdboot.sh

kspinstopboottest:
	@bash tests/kspinstopboot.sh

panicstopboottest:
	@bash tests/panicstopboot.sh

smallmemboottest:
	@bash tests/smallmemboot.sh

nmistrayboottest:
	@bash tests/nmistrayboot.sh

ideboottest:
	@bash tests/ideboot.sh

serialstallboottest:
	@bash tests/serialstallboot.sh

scriptinitboottest:
	@bash tests/scriptinitboot.sh

# Initramfs images as distributions make them, and damaged ones. Short KVM boots.
initramfsboottest:
	@bash tests/initramfsboot.sh

# root= without an initramfs /init: an ext4 disk mounted as / by UUID and by
# name, and an initramfs /init run first (rdinit). Several short KVM boots.
rootboottest:
	@bash tests/rootboot.sh

oldcpuboottest:
	@bash tests/oldcpuboot.sh

e1000boottest:
	@bash tests/e1000boot.sh
# Several disks and network cards of one kind in one machine, all in use at once
multidevboottest:
	@bash tests/multidevboot.sh

diskslowboottest:
	@bash tests/diskslowboot.sh

blockflushboottest:
	@bash tests/blockflushboot.sh
multidiskboottest:
	@bash tests/multidiskboot.sh
# The screen while booting and shutting down (quiet boot screen, Esc, errors,
# the first message on the classic console): four short QEMU boots.
bootscreentest: iso
	@python3 tests/bootscreen.py

# ACPI events in QEMU: the power button polled and through the SCI (two boots)
acpieventstest: iso
	@python3 tests/acpievents.py

# Suspend in QEMU (KVM): s2idle woken by the RTC, the power button and a key; S3
# on PIIX4 and q35 (include/kernel/sleep.h). Several short boots.
suspendtest: iso
	@python3 tests/suspend.py

# Host tests of the power code: Casper battery decode, power_supply text, EC model;
# suspend's pure half (_Sx_ packages, sleep length, clocks). CASPER_DSDT: a real table, if at hand.
CASPER_DSDT ?= tests/data/casper-dsdt.aml
# every kernel command-line option the code reads is in docs/man/ranix-cmdline.7
cmdlinedoc:
	@sh tests/cmdline_doc.sh
.PHONY: cmdlinedoc

# scripts/fetch-apk.py against a mirror of its own: no network
fetchapktest:
	@python3 -I tests/host_fetchapk.py
.PHONY: fetchapktest

# the AEAD, hash and key exchange of kernel/lib, built twice: with 128-bit integers and without
HOST_CRYPTO_SRCS = kernel/lib/chacha20.c kernel/lib/poly1305.c kernel/lib/chacha20poly1305.c kernel/lib/blake2s.c kernel/lib/curve25519.c

hostpowertest:
	@mkdir -p $(BUILD_DIR)/host
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_sleep.c kernel/lib/sleep_math.c -o $(BUILD_DIR)/host/sleep && $(BUILD_DIR)/host/sleep $(CASPER_DSDT)
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_power.c drivers/platform/casper_bat.c kernel/lib/ps_format.c -o $(BUILD_DIR)/host/power && $(BUILD_DIR)/host/power
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_idlist.c kernel/lib/idlist.c -o $(BUILD_DIR)/host/idlist && $(BUILD_DIR)/host/idlist
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_fwcheck.c kernel/lib/fwcheck.c -o $(BUILD_DIR)/host/fwcheck && $(BUILD_DIR)/host/fwcheck
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Itests/host_board -Iinclude tests/host_fdt.c kernel/fdt.c -o $(BUILD_DIR)/host/fdt && $(BUILD_DIR)/host/fdt
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Itests/host_board -Iinclude tests/host_pcisetup.c drivers/pci/setup.c -o $(BUILD_DIR)/host/pcisetup && $(BUILD_DIR)/host/pcisetup
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Itests/host_board -Iinclude tests/host_virtqueue.c drivers/virtio/queue.c kernel/lib/fwcheck.c -o $(BUILD_DIR)/host/virtqueue && $(BUILD_DIR)/host/virtqueue
	cc -std=gnu11 -Wall -Wextra -g -fsanitize=address,undefined -DHOST_TEST -I. -Iinclude tests/host_smbios.c -o $(BUILD_DIR)/host/smbios && $(BUILD_DIR)/host/smbios
	cc -std=gnu11 -Wall -Wextra -g -fsanitize=address,undefined -I. tests/host_ec_query.c -o $(BUILD_DIR)/host/ec_query && $(BUILD_DIR)/host/ec_query
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_vnet.c -o $(BUILD_DIR)/host/vnet && $(BUILD_DIR)/host/vnet
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_nvmeq.c -o $(BUILD_DIR)/host/nvmeq && $(BUILD_DIR)/host/nvmeq
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_thermal.c drivers/thermal/thermal_policy.c -o $(BUILD_DIR)/host/thermal && $(BUILD_DIR)/host/thermal
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_scanout.c drivers/video/scanout.c -o $(BUILD_DIR)/host/scanout && $(BUILD_DIR)/host/scanout
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_lockwait.c kernel/lib/lockwait.c -o $(BUILD_DIR)/host/lockwait && $(BUILD_DIR)/host/lockwait
	cc -std=gnu11 -Wall -Wextra -Wno-format -DHOST_TEST -I. -Iinclude tests/host_kfmt.c kernel/lib/kfmt.c kernel/lib/kout.c -o $(BUILD_DIR)/host/kfmt && $(BUILD_DIR)/host/kfmt
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_tcpmss.c -o $(BUILD_DIR)/host/tcpmss && $(BUILD_DIR)/host/tcpmss
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_avl.c kernel/lib/avl.c -o $(BUILD_DIR)/host/avl && $(BUILD_DIR)/host/avl
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_timeq.c kernel/lib/timeq.c kernel/lib/avl.c -o $(BUILD_DIR)/host/timeq && $(BUILD_DIR)/host/timeq
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_ktimer.c kernel/lib/timeq.c kernel/lib/avl.c -lpthread -o $(BUILD_DIR)/host/ktimer && $(BUILD_DIR)/host/ktimer
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_crc32c.c kernel/lib/crc32c.c $(if $(filter x86_64,$(shell uname -m)),-Iarch/x86_64/include arch/x86_64/crc32c.c) -o $(BUILD_DIR)/host/crc32c && $(BUILD_DIR)/host/crc32c
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_csum.c kernel/lib/csum.c -o $(BUILD_DIR)/host/csum && $(BUILD_DIR)/host/csum
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_crypto.c $(HOST_CRYPTO_SRCS) -o $(BUILD_DIR)/host/crypto && $(BUILD_DIR)/host/crypto
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -U__SIZEOF_INT128__ -I. -Iinclude tests/host_crypto.c $(HOST_CRYPTO_SRCS) -o $(BUILD_DIR)/host/crypto32 && $(BUILD_DIR)/host/crypto32
	TMPDIR=$(abspath $(BUILD_DIR))/host sh tests/crypto_ct.sh
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -Itests/host_mm -Iinclude tests/host_buddy.c kernel/mm/buddy.c -o $(BUILD_DIR)/host/buddy && $(BUILD_DIR)/host/buddy
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -Itests/host_vmap -Itests/host_mm -Iinclude tests/host_vmap.c kernel/mm/vmap.c kernel/lib/avl.c -o $(BUILD_DIR)/host/vmap && $(BUILD_DIR)/host/vmap
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_lz4.c kernel/lib/lz4.c -o $(BUILD_DIR)/host/lz4 && $(BUILD_DIR)/host/lz4
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_ext4csum.c kernel/fs/ext4_csum.c kernel/lib/crc32c.c -o $(BUILD_DIR)/host/ext4csum && TMPDIR=$(abspath $(BUILD_DIR))/host $(BUILD_DIR)/host/ext4csum
	TMPDIR=$(abspath $(BUILD_DIR))/host sh tests/ext4rw_host/run.sh
	TMPDIR=$(abspath $(BUILD_DIR))/host sh tests/ext4rw_host/attrs.sh
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_acl.c kernel/lib/acl.c -o $(BUILD_DIR)/host/acl && $(BUILD_DIR)/host/acl
	TMPDIR=$(abspath $(BUILD_DIR))/host sh tests/fatrw_host/run.sh
	TMPDIR=$(abspath $(BUILD_DIR))/host sh tests/exfatrw_host/run.sh
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_namedir.c kernel/lib/namedir.c -o $(BUILD_DIR)/host/namedir && $(BUILD_DIR)/host/namedir
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_memranges.c kernel/lib/memranges.c -o $(BUILD_DIR)/host/memranges && $(BUILD_DIR)/host/memranges
	cc -std=gnu11 -O2 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_rootspec.c kernel/lib/rootspec.c -o $(BUILD_DIR)/host/rootspec && PATH="$$PATH:/sbin:/usr/sbin" TMPDIR=$(abspath $(BUILD_DIR))/host $(BUILD_DIR)/host/rootspec
	TMPDIR=$(abspath $(BUILD_DIR))/host bash tests/parttab_host/run.sh
	TMPDIR=$(abspath $(BUILD_DIR))/host sh tests/sysnum_audit.sh
	sh tests/sigbit_audit.sh
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_kbd_model.c kernel/tty/kbd_model.c kernel/tty/keymaps.c drivers/input/ps2/set1.c -o $(BUILD_DIR)/host/kbd_model && $(BUILD_DIR)/host/kbd_model
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_synaptics.c drivers/input/ps2/synaptics.c -o $(BUILD_DIR)/host/synaptics && $(BUILD_DIR)/host/synaptics
	cc -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_hidkbd.c drivers/usb/hid_kbdmap.c -o $(BUILD_DIR)/host/hidkbd && $(BUILD_DIR)/host/hidkbd
	cc -std=gnu11 -Wall -Wextra -I. tests/host_ec_hotkey.c drivers/input/ec_hotkey.c -o $(BUILD_DIR)/host/ec_hotkey && $(BUILD_DIR)/host/ec_hotkey
	cc -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Wno-sign-compare -DTP_HOST -I. -Itests/host_input_dev tests/host_i2c_touchpad.c drivers/i2c/dwiic.c drivers/i2c/ihidev.c drivers/i2c/hid.c drivers/i2c/hidmt.c drivers/i2c/i2c_touchpad.c drivers/input/input_dev.c -o $(BUILD_DIR)/host/i2c_touchpad && $(BUILD_DIR)/host/i2c_touchpad
	cc -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Wno-sign-compare -DTP_HOST -I. -Itests/i2c_touchpad tests/host_lpss_touchpad.c drivers/i2c/dwiic.c drivers/i2c/ihidev.c drivers/i2c/hid.c drivers/i2c/hidmt.c drivers/i2c/i2c_touchpad.c kernel/pci.c -o $(BUILD_DIR)/host/lpss_touchpad && $(BUILD_DIR)/host/lpss_touchpad
	cc -std=gnu11 -Wall -Wextra -I. -Itests/host_input_dev tests/host_input_dev.c drivers/input/input_dev.c -o $(BUILD_DIR)/host/input_dev && $(BUILD_DIR)/host/input_dev
	TMPDIR=$(abspath $(BUILD_DIR))/host sh tests/casper_ec_host/run.sh
	TMPDIR=$(abspath $(BUILD_DIR))/host sh tests/fbcon_host/run.sh

# Host test of the initramfs readers: whole, in pieces and damaged, with the sanitizers.
hostunpacktest:
	@mkdir -p $(BUILD_DIR)/host
	@TMPDIR=$(abspath $(BUILD_DIR))/host bash tests/host_unpack.sh
	@TMPDIR=$(abspath $(BUILD_DIR))/host bash tests/host_firmware.sh

# Host test of the NVIDIA probe (drivers/gpu/nvidia): PCI/MMIO model of the Casper's
# GeForce 940MX and of an RTX 4050 Laptop; QEMU has no NVIDIA GPU.
hostnvtest:
	@mkdir -p $(BUILD_DIR)/host
	TMPDIR=$(abspath $(BUILD_DIR))/host sh tests/nv_host/run.sh

# Host test of the MT7922 Wi-Fi bring-up and firmware parser (drivers/net/mt7922*):
# a register model of the card; QEMU has no MT7922. MT7922_FW_DIR: the real
# linux-firmware files, if at hand (else synthetic images only).
hostwifitest:
	@mkdir -p $(BUILD_DIR)/host
	TMPDIR=$(abspath $(BUILD_DIR))/host sh tests/mt7922_host/run.sh
	cc -std=gnu11 -Wall -Wextra -DHOST_TEST -I. -Iinclude tests/host_rtl8168_fam.c drivers/net/rtl8168_fam.c -o $(BUILD_DIR)/host/rtl8168_fam && $(BUILD_DIR)/host/rtl8168_fam

# ranix.safe beside a disk it must leave alone (tests/safeboot.sh)
safeboottest:
	@bash tests/safeboot.sh

persisttest:
	@bash tests/persist.sh
	@bash tests/diskroot.sh
