/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * t_gl.c: an ordinary Windows program that draws with OpenGL: into a bitmap
 * in memory with the functions of 1998, and into a window with shaders that it
 * gets through wglGetProcAddress. It looks at the pixels and ends with 0 if
 * they are right.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/wglext.h>
#include <stdio.h>

static int failed;
#define CHECK(x) do { if (!(x)) { failed++; printf("FAIL line %d: %s (error %lu)\n", __LINE__, #x, GetLastError()); } } while (0)
#define LOAD(type, name) type name = (type)(void *)wglGetProcAddress(#name); CHECK(name)

int WINAPI wglChoosePixelFormat(HDC, const PIXELFORMATDESCRIPTOR *);
BOOL WINAPI wglSetPixelFormat(HDC, int, const PIXELFORMATDESCRIPTOR *);
BOOL WINAPI wglSwapBuffers(HDC);

static HGLRC context(HDC dc, DWORD flags)
{
	PIXELFORMATDESCRIPTOR p = { .nSize = sizeof p, .nVersion = 1, .dwFlags = PFD_SUPPORT_OPENGL | flags, .iPixelType = PFD_TYPE_RGBA, .cColorBits = 32, .cDepthBits = 24 };
	int f = wglChoosePixelFormat(dc, &p);
	CHECK(f > 0);
	CHECK(wglSetPixelFormat(dc, f, &p));
	HGLRC c = wglCreateContext(dc);
	CHECK(c);
	CHECK(wglMakeCurrent(dc, c));
	return c;
}

static int near_color(DWORD a, DWORD b)		/* 0x00RRGGBB, one step of rounding */
{
	for (int s = 0; s < 24; s += 8) {
		int d = (int)(a >> s & 255) - (int)(b >> s & 255);
		if (d < -1 || d > 1) return 0;
	}
	return 1;
}

/* the lower left half of 64 x 64 pixels, red at the origin, green to the right, blue above */
static void old_triangle(void)
{
	glViewport(0, 0, 64, 64);
	glClearColor(0.2f, 0.4f, 0.6f, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, 64, 0, 64, -1, 1);
	glBegin(GL_TRIANGLES);
	glColor3f(1, 0, 0); glVertex2f(0, 0);
	glColor3f(0, 1, 0); glVertex2f(64, 0);
	glColor3f(0, 0, 1); glVertex2f(0, 64);
	glEnd();
}

static DWORD expected(int x, int y)	/* y from below */
{
	double g = (x + 0.5) / 64, b = (y + 0.5) / 64, r = 1 - g - b;
	if (r < 0) return 0x336699;
	return (DWORD)(r * 255 + 0.5) << 16 | (DWORD)(g * 255 + 0.5) << 8 | (DWORD)(b * 255 + 0.5);
}

static void bitmap(int height)		/* 64: the first row is the lowest one, -64: the highest */
{
	BITMAPINFO i = { .bmiHeader = { .biSize = sizeof i.bmiHeader, .biWidth = 64, .biHeight = height, .biPlanes = 1, .biBitCount = 32 } };
	DWORD *bits = NULL;
	HDC dc = CreateCompatibleDC(NULL);
	HBITMAP b = CreateDIBSection(dc, &i, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
	SelectObject(dc, b);
	HGLRC c = context(dc, PFD_DRAW_TO_BITMAP);
	old_triangle();
	glFinish();
	CHECK(glGetError() == GL_NO_ERROR);
	int wrong = 0;
	for (int y = 0; y < 64; y++)
		for (int x = 0; x < 64; x++)
			if (x + y != 63) wrong += !near_color(bits[(height < 0 ? 63 - y : y) * 64 + x] & 0xffffff, expected(x, y));	/* the slanted edge itself may go either way */
	CHECK(!wrong);
	if (wrong) printf("%d of 4096 pixels wrong, first row %06lx %06lx\n", wrong, bits[0], bits[1]);
	CHECK(wglMakeCurrent(NULL, NULL));
	CHECK(wglDeleteContext(c));
	DeleteDC(dc);
	DeleteObject(b);
}

static void window(void)
{
	static const char *vs = "#version 330\nout vec2 at;\nvoid main() { at = vec2(gl_VertexID & 1, gl_VertexID >> 1) * 2.0; gl_Position = vec4(at * 2.0 - 1.0, 0, 1); }\n",
		*fs = "#version 330\nin vec2 at;\nout vec4 color;\nuniform sampler2D pic;\nvoid main() { color = texture(pic, at * 2.0); }\n";
	static const DWORD texels[4] = { 0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff };	/* red, green, blue, white */
	HDC dc = GetDC(GetDesktopWindow());
	HGLRC c = context(dc, PFD_DRAW_TO_WINDOW | PFD_DOUBLEBUFFER);
	LOAD(PFNWGLCREATECONTEXTATTRIBSARBPROC, wglCreateContextAttribsARB);
	const int want[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, 3, WGL_CONTEXT_MINOR_VERSION_ARB, 3, WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB, 0 };
	HGLRC core = wglCreateContextAttribsARB(dc, NULL, want);
	CHECK(core);
	CHECK(wglMakeCurrent(dc, core));
	CHECK(wglDeleteContext(c));
	printf("%s, %s\n", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER));
	LOAD(PFNGLCREATESHADERPROC, glCreateShader);
	LOAD(PFNGLSHADERSOURCEPROC, glShaderSource);
	LOAD(PFNGLCOMPILESHADERPROC, glCompileShader);
	LOAD(PFNGLCREATEPROGRAMPROC, glCreateProgram);
	LOAD(PFNGLATTACHSHADERPROC, glAttachShader);
	LOAD(PFNGLLINKPROGRAMPROC, glLinkProgram);
	LOAD(PFNGLGETPROGRAMIVPROC, glGetProgramiv);
	LOAD(PFNGLUSEPROGRAMPROC, glUseProgram);
	LOAD(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays);
	LOAD(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray);
	GLuint p = glCreateProgram(), s[2] = { glCreateShader(GL_VERTEX_SHADER), glCreateShader(GL_FRAGMENT_SHADER) }, a, t;
	glShaderSource(s[0], 1, &vs, NULL);
	glShaderSource(s[1], 1, &fs, NULL);
	for (int i = 0; i < 2; i++) { glCompileShader(s[i]); glAttachShader(p, s[i]); }
	glLinkProgram(p);
	GLint good = 0;
	glGetProgramiv(p, GL_LINK_STATUS, &good);
	CHECK(good);
	glUseProgram(p);
	glGenVertexArrays(1, &a);
	glBindVertexArray(a);
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glViewport(0, 0, 128, 96);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	static DWORD pixels[128 * 96];
	glReadPixels(0, 0, 128, 96, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	int wrong = 0;
	for (int y = 0; y < 96; y++)		/* the picture twice in each direction: tiles of 32 x 24 */
		for (int x = 0; x < 128; x++) wrong += pixels[y * 128 + x] != texels[(x / 32 & 1) + (y / 24 & 1) * 2];
	CHECK(!wrong);
	if (wrong) printf("%d of 12288 pixels wrong, first %08lx\n", wrong, pixels[0]);
	CHECK(wglSwapBuffers(dc));
	CHECK(glGetError() == GL_NO_ERROR);
	CHECK(wglGetProcAddress("glNoSuchFunction") == NULL);
	CHECK(wglMakeCurrent(NULL, NULL));
	CHECK(wglDeleteContext(core));
}

int main(void)
{
	bitmap(64);
	bitmap(-64);
	window();
	puts(failed ? "t_gl: failed" : "t_gl: OK");
	return failed != 0;
}
