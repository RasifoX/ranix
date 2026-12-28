# SPDX-License-Identifier: EUPL-1.2
# Windows, drawing, input and sound of Windows programs: the PE DLLs and the
# ELF modules (win_*.so) they call for X11, Wayland, fonts and sound.

GUIDLLS := gdi32 user32
COMDLLS := combase ole32 oleaut32 shell32
DLLS += $(GUIDLLS) $(COMDLLS)
$(eval $(call DLL,gdi32,kernel32 ntdll,0x7ff8c1000000))

# ELF side. initial-exec: gcc 12 miscompiles thread-local variables in ms_abi functions of shared objects otherwise
MODFLAGS := -D_GNU_SOURCE -O2 -g -Wall -Wextra -fPIC -shared -fvisibility=hidden -ftls-model=initial-exec -I$(HERE)include
MODS := font x11 sys snd pad
font_PKG := freetype2 fontconfig
snd_PKG := alsa
x11_PKG := x11 x11-xcb xcb-shm xext xi xrandr xfixes xcursor xkbcommon

define MODULE
$$(OUT)/unix/win_$(1).so: $$(wildcard $$(HERE)unix/win_$(1)*.c $$(HERE)unix/win_$(1)*.h) $$(HDRS)
	@mkdir -p $$(@D)
	gcc $$(MODFLAGS) $$(shell pkg-config --cflags $$($(1)_PKG)) -o $$@ $$(wildcard $$(HERE)unix/win_$(1)*.c) $$($(1)_LIBS) $$(shell pkg-config --libs $$($(1)_PKG)) -lpthread
endef
$(foreach m,$(MODS),$(eval $(call MODULE,$(m))))
all: $(MODS:%=$(OUT)/unix/win_%.so)

# test programs of this part: no C runtime, linked against the DLLs just built
GTESTS := $(patsubst $(HERE)tests/%.c,$(OUT)/tests/%.exe,$(wildcard $(HERE)tests/g_*.c))
$(OUT)/tests/g_%.exe: $(HERE)tests/g_%.c $(HERE)tests/gtest.h $(patsubst %,$(OUT)/debug/%.dll,$(GUIDLLS) kernel32 ntdll)
	@mkdir -p $(@D)
	$(W)gcc -O2 -g -Wall -Wextra -ffreestanding -fno-builtin -fno-strict-aliasing -municode -nostdlib -Wl,--entry=start,--subsystem,$(or $(g_$*_SUB),console) \
		-o $@ $< -L$(OUT)/lib $(g_$*_LIBS:%=-l%) $(GUIDLLS:%=-l%) -lkernel32 -lntdll -lgcc
$(OUT)/tests/g_sound.exe: $(OUT)/debug/winmm.dll $(OUT)/debug/mmdevapi.dll
$(OUT)/tests/g_glswap.exe: $(OUT)/debug/opengl32.dll
g_sound_LIBS := winmm
g_glswap_LIBS := opengl32 gdi32 user32
all: $(GTESTS)
$(eval $(call DLL,user32,gdi32 kernel32 ntdll,0x7ff8c2000000))

# COM: combase has the parts everybody uses, ole32 passes them on and adds clipboard, drag and drop
combase_LD := -luuid
$(eval $(call DLL,combase,kernel32 ntdll,0x7ff8c3000000))
ole32_LD := -luuid
$(eval $(call DLL,ole32,combase user32 gdi32 kernel32 ntdll,0x7ff8c4000000))
oleaut32_LD := -luuid
$(eval $(call DLL,oleaut32,combase msvcrt kernel32 ntdll,0x7ff8c5000000))

shell32_LD := -luuid
$(eval $(call DLL,shell32,ole32 combase user32 gdi32 kernel32 ntdll msvcrt,0x7ff8c6000000))

# sound: mmdevapi mixes, the others use it
SNDDLLS := mmdevapi winmm
DLLS += $(SNDDLLS)
mmdevapi_LD := -luuid
$(eval $(call DLL,mmdevapi,combase kernel32 ntdll msvcrt,0x7ff8c7000000))
$(eval $(call DLL,winmm,user32 kernel32 ntdll msvcrt,0x7ff8c8000000))

# DLLs of one file, gui/NAME.c: $(1) = DLL, $(2) = image base; NAME_LIBS = import libraries beside kernel32 and ntdll,
# NAME_FROM = another source than NAME.c, NAME_LD = more link flags
define GUIONE
DLLS += $(1)
$$(OUT)/debug/$(1).dll: $$(HERE)gui/$$(or $$($(1)_FROM),$(1)).c $$(wildcard $$(HERE)gui/$(1).def $$(HERE)gui/*.h) $$(HDRS) $$(patsubst %,$$(OUT)/debug/%.dll,$$($(1)_LIBS) kernel32 ntdll)
	@mkdir -p $$(@D) $$(OUT)/lib
	$$(W)gcc $$(CFLAGS) $$(LDFLAGS) -Wl,--entry=DllMain,--image-base=$(2),--out-implib=$$(OUT)/lib/lib$(1).a -o $$@ $$< $$(wildcard $$(HERE)gui/$(1).def) \
		-L$$(OUT)/lib $$(patsubst %,-l%,$$($(1)_LIBS) kernel32 ntdll) -lgcc $$($(1)_LD)
endef
imm32_LIBS := user32
dwmapi_LIBS := user32
shcore_LIBS := user32
uxtheme_LIBS := user32 gdi32
msimg32_LIBS := gdi32
$(eval $(call GUIONE,imm32,0x7ff8d0000000))
$(eval $(call GUIONE,setupapi,0x7ff8d0100000))
$(eval $(call GUIONE,cfgmgr32,0x7ff8d0200000))
$(eval $(call GUIONE,hid,0x7ff8d0300000))
$(eval $(call GUIONE,dwmapi,0x7ff8d0400000))
$(eval $(call GUIONE,shcore,0x7ff8d0500000))
$(eval $(call GUIONE,uxtheme,0x7ff8d0600000))
$(eval $(call GUIONE,avrt,0x7ff8d0700000))
$(eval $(call GUIONE,msimg32,0x7ff8d0800000))

# controls beyond those of user32
DLLS += comctl32
g_async_LIBS := ws2_32
$(OUT)/tests/g_async.exe: $(OUT)/debug/ws2_32.dll
g_comctl_LIBS := comctl32
$(OUT)/tests/g_comctl.exe: $(OUT)/debug/comctl32.dll
$(eval $(call DLL,comctl32,user32 gdi32 kernel32 ntdll msvcrt,0x7ff8d2000000))
TESTS += prop
$(OUT)/tests/t_prop.exe: $(HERE)tests/t_prop.c $(HERE)tests/check.h
	@mkdir -p $(@D)
	$(W)gcc -O1 -Wall -o $@ $< -L$(OUT)/lib -lcomctl32 -luser32
DLLS += comdlg32
g_comdlg_LIBS := comdlg32
$(OUT)/tests/g_comdlg.exe: $(OUT)/debug/comdlg32.dll
comdlg32_LD := -luuid
$(eval $(call DLL,comdlg32,comctl32 shell32 ole32 combase user32 gdi32 kernel32 ntdll msvcrt,0x7ff8d3000000))
