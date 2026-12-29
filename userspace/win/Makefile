# SPDX-License-Identifier: EUPL-1.2
# User side of native Windows programs: our DLLs (PE, mingw-w64 gcc) and the
# Linux stand-in for the kernel side (ELF).
#
#   make -C userspace/win -j16          everything, into build/win
#   make -C userspace/win -j16 check    and run the tests
#
# build/win/*.dll are stripped; build/win/debug has them with symbols.
# Every *.mk of this directory is read too: it appends to DLLS (or SMALL) and
# describes its DLLs with $(eval $(call DLL,...)). For a test it appends NAME to
# TESTS, says how $(OUT)/tests/t_NAME.exe is built and, if it does not just end
# with 0, how it is run (RUN_NAME).

HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
OUT ?= $(abspath $(HERE)../../build/win)
W := x86_64-w64-mingw32-
# `make x86`: the same sources once more as 32-bit DLLs, into build/win/x86 (needs gcc-mingw-w64-i686).
# Files for one width only: ONLY64 and ONLY32.
ifdef WIN32
W := i686-w64-mingw32-
endif
ONLY64 := ntdll/entry.S ntdll/unwind.c ntdll/fromunix.c ntdll/unixside.c kernel32/fiber.S crt/glue.S crt/eh64.c crt/jump.c combase/winrt.c
ONLY32 := ntdll/entry32.S ntdll/seh32.c ntdll/unixside32.c kernel32/fiber32.S kernel32/atomic32.S crt/glue32.S crt/eh32.c crt/names32.c
SKIP := $(addprefix $(HERE),$(if $(WIN32),$(ONLY64),$(ONLY32)))
PY := python3

DLLS := ntdll kernel32 ucrtbase msvcrt $(if $(WIN32),shlwapi advapi32 gdi32 user32 combase oleaut32 ole32 shell32 comctl32 comdlg32 version mpr uxtheme imm32 dwmapi msimg32 bcrypt bcryptprimitives userenv secur32 wtsapi32 ws2_32 winmm psapi dbghelp rpcrt4 crypt32 iphlpapi dnsapi normaliz wldap32 sensapi wintrust wininet winhttp shfolder rstrtmgr netapi32 shcore wsock32 dwrite d3d9 d3d12 authz)

# DLLs of one file, small/NAME.c. Their image bases follow the order of this
# list, 1 MB apart: add new ones at the end.
SMALL := $(if $(WIN32),,bcryptprimitives userenv shfolder rstrtmgr netapi32)

# freestanding: memcpy and friends come from ntdll
comma := ,
CFLAGS := -O2 -g -Wall -Wextra -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -fno-ident -fno-strict-aliasing \
	-D_CRTIMP= -I$(HERE)include -I$(OUT)/gen
# sections on page borders of the file, so that the kernel can map it instead of copying
LDFLAGS := -nostdlib -shared -Wl,--file-alignment=4096,--section-alignment=4096,--dynamicbase,--nxcompat,--exclude-all-symbols,$(if $(WIN32),--kill-at$(comma)--enable-stdcall-fixup,--high-entropy-va)
# SSE2 as every 32-bit Windows since version 8 asks for; callers keep the stack only 4-aligned
CFLAGS += $(if $(WIN32),-msse2 -mfpmath=sse -mstackrealign -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast)

.PHONY: all check
.SECONDARY:
all:

GEN := $(OUT)/gen/case.h $(OUT)/gen/codepages.h $(OUT)/gen/unicode.h $(OUT)/gen/pow10.h
$(OUT)/gen/case.h: $(HERE)tools/gencase.py
$(OUT)/gen/codepages.h: $(HERE)tools/gencp.py
$(OUT)/gen/unicode.h: $(HERE)tools/genuni.py
$(OUT)/gen/pow10.h: $(HERE)tools/genpow.py
$(GEN):
	@mkdir -p $(@D)
	$(PY) $< > $@.new && mv $@.new $@

HDRS := $(wildcard $(HERE)include/*.h)

# The names in a 32-bit DLL are plain (Sleep), those the compiler calls are not (_Sleep@4), and ld makes import
# libraries for one kind only: link once more with the long names, and let dlltool make the library from that list.
define IMPLIB
$(W)gcc $(filter-out %--kill-at,$(subst $(comma)--kill-at,,$(LDFLAGS))) -Wl,--entry=0,--output-def=$(OUT)/lib/$(1).def -o $(OUT)/lib/$(1).tmp $(2)
	$(PY) $(HERE)tools/implib32.py $(OUT)/lib $(1)
	$(W)dlltool --temp-prefix $(OUT)/lib/$(1) --kill-at -D $(1).dll -d $(OUT)/lib/$(1).def -l $(OUT)/lib/lib$(1).a
	rm -f $(OUT)/lib/$(1).tmp
endef

# $(1) = DLL, $(2) = import libraries, $(3) = image base (each its own, so that nothing is relocated),
# $(4) = more flags, $(5) = source directory if it is not named like the DLL
define DLL
$(1)_DIR := $$(HERE)$$(or $(5),$(1))/
$(1)_SRC := $$(filter-out $$(SKIP),$$(sort $$(wildcard $$($(1)_DIR)$$(if $$(filter small gui,$(5)),$(1).c,*.c) $$($(1)_DIR)*.S)))
$(1)_DEF := $$(wildcard $$($(1)_DIR)$$(if $(5),$(1),*).def)
ifdef WIN32
$$(OUT)/gen/$(1).def: $$($(1)_DEF) $$(HERE)Makefile
	@mkdir -p $$(@D)
	@# decorated names say what is a pointer of 64 bits (E) and how a member is called (A = cdecl, E = thiscall)
	sed -E '/^"/{ s/@@([QUA])E([AB])A/@@\1\2#/; s/([PQA])E([AB])/\1\2/g; s/_K/I/g; s/#/E/; }' $$< > $$@
$(1)_DEF := $$($(1)_DEF:%=$$(OUT)/gen/$(1).def)
endif
$(1)_OBJ := $$(patsubst $$($(1)_DIR)%,$$(OUT)/obj/$(1)/%.o,$$($(1)_SRC))
$$($(1)_OBJ): $$(OUT)/obj/$(1)/%.o: $$($(1)_DIR)% $$(wildcard $$($(1)_DIR)*.h) $$(HDRS) $$(GEN)
	@mkdir -p $$(@D)
	$$(W)gcc $$(CFLAGS) $(4) -c $$< -o $$@
$$(OUT)/debug/$(1).dll: $$($(1)_OBJ) $$($(1)_DEF) $(2:%=$$(OUT)/debug/%.dll)
	@mkdir -p $$(@D) $$(OUT)/lib
	$$(W)gcc $$(LDFLAGS) -Wl,--entry=$$(or $$($(1)_ENTRY),$$(if $$(WIN32),_DllMain@12,DllMain)),--image-base=$(3),--out-implib=$$(OUT)/lib/lib$(1).a -o $$@ \
		$$($(1)_OBJ) $$($(1)_DEF) -L$$(OUT)/lib $(2:%=-l%) -lgcc $$($(1)_LD)
	$$(if $$(WIN32),$$(call IMPLIB,$(1),$$($(1)_OBJ) $$($(1)_DEF) -L$$(OUT)/lib $(2:%=-l%) -lgcc $$($(1)_LD)))
endef

# $(1) = DLL, $(2) = image base; NAME_LIBS = import libraries beside kernel32 and ntdll
define ONEFILE
$$(OUT)/debug/$(1).dll: $$(HERE)small/$(1).c $$(wildcard $$(HERE)small/$(1).def) $$(HERE)small/small.h $$(HDRS) $$(patsubst %,$$(OUT)/debug/%.dll,$$($(1)_LIBS) kernel32 ntdll)
	@mkdir -p $$(@D) $$(OUT)/lib
	$$(W)gcc $$(CFLAGS) $$(LDFLAGS) -Wl,--entry=DllMain,--image-base=$(2),--out-implib=$$(OUT)/lib/lib$(1).a -o $$@ $$< $$(wildcard $$(HERE)small/$(1).def) \
		-L$$(OUT)/lib $$(patsubst %,-l%,$$($(1)_LIBS) kernel32 ntdll) -lgcc
endef

# the math library, once for every processor and once for those with FMA: libm/include/names.h
MFLAGS := $(if $(WIN32),-msse2 -mfpmath=sse -mstackrealign) -O2 -g -std=gnu11 -fexcess-precision=standard -frounding-math -fno-math-errno -fno-ident -I$(HERE)libm/include -I$(HERE)libm -include $(HERE)libm/include/names.h
LIBM_SRC := $(sort $(wildcard $(HERE)libm/*.c))
LIBM_OBJ := $(foreach v,sse2 avx2,$(patsubst $(HERE)libm/%.c,$(OUT)/obj/libm/$(v)/%.o,$(LIBM_SRC)))
# $(1) = variant, $(2) = its flags
define LIBM
$$(OUT)/obj/libm/$(1)/%.o: $$(HERE)libm/%.c $$(wildcard $$(HERE)libm/*.h $$(HERE)libm/include/*.h)
	@mkdir -p $$(@D)
	$$(W)gcc $$(MFLAGS) -DLIBM_V=$(1) $(2) -c $$< -o $$@
endef
$(eval $(call LIBM,sse2))
$(eval $(call LIBM,avx2,-mavx2 -mfma -mbmi -mbmi2))
$(OUT)/obj/libm/libm.a: $(LIBM_OBJ)
	$(W)ar rcs $@ $^

ntdll_ENTRY := 0
# 32-bit image bases lie at the end of the 2 GB, 16 MB apart
BASE = $(if $(WIN32),$(2),$(1))
$(eval $(call DLL,ntdll,,$(call BASE,0x7ff8f0000000,0x77000000)))
$(eval $(call DLL,kernel32,ntdll,$(call BASE,0x7ff8ee000000,0x76000000)))
# one C runtime, two DLLs: crt/crt.h
$(eval $(call DLL,ucrtbase,kernel32 ntdll,$(call BASE,0x7ff8ed000000,0x75000000),,crt))
$(eval $(call DLL,msvcrt,kernel32 ntdll,$(call BASE,0x7ff8ec000000,0x74000000),-DMSVCRT,crt))
ucrtbase_LD := $(OUT)/obj/libm/libm.a
msvcrt_LD := $(OUT)/obj/libm/libm.a
$(OUT)/debug/ucrtbase.dll $(OUT)/debug/msvcrt.dll: $(OUT)/obj/libm/libm.a

ifdef WIN32
# windows and fonts through ntdll/unixside32.c; sound, 3D and the net's name lookups have no way yet
$(eval $(call DLL,advapi32,kernel32 ntdll,0x73000000))
$(eval $(call DLL,gdi32,kernel32 ntdll,0x72000000))
$(eval $(call DLL,user32,gdi32 kernel32 ntdll,0x71000000))
combase_LD := -luuid
oleaut32_LD := -luuid
$(eval $(call DLL,combase,kernel32 ntdll,0x70000000))
$(eval $(call DLL,oleaut32,combase msvcrt kernel32 ntdll,0x6f000000))
$(eval $(call DLL,shlwapi,advapi32 kernel32 ntdll,0x6e000000,-Wno-attributes,small))
ole32_LD := -luuid
shell32_LD := -luuid
comdlg32_LD := -luuid
$(eval $(call DLL,ole32,combase user32 gdi32 kernel32 ntdll,0x6d000000))
$(eval $(call DLL,shell32,ole32 combase user32 gdi32 kernel32 ntdll msvcrt,0x6c000000))
$(eval $(call DLL,comctl32,user32 gdi32 kernel32 ntdll msvcrt,0x6b000000))
$(eval $(call DLL,comdlg32,comctl32 shell32 ole32 combase user32 gdi32 kernel32 ntdll msvcrt,0x6a000000))
$(eval $(call DLL,version,kernel32 ntdll,0x69000000,-Wno-attributes,small))
$(eval $(call DLL,mpr,kernel32 ntdll,0x68000000,-Wno-attributes,small))
$(eval $(call DLL,uxtheme,user32 gdi32 kernel32 ntdll,0x67000000,-Wno-attributes,gui))
$(eval $(call DLL,imm32,user32 kernel32 ntdll,0x66000000,-Wno-attributes,gui))
$(eval $(call DLL,dwmapi,user32 kernel32 ntdll,0x64000000,-Wno-attributes,gui))
$(eval $(call DLL,msimg32,gdi32 kernel32 ntdll,0x63000000,-Wno-attributes,gui))
$(eval $(call DLL,bcrypt,kernel32 ntdll,0x62000000,-Wno-attributes,small))
$(eval $(call DLL,bcryptprimitives,kernel32 ntdll,0x61000000,-Wno-attributes,small))
$(eval $(call DLL,userenv,kernel32 ntdll,0x60000000,-Wno-attributes,small))
$(eval $(call DLL,secur32,kernel32 ntdll,0x5f000000,-Wno-attributes,small))
$(eval $(call DLL,wtsapi32,kernel32 ntdll,0x5e000000,,small))
$(eval $(call DLL,ws2_32,kernel32 ntdll,0x5d000000))
mmdevapi_LD := -luuid
$(eval $(call DLL,winmm,user32 kernel32 ntdll msvcrt,0x5c000000))
$(eval $(call DLL,psapi,kernel32 ntdll,0x5b000000,-Wno-attributes,small))
$(eval $(call DLL,dbghelp,kernel32 ntdll,0x5a000000,-Wno-attributes,small))
$(eval $(call DLL,rpcrt4,kernel32 ntdll,0x59000000,-Wno-attributes,small))
$(eval $(call DLL,crypt32,kernel32 ntdll,0x58000000,-Wno-attributes,small))
$(eval $(call DLL,iphlpapi,kernel32 ntdll,0x57000000,-Wno-attributes,small))
$(eval $(call DLL,dnsapi,kernel32 ntdll,0x56000000,-Wno-attributes,small))
$(eval $(call DLL,normaliz,kernel32 ntdll,0x55000000,-Wno-attributes,small))
$(eval $(call DLL,wldap32,kernel32 ntdll,0x54000000,-Wno-attributes,small))
$(eval $(call DLL,sensapi,kernel32 ntdll,0x53000000,-Wno-attributes,small))
$(eval $(call DLL,wintrust,kernel32 ntdll,0x52000000,-Wno-attributes,small))
$(eval $(call DLL,wininet,kernel32 ntdll,0x51000000,-Wno-attributes,small))
$(eval $(call DLL,winhttp,kernel32 ntdll,0x50000000,-Wno-attributes,small))
$(eval $(call DLL,shfolder,shell32 kernel32 ntdll,0x4e000000,-Wno-attributes,small))
$(eval $(call DLL,rstrtmgr,kernel32 ntdll,0x4d000000,-Wno-attributes,small))
$(eval $(call DLL,netapi32,kernel32 ntdll,0x4b000000,-Wno-attributes,small))
$(eval $(call DLL,wsock32,ws2_32 kernel32 ntdll,0x4a000000,-Wno-attributes,small))
$(eval $(call DLL,dwrite,kernel32 ntdll,0x49000000,-Wno-attributes,small))
$(eval $(call DLL,d3d9,kernel32 ntdll,0x48000000,-Wno-attributes,small))
$(eval $(call DLL,d3d12,kernel32 ntdll,0x47000000,-Wno-attributes,small))
$(eval $(call DLL,authz,kernel32 ntdll,0x46000000,-Wno-attributes,small))
$(eval $(call DLL,shcore,shlwapi user32 gdi32 combase kernel32 ntdll,0x4c000000,-Wno-attributes,gui))
endif

n :=
$(foreach d,$(SMALL),$(eval n += x)$(eval $(call ONEFILE,$(d),0x7ff8b$(if $(word 10,$(n)),,0)$(words $(n))00000)))

$(OUT)/%.dll: $(OUT)/debug/%.dll
	$(W)strip -o $@ $<

# the ELF side: what ntdll starts to have glibc in the process (unix/host), and the stand-in
UNIXHDRS := $(HERE)unix/table.h $(HDRS)
$(OUT)/unix/host: $(HERE)unix/host.c $(HERE)unix/table.c $(UNIXHDRS)
	@mkdir -p $(@D)
	gcc -O2 -g -Wall -Wextra -fPIE -pie -I$(HERE)include -o $@ $(filter %.c,$^) -lpthread -ldl

STANDIN := $(sort $(wildcard $(HERE)standin/*.c)) $(HERE)unix/table.c
# far from where programs without relocations have to be (0x400000), also where the kernel puts a PIE there
$(OUT)/winstart: $(STANDIN) $(wildcard $(HERE)standin/*.h) $(UNIXHDRS)
	@mkdir -p $(@D)
	gcc -O2 -g -Wall -Wextra -mno-red-zone -fPIE -pie -Wl,-Ttext-segment=0x550000000000 -I$(HERE)include -o $@ $(STANDIN) -lpthread -ldl

TESTS := hello args unix thread crt_msvcrt crt_ucrt num_msvcrt num_ucrt shell child

ifndef WIN32
-include $(wildcard $(HERE)*.mk)
endif

# no two libraries at one address: the second would have to move
all: $(OUT)/bases.ok
$(OUT)/bases.ok: $(patsubst %,$(OUT)/%.dll,$(DLLS) $(SMALL)) $(if $(WIN32),,$(OUT)/opengl32.dll $(OUT)/dxgi.dll $(OUT)/d3d11.dll)
	@for f in $(OUT)/*.dll; do \
		$(W)objdump -p $$f | awk -v f=$${f##*/} '/^ImageBase/ { b = $$2 } /^SizeOfImage/ { s = $$2 } END { print b, s, f }'; \
	done | sort | { end=0; last=; bad=0; while read -r b s f; do \
		if [ $$((0x$$b)) -lt $$end ]; then echo "$$f and $$last are at one address, 0x$$b" >&2; bad=1; fi; \
		end=$$((0x$$b + 0x$$s)); last=$$f; done; exit $$bad; }
	@touch $@

# Tests: small programs, run by the stand-in in a directory of their own. The C runtime is tested twice,
# by an ordinary mingw program (msvcrt) and by one that starts like those of Visual C++ (ucrt).
T := $(OUT)/tests
TFLAGS := -O1 -Wall -Wno-format -Wno-infinite-recursion
BARE := -Wno-builtin-declaration-mismatch -nostartfiles -nodefaultlibs -Wl,--entry=start,--disable-auto-import -L$(OUT)/lib
$(T)/t_hello.exe: $(HERE)tests/t_hello.c
	@mkdir -p $(@D)
	$(W)gcc $(TFLAGS) -fno-builtin $(BARE) -o $@ $< -lkernel32 -lntdll -lgcc
$(T)/t_unix.exe: $(HERE)tests/t_unix.c
	@mkdir -p $(@D)
	$(W)gcc $(TFLAGS) -I$(HERE)include -fno-builtin $(BARE) -o $@ $< -lkernel32 -lntdll -lgcc
$(T)/t_args.exe: $(HERE)tests/t_args.c
	@mkdir -p $(@D)
	$(W)gcc $(TFLAGS) -municode -o $@ $<
$(T)/t_thread.exe: $(HERE)tests/t_thread.c $(HERE)tests/check.h
	@mkdir -p $(@D)
	$(W)gcc $(TFLAGS) -o $@ $<
$(T)/t_child.exe: $(HERE)tests/t_child.c
	@mkdir -p $(@D)
	$(W)gcc $(TFLAGS) -o $@ $<
$(T)/t_shell.exe: $(HERE)tests/t_shell.c $(HERE)tests/check_shell.sh
	@mkdir -p $(@D)
	$(W)gcc $(TFLAGS) -o $@ $<
$(T)/t_crt_msvcrt.exe: $(HERE)tests/t_crt.c
	@mkdir -p $(@D)
	$(W)gcc $(TFLAGS) -o $@ $<
$(T)/t_crt_ucrt.exe: $(HERE)tests/t_crt.c
	@mkdir -p $(@D)
	$(W)gcc $(TFLAGS) -D_UCRT $(BARE) -o $@ $< -lucrt -lucrtbase -lkernel32 -lgcc
$(T)/t_num_msvcrt.exe: $(HERE)tests/t_num.c
	@mkdir -p $(@D)
	$(W)gcc $(TFLAGS) -fno-builtin -DMSVCRT $(BARE) -o $@ $< -lmsvcrt -lkernel32 -lntdll -lgcc
$(T)/t_num_ucrt.exe: $(HERE)tests/t_num.c
	@mkdir -p $(@D)
	$(W)gcc $(TFLAGS) -fno-builtin $(BARE) -o $@ $< -lucrtbase -lkernel32 -lntdll -lgcc
# C++ exceptions need the tables of Visual C++, which only clang makes: without clang and lld this test is left out
CLANG := $(lastword $(sort $(wildcard /usr/bin/clang++ /usr/bin/clang++-1[0-9])))
LLD := $(lastword $(sort $(wildcard /usr/bin/lld-link /usr/bin/lld-link-1[0-9])))
EH := $(if $(and $(CLANG),$(LLD)),$(foreach c,ucrtbase msvcrt,$(foreach o,O0 O2,eh_$(c)_$(o))))
TESTS += $(EH)
EHFLAGS := -fexceptions -fcxx-exceptions -fno-threadsafe-statics -mno-stack-arg-probe
$(EH:%=$(T)/t_%.exe): $(T)/t_eh_%.exe: $(HERE)tests/t_eh.cpp
	@mkdir -p $(@D)
	$(CLANG) --target=x86_64-pc-windows-msvc19.29.0 -std=c++17 -$(lastword $(subst _, ,$*)) $(if $(findstring msvcrt,$*),-DMSVCRT) -w \
		$(EHFLAGS) -c -o $(@:.exe=.obj) $<
	$(LLD) /nologo /entry:start /subsystem:console /out:$@ $(@:.exe=.obj) $(OUT)/lib/lib$(firstword $(subst _, ,$*)).a $(OUT)/lib/libkernel32.a
$(TESTS:%=$(T)/t_%.exe): $(patsubst %,$(OUT)/debug/%.dll,$(DLLS))

# $(1) = test: how it is run; the others only have to end with 0
RUN = cd $(T)/run-$(1) && timeout 100 $(OUT)/winstart $(T)/t_$(1).exe
RUN_hello = cd $(T)/run-$(1) && timeout 100 $(OUT)/winstart $(T)/t_$(1).exe a "b c" > out; test $$? = 7
RUN_args = $(PY) $(HERE)tests/check_args.py $(OUT)/winstart $(T)/t_$(1).exe
RUN_num_msvcrt = $(PY) $(HERE)tests/check_num.py $(OUT)/winstart $(T)/t_$(1).exe msvcrt 5000
RUN_num_ucrt = $(PY) $(HERE)tests/check_num.py $(OUT)/winstart $(T)/t_$(1).exe ucrt 5000
RUN_shell = bash $(HERE)tests/check_shell.sh $(OUT)/winstart $(T)/t_$(1).exe
RUN_eh = $(RUN) > out && tr -d '\r' < out | diff $(HERE)tests/t_eh.txt -
$(foreach t,$(EH),$(eval RUN_$(t) = $$(RUN_eh)))
.PHONY: $(TESTS:%=check-%)
$(TESTS:%=check-%): check-%: $(T)/t_%.exe all
	@mkdir -p $(T)/run-$*
	@$(call $(or $(if $(RUN_$*),RUN_$*),RUN),$*) && echo "ok   $*" || { echo "FAIL $*"; false; }

.PHONY: x86 check-x86
x86:
	$(MAKE) -f $(HERE)Makefile WIN32=1 OUT=$(OUT)/x86 all
# the tests of 32-bit programs: t_abi32 has what only they have
TESTS32 := thread abi32
check-x86: x86 $(OUT)/winstart
	@mkdir -p $(T)/run-hello32
	i686-w64-mingw32-gcc $(TFLAGS) -o $(T)/t_hello32.exe $(HERE)tests/t_hello32.c
	@cd $(T)/run-hello32 && timeout 100 $(OUT)/winstart $(T)/t_hello32.exe a "b c" > out; test $$? = 7
	@printf '32-bit, 2 arguments: [a] [b c]\n0.667 1234567890123\ndone\n' > $(T)/run-hello32/want; tr -d '\r' < $(T)/run-hello32/out | cmp - $(T)/run-hello32/want && echo "ok   hello32"
	@set -e; for t in $(TESTS32); do i686-w64-mingw32-gcc $(TFLAGS) -o $(T)/t_$${t}_x86.exe $(HERE)tests/t_$$t.c -lntdll; \
		(cd $(T)/run-hello32 && timeout 100 $(OUT)/winstart $(T)/t_$${t}_x86.exe) && echo "ok   $$t, 32-bit" || { echo "FAIL $$t, 32-bit"; exit 1; }; done
	@i686-w64-mingw32-gcc $(TFLAGS) -o $(T)/t_shell_x86.exe $(HERE)tests/t_shell.c
	@bash $(HERE)tests/check_shell.sh $(OUT)/winstart $(T)/t_shell_x86.exe 32 && echo "ok   shell, 32-bit" || { echo "FAIL shell, 32-bit"; exit 1; }
	@# 32 starts 32, 32 starts 64, 64 starts 32
	@i686-w64-mingw32-gcc $(TFLAGS) -o $(T)/t_child_x86.exe $(HERE)tests/t_child.c; $(W)gcc $(TFLAGS) -o $(T)/t_child.exe $(HERE)tests/t_child.c
	@set -e; for p in "_x86 _x86" "_x86 " " _x86"; do (cd $(T)/run-hello32 && timeout 100 $(OUT)/winstart $(T)/t_child$${p% *}.exe "$$(printf 'Z:%s' $(T)/t_child$${p#* }.exe | tr / '\\')") \
		&& echo "ok   child, $$p" || { echo "FAIL child, $$p"; exit 1; }; done
	@set -e; for t in $(EH); do r=$${t#eh_}; r=$${r%_*}; x=$(T)/t_$${t}_x86; d=; if [ $$r = msvcrt ]; then d=-DMSVCRT; fi; \
		$(CLANG) --target=i686-pc-windows-msvc19.29.0 -std=c++17 -$${t##*_} $$d -w $(EHFLAGS) -c -o $$x.obj $(HERE)tests/t_eh.cpp; \
		$(LLD) /nologo /safeseh:no /entry:start /subsystem:console /out:$$x.exe $$x.obj $(OUT)/x86/lib/lib$$r.a $(OUT)/x86/lib/libkernel32.a; \
		(cd $(T)/run-hello32 && timeout 100 $(OUT)/winstart $$x.exe) | tr -d '\r' | diff $(HERE)tests/t_eh.txt - && echo "ok   $$t, 32-bit" || { echo "FAIL $$t, 32-bit"; exit 1; }; done

all: $(if $(WIN32),,$(OUT)/winstart $(OUT)/unix/host) $(patsubst %,$(OUT)/%.dll,$(DLLS) $(SMALL))
check: $(TESTS:%=check-%)
