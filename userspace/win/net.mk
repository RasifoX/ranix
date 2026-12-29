# SPDX-License-Identifier: EUPL-1.2
# Registry, security, network and the other DLLs that servers ask for.
# Read by userspace/win/Makefile.

DLLS += advapi32 ws2_32
$(eval $(call DLL,advapi32,kernel32 ntdll,0x7ff8c9000000))
$(eval $(call DLL,ws2_32,kernel32 ntdll,0x7ff8ca000000))

# DLLs of one file, small/NAME.c, a megabyte each
NETSMALL := bcrypt dbghelp rpcrt4 psapi secur32 crypt32 shlwapi iphlpapi dnsapi normaliz wldap32 version sensapi wintrust wininet mpr winhttp wtsapi32 wsock32 dwrite d3d9 d3d12 authz
DLLS += $(NETSMALL)
shlwapi_LIBS := advapi32
wsock32_LIBS := ws2_32
m :=
$(foreach d,$(NETSMALL),$(eval m += x)$(eval $(call ONEFILE,$(d),0x7ff8e$(if $(word 10,$(m)),,0)$(words $(m))00000)))
# the headers want these to be imported, and here they are made
$(NETSMALL:%=$(OUT)/debug/%.dll): CFLAGS += -Wno-attributes
$(OUT)/debug/bcrypt.dll $(OUT)/obj/advapi32/crypt.c.o: $(HERE)small/hash.h
$(OUT)/debug/shlwapi.dll: $(HERE)small/shlwapi_path.h

$(OUT)/unix/win_http.so: $(HERE)unix/win_http.c
	@mkdir -p $(@D)
	gcc -D_GNU_SOURCE -O2 -g -Wall -Wextra -fPIC -shared -fvisibility=hidden -o $@ $< -lpthread -ldl
$(OUT)/unix/win_net.so: $(HERE)unix/win_net.c
	@mkdir -p $(@D)
	gcc -D_GNU_SOURCE -O2 -g -Wall -Wextra -fPIC -shared -fvisibility=hidden -ftls-model=initial-exec -o $@ $<
all: $(OUT)/unix/win_net.so $(OUT)/unix/win_http.so

TESTS += sock sys proc
NETTESTS := $(OUT)/tests/t_sock.exe $(OUT)/tests/t_sys.exe $(OUT)/tests/t_proc.exe
$(NETTESTS): $(OUT)/tests/%.exe: $(HERE)tests/%.c $(HERE)tests/check.h
	@mkdir -p $(@D)
	$(W)gcc -O1 -Wall -Wno-format -o $@ $< -lws2_32 -lmswsock -liphlpapi -lbcrypt -lcrypt32 -lrpcrt4 -lshlwapi -ldbghelp -lnormaliz -lpsapi -ladvapi32 -lversion -lpathcch
$(NETTESTS): $(OUT)/unix/win_net.so
