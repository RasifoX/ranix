# SPDX-License-Identifier: EUPL-1.2
# 3D graphics of native Windows programs: the DLLs (PE) and the ELF modules that do the work.
# Read by userspace/win/Makefile; works alone too:  make -f userspace/win/gfx.mk -j16
#
#   build/win/opengl32.dll ...      what programs load
#   build/win/unix/win_gl.so ...    what those load, linked against the system's OpenGL

GFX_HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
OUT ?= $(abspath $(GFX_HERE)../../build/win)
W ?= x86_64-w64-mingw32-
PY ?= python3
GFX_OBJ := $(OUT)/obj/gfx

.PHONY: gfx
all: gfx
gfx: $(OUT)/opengl32.dll $(OUT)/unix/win_gl.so $(OUT)/dxgi.dll $(OUT)/d3d11.dll $(OUT)/unix/win_d3d.so

# ---- ELF modules -----------------------------------------------------------------
# WCHAR is 16 bits; no exceptions may cross into Windows code, so there are none.
# initial-exec: in a function with the Windows calling convention gcc 12 believes that __tls_get_addr keeps rdi and rsi, and it does not
GFX_CXX := g++ -std=c++17
GFX_CXXFLAGS := -O2 -g -Wall -Wextra -fPIC -fshort-wchar -fno-exceptions -fno-rtti -fno-strict-aliasing -fvisibility=hidden -ftls-model=initial-exec -MMD -MP \
	-I$(GFX_HERE)include -I$(GFX_HERE)gfx/compat -I$(GFX_HERE)gfx
GFX_LDFLAGS := -shared -Wl,-z,defs,-z,now,--as-needed,-rpath,'$$ORIGIN'

$(GFX_OBJ)/%.o: $(GFX_HERE)gfx/%.cpp
	@mkdir -p $(@D)
	$(GFX_CXX) $(GFX_CXXFLAGS) -c $< -o $@

GFX_GL := $(patsubst $(GFX_HERE)gfx/%.cpp,$(GFX_OBJ)/%.o,$(wildcard $(GFX_HERE)gfx/gl/*.cpp))
$(OUT)/unix/win_gl.so: $(GFX_GL)
	@mkdir -p $(@D)
	$(GFX_CXX) $(GFX_LDFLAGS) -o $@ $^ -lEGL -lxcb -lxcb-shm -lpthread -ldl

# Direct3D: the interfaces are those of mingw-w64's headers
GFX_DX ?= $(firstword $(wildcard /usr/$(W:%-=%)/include /usr/$(W:%-=%)/sys-root/mingw/include))
GFX_D3D := $(patsubst $(GFX_HERE)gfx/%.cpp,$(GFX_OBJ)/%.o,$(wildcard $(GFX_HERE)gfx/d3d/*.cpp)) $(GFX_OBJ)/guids.o $(GFX_OBJ)/gl/egl.o $(GFX_OBJ)/gl/apart.o
$(GFX_D3D): GFX_CXXFLAGS += -idirafter $(GFX_DX)
$(OUT)/unix/win_d3d.so: $(filter-out %/disasm.o,$(GFX_D3D))
	@mkdir -p $(@D)
	$(GFX_CXX) $(GFX_LDFLAGS) -o $@ $^ -lEGL -lxcb -lxcb-shm -lpthread

# ---- DLLs ---------------------------------------------------------------------------
GFX_WFLAGS := -O2 -g -Wall -Wextra -fno-ident -fno-strict-aliasing -I$(GFX_HERE)include -I$(GFX_HERE)opengl32
GFX_WLD := -shared -nostartfiles -Wl,--entry=DllMain,--file-alignment=4096,--section-alignment=4096,--dynamicbase,--high-entropy-va,--nxcompat,--exclude-all-symbols

GFX_PARTS := 0 1 2 3 4 5 6 7
GFX_THUNKS := $(GFX_PARTS:%=$(OUT)/gen/glthunks_%.c) $(OUT)/gen/glthunks_table.c
$(OUT)/gen/.glthunks: $(GFX_HERE)tools/genglthunks.py $(GFX_HERE)opengl32/glapi.txt
	@mkdir -p $(@D)
	$(PY) -I $^ $(@D) $(words $(GFX_PARTS))
	@touch $@
$(GFX_THUNKS): $(OUT)/gen/.glthunks ;
# generated one-liners: debug information would be ten times their code
$(GFX_OBJ)/opengl32/glthunks_%.o: $(OUT)/gen/glthunks_%.c $(GFX_HERE)opengl32/opengl32.h
	@mkdir -p $(@D)
	$(W)gcc $(GFX_WFLAGS) -g0 -c $< -o $@
$(GFX_OBJ)/opengl32/%.o: $(GFX_HERE)opengl32/%.c $(GFX_HERE)opengl32/opengl32.h $(wildcard $(GFX_HERE)include/rx*.h)
	@mkdir -p $(@D)
	$(W)gcc $(GFX_WFLAGS) -c $< -o $@
GFX_OPENGL32 := $(patsubst $(OUT)/gen/%.c,$(GFX_OBJ)/opengl32/%.o,$(GFX_THUNKS)) $(patsubst $(GFX_HERE)opengl32/%.c,$(GFX_OBJ)/opengl32/%.o,$(wildcard $(GFX_HERE)opengl32/*.c))
$(OUT)/debug/opengl32.dll: $(GFX_OPENGL32)
	@mkdir -p $(@D) $(OUT)/lib
	$(W)gcc $(GFX_WLD),--image-base=0x7ff8a0000000,--out-implib=$(OUT)/lib/libopengl32.a -o $@ $^ -lgdi32 -luser32 -lkernel32 -lntdll
$(OUT)/opengl32.dll: $(OUT)/debug/opengl32.dll
	$(W)strip -o $@ $<

# the DLLs of Direct3D: an entry each into win_d3d.so
$(GFX_OBJ)/dx/%.o: $(GFX_HERE)dx/%.c $(GFX_HERE)dx/dx.h $(wildcard $(GFX_HERE)include/rx*.h)
	@mkdir -p $(@D)
	$(W)gcc $(GFX_WFLAGS) -c $< -o $@
$(OUT)/debug/dxgi.dll: GFX_BASE = 0x7ff8a1000000
$(OUT)/debug/d3d11.dll: GFX_BASE = 0x7ff8a2000000
$(OUT)/debug/dxgi.dll $(OUT)/debug/d3d11.dll: $(OUT)/debug/%.dll: $(GFX_OBJ)/dx/%.o $(GFX_OBJ)/dx/dx.o
	@mkdir -p $(@D) $(OUT)/lib
	$(W)gcc $(GFX_WLD),--image-base=$(GFX_BASE),--out-implib=$(OUT)/lib/lib$*.a -o $@ $^ -lkernel32 -lntdll
$(OUT)/dxgi.dll $(OUT)/d3d11.dll: $(OUT)/%.dll: $(OUT)/debug/%.dll
	$(W)strip -o $@ $<

-include $(shell find $(GFX_OBJ) -name '*.d' 2>/dev/null)

# ---- a program that draws, run by the stand-in: make check ------------------------------------
# with a gdi32 and a user32 of its own beside it, so that it needs no window system
TESTS += gl d3d11
GFX_PE := $(OUT)/tests/gl
$(OUT)/tests/t_gl.exe: $(GFX_HERE)gfx/tests/pe/t_gl.c $(OUT)/debug/opengl32.dll $(OUT)/unix/win_gl.so $(GFX_PE)/user32.dll $(GFX_PE)/gdi32.dll
	@mkdir -p $(@D)
	$(W)gcc -O1 -Wall -Wextra -o $@ $< -L$(OUT)/lib -L$(GFX_PE) -l:gdi32.dll -l:user32.dll -lopengl32
$(GFX_PE)/gdi32.dll: $(GFX_HERE)gfx/tests/pe/gdi32.c
	@mkdir -p $(@D)
	$(W)gcc $(GFX_WFLAGS) -shared -nostartfiles -nodefaultlibs -Wl,--entry=0 -o $@ $< -lkernel32
$(GFX_PE)/user32.dll: $(GFX_HERE)gfx/tests/pe/user32.c $(GFX_PE)/gdi32.dll
	$(W)gcc $(GFX_WFLAGS) -shared -nostartfiles -nodefaultlibs -Wl,--entry=0 -o $@ $^
# the same source is a native program too, see gfxtest
$(OUT)/tests/t_d3d11.exe: $(GFX_HERE)gfx/tests/pe/t_d3d11.cpp $(GFX_HERE)gfx/tests/pe/formats11.h $(OUT)/debug/d3d11.dll $(OUT)/debug/dxgi.dll $(OUT)/unix/win_d3d.so $(GFX_PE)/user32.dll
	@mkdir -p $(@D)
	$(W)g++ -std=c++17 -O1 -Wall -Wextra -fno-exceptions -fno-rtti -static -o $@ $<
# The system directory of such a test: ours, with the two stand-ins over the real ones, which
# have no window without a display. One for each test, they may run at the same time.
GLSYS = $(T)/glsys-$(1)
MAKE_GLSYS = rm -rf $(GLSYS) && mkdir -p $(GLSYS) && ln -s $(OUT)/*.dll $(OUT)/unix $(GLSYS)/ && ln -sf $(GFX_PE)/user32.dll $(GFX_PE)/gdi32.dll $(GLSYS)/
RUN_d3d11 = $(MAKE_GLSYS) && cp $(T)/t_d3d11.exe $(GFX_PE)/ && cd $(GFX_PE) && RXWIN_DIR=$(GLSYS) LIBGL_ALWAYS_SOFTWARE=1 timeout 100 $(OUT)/winstart $(GFX_PE)/t_d3d11.exe $(GFX_HERE)gfx/tests/hlsl/scene
RUN_gl = $(MAKE_GLSYS) && cp $(T)/t_gl.exe $(GFX_PE)/ && cd $(GFX_PE) && RXWIN_DIR=$(GLSYS) LIBGL_ALWAYS_SOFTWARE=1 timeout 100 $(OUT)/winstart $(GFX_PE)/t_gl.exe

# ---- native tests of the ELF modules: make gfxtest (needs Xvfb) -----------------------------
GFX_TESTS := $(OUT)/tests/test_wgl $(OUT)/tests/dxbcdump $(OUT)/tests/glslcheck $(OUT)/tests/test_d3d11
$(OUT)/tests/test_wgl: $(GFX_OBJ)/tests/test_wgl.o $(GFX_OBJ)/tests/fakehost.o $(OUT)/unix/win_gl.so
	@mkdir -p $(@D)
	$(GFX_CXX) -o $@ $^ -lEGL -lxcb -lxcb-shm -lpthread -Wl,-rpath,'$$ORIGIN/../unix'
$(GFX_OBJ)/tests/pe/t_d3d11.o: GFX_CXXFLAGS += -idirafter $(GFX_DX)
$(OUT)/tests/test_d3d11: $(GFX_OBJ)/tests/pe/t_d3d11.o $(GFX_OBJ)/tests/fakehost.o $(OUT)/unix/win_d3d.so
	@mkdir -p $(@D)
	$(GFX_CXX) -o $@ $^ -lxcb -lpthread -Wl,-rpath,'$$ORIGIN/../unix'
$(OUT)/tests/dxbcdump: $(GFX_OBJ)/tests/dxbcdump.o $(GFX_OBJ)/d3d/dxbc.o $(GFX_OBJ)/d3d/disasm.o
	@mkdir -p $(@D)
	$(GFX_CXX) -o $@ $^
$(OUT)/tests/glslcheck: $(GFX_OBJ)/tests/glslcheck.o $(GFX_OBJ)/d3d/dxbc.o $(GFX_OBJ)/d3d/glsl.o
	@mkdir -p $(@D)
	$(GFX_CXX) -o $@ $^ -lEGL -lpthread
.PHONY: gfxtest
gfxtest: $(GFX_TESTS)
	$(OUT)/tests/dxbcdump -c $(GFX_HERE)gfx/tests/hlsl/bin $(GFX_HERE)gfx/tests/hlsl/bin
	LIBGL_ALWAYS_SOFTWARE=1 $(OUT)/tests/glslcheck -d $(GFX_HERE)gfx/tests/hlsl/bin
	LIBGL_ALWAYS_SOFTWARE=1 xvfb-run -a -s '-screen 0 1280x1024x24' $(OUT)/tests/test_wgl
	env -u DISPLAY -u WAYLAND_DISPLAY LIBGL_ALWAYS_SOFTWARE=1 $(OUT)/tests/test_wgl
	LIBGL_ALWAYS_SOFTWARE=1 xvfb-run -a -s '-screen 0 1280x1024x24' $(OUT)/tests/test_d3d11 $(GFX_HERE)gfx/tests/hlsl/scene
