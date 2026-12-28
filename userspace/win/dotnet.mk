# SPDX-License-Identifier: EUPL-1.2
# What .NET's runtime for Windows asks for beyond the rest. Read by userspace/win/Makefile.
TESTS += dotnet
$(OUT)/tests/t_dotnet.exe: $(HERE)tests/t_dotnet.c
	@mkdir -p $(@D)
	$(W)gcc -O1 -Wall -Wno-format -o $@ $<
