/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * hlslc.c: compile or disassemble shaders with a d3dcompiler_47.dll. A Windows
 * console program, used by hand to make the shader files of the tests:
 *
 *   hlslc JOBS.TXT      each line:  PROFILE ENTRY IN.HLSL OUT.DXBC
 *                       or          dis - IN.DXBC OUT.TXT
 */
#define COBJMACROS
#include <windows.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>

static void *slurp(const char *name, size_t *n)
{
	FILE *f = fopen(name, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	*n = ftell(f);
	rewind(f);
	void *p = malloc(*n + 1);
	if (fread(p, 1, *n, f) != *n) *n = 0;
	fclose(f);
	return p;
}

static int job(pD3DCompile compile, pD3DDisassemble disassemble, const char *profile, const char *entry, const char *in, const char *out)
{
	ID3DBlob *code = NULL, *errors = NULL;
	size_t n;
	void *src = slurp(in, &n);
	if (!src) { printf("%s: cannot read\n", in); return 1; }
	HRESULT hr = strcmp(profile, "dis") ? compile(src, n, in, NULL, NULL, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)
		: disassemble(src, n, 0, "", &code);
	if (errors) { printf("%s", (char *)ID3D10Blob_GetBufferPointer(errors)); ID3D10Blob_Release(errors); }
	free(src);
	if (FAILED(hr)) { printf("%s %s: %08lx\n", profile, in, hr); return 1; }
	FILE *f = fopen(out, "wb");
	if (!f) return 1;
	fwrite(ID3D10Blob_GetBufferPointer(code), 1, ID3D10Blob_GetBufferSize(code), f);
	fclose(f);
	ID3D10Blob_Release(code);
	return 0;
}

int main(int argc, char **argv)
{
	char line[2048], profile[32], entry[128], in[800], out[800];
	int bad = 0, done = 0;
	HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
	pD3DCompile compile = dll ? (pD3DCompile)(void *)GetProcAddress(dll, "D3DCompile") : NULL;
	pD3DDisassemble disassemble = dll ? (pD3DDisassemble)(void *)GetProcAddress(dll, "D3DDisassemble") : NULL;
	FILE *f = argc > 1 ? fopen(argv[1], "r") : NULL;
	if (!f || !compile || !disassemble) { printf("usage: hlslc JOBS.TXT (with d3dcompiler_47.dll beside it)\n"); return 2; }
	while (fgets(line, sizeof line, f)) {
		if (sscanf(line, "%31s %127s %799s %799s", profile, entry, in, out) != 4) continue;
		done++;
		bad += job(compile, disassemble, profile, entry, in, out);
	}
	printf("%d done, %d failed\n", done, bad);
	return !!bad;
}
