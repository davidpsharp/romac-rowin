/*
 * egl_wgl.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* egl_wgl.c: the few EGL calls Andy's rol-3d makes, on Windows's OpenGL
 * (WGL), for RoWin's player. Contexts draw into rol-3d's own framebuffer
 * object and the frame is read back, so the window here is only what WGL
 * needs to make a context on: hidden, never shown. wglCreateContext gives
 * the driver's compatibility profile (on a GPU, its newest OpenGL, which
 * has OpenGL 1.x and 2.x as RISC OS programs use them, and 3.x and 4.x
 * too); a program asking for a version the driver's default doesn't have
 * gets one through wglCreateContextAttribsARB (compatibility profile, else
 * core). GLES isn't offered, so rol-3d takes desktop OpenGL for GLES 2
 * programs, and rowin_es_shader gives their shaders to the driver as
 * desktop GLSL (es_shader.c, RoMac's).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int EGLint;
typedef unsigned EGLBoolean, EGLenum;
#define EGL_SUCCESS 0x3000
#define EGL_BAD_MATCH 0x3009
#define EGL_BAD_CONFIG 0x3005
#define EGL_NONE 0x3038
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_BIT 8
#define EGL_OPENGL_API 0x30A2
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#define EGL_CONTEXT_MINOR_VERSION 0x30FB

#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092
#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126
#define WGL_CONTEXT_CORE_PROFILE_BIT_ARB 1
#define WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB 2

/* On a PC with two GPUs (a laptop's own and a faster one), the faster:
   the drivers look for these in the program (NVIDIA Optimus, AMD
   PowerXpress) */
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

static EGLint error = EGL_SUCCESS;
static EGLenum api = EGL_OPENGL_API;
static HMODULE opengl;
/* each thread (contexts that share are threads) has its own window */
static __thread HWND win;
static __thread HDC dc;
static HGLRC (WINAPI *create_attribs)(HDC, HGLRC, const int *);

/* opengl32.dll and a hidden window with an OpenGL pixel format: true when
   there are */
static int start(void)
{
	if (dc)
		return 1;
	opengl = LoadLibraryW(L"opengl32.dll");
	if (!opengl)
		return 0;
	WNDCLASSW wc = { 0 };
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = GetModuleHandleW(NULL);
	wc.lpszClassName = L"RoWin3D";
	RegisterClassW(&wc);
	win = CreateWindowExW(0, wc.lpszClassName, L"RoWin 3D", WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
			      0, 0, 16, 16, NULL, NULL, wc.hInstance, NULL);
	if (!win)
		return 0;
	dc = GetDC(win);
	PIXELFORMATDESCRIPTOR pfd = { 0 };
	pfd.nSize = sizeof pfd;
	pfd.nVersion = 1;
	pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
	pfd.iPixelType = PFD_TYPE_RGBA;
	pfd.cColorBits = 32;
	pfd.cAlphaBits = 8;
	pfd.cDepthBits = 24;
	pfd.cStencilBits = 8;
	pfd.iLayerType = PFD_MAIN_PLANE;
	int pf = ChoosePixelFormat(dc, &pfd);
	if (!pf || !SetPixelFormat(dc, pf, &pfd)) {
		ReleaseDC(win, dc);
		DestroyWindow(win);
		dc = NULL;
		return 0;
	}
	return 1;
}

static void *GetPlatformDisplay(EGLenum platform, void *native, const intptr_t *attrs)
{
	(void)platform; (void)native; (void)attrs;
	return start() ? (void *)1 : NULL;
}

static EGLBoolean Initialize(void *d, EGLint *major, EGLint *minor)
{
	(void)d;
	if (major)
		*major = 1;
	if (minor)
		*minor = 5;
	return 1;
}

static EGLBoolean BindAPI(EGLenum a)
{
	api = a;
	return 1;
}

/* one configuration, for desktop OpenGL only */
static EGLBoolean ChooseConfig(void *d, const EGLint *want, void **cfg, EGLint size, EGLint *n)
{
	(void)d;
	EGLint type = EGL_OPENGL_BIT;
	for (const EGLint *a = want; a && a[0] != EGL_NONE; a += 2)
		if (a[0] == EGL_RENDERABLE_TYPE)
			type = a[1];
	*n = 0;
	if (api != EGL_OPENGL_API || !(type & EGL_OPENGL_BIT)) {
		error = EGL_BAD_CONFIG;
		return 1;		/* (no match: rol-3d tries desktop OpenGL next) */
	}
	if (cfg && size > 0)
		cfg[0] = (void *)1;
	*n = 1;
	return 1;
}

/* a context of the version asked for (0: the driver's default, its newest
   compatibility profile), sharing with one that is current nowhere */
static HGLRC make(int major, int minor, HGLRC share)
{
	HGLRC c = NULL;
	if (major >= 3) {
		/* wglCreateContextAttribsARB, found through a context of the
		   default kind */
		if (!create_attribs) {
			HGLRC t = wglCreateContext(dc);
			if (t && wglMakeCurrent(dc, t))
				create_attribs = (HGLRC (WINAPI *)(HDC, HGLRC, const int *))(void *)wglGetProcAddress("wglCreateContextAttribsARB");
			wglMakeCurrent(NULL, NULL);
			if (t)
				wglDeleteContext(t);
		}
		for (int core = 0; core < 2 && !c && create_attribs; core++) {
			const int at[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, major, WGL_CONTEXT_MINOR_VERSION_ARB, minor,
					   WGL_CONTEXT_PROFILE_MASK_ARB,
					   core ? WGL_CONTEXT_CORE_PROFILE_BIT_ARB : WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB, 0 };
			c = create_attribs(dc, share, at);
		}
		return c;
	}
	c = wglCreateContext(dc);
	if (c && share && !wglShareLists(share, c)) {
		wglDeleteContext(c);
		c = NULL;
	}
	return c;
}

/* Windows won't share with a context that is current in another thread,
   and a player's first one always is. So a second is made with it, sharing
   its objects and never current, for the others to share with, one thread
   at a time. */
static HGLRC spare;
static SRWLOCK spare_lock = SRWLOCK_INIT;

static void *CreateContext(void *d, void *cfg, void *share, const EGLint *attrs)
{
	(void)d; (void)cfg;
	int major = 0, minor = 0;
	for (const EGLint *a = attrs; a && a[0] != EGL_NONE; a += 2)
		if (a[0] == EGL_CONTEXT_MAJOR_VERSION)
			major = a[1];
		else if (a[0] == EGL_CONTEXT_MINOR_VERSION)
			minor = a[1];
	AcquireSRWLockExclusive(&spare_lock);
	HGLRC c = start() && (!share || spare) ? make(major, minor, share ? spare : NULL) : NULL;
	if (c && !share) {
		if (spare)
			wglDeleteContext(spare);
		spare = make(major, minor, c);
	}
	ReleaseSRWLockExclusive(&spare_lock);
	if (!c)
		error = EGL_BAD_MATCH;
	return c;
}

static EGLBoolean MakeCurrent(void *d, void *draw, void *read, void *ctx)
{
	(void)d; (void)draw; (void)read;
	if (!wglMakeCurrent(ctx ? dc : NULL, (HGLRC)ctx))
		return 0;
	/* once per player: what draws, in RoWin's log (its standard error), so a
	   slow game can be told from Windows's software OpenGL (a VM's, or no
	   GPU driver) */
	static int said;
	if (ctx && !said) {
		said = 1;
		const char *r = (const char *)glGetString(GL_RENDERER), *v = (const char *)glGetString(GL_VENDOR);
		const char *ver = (const char *)glGetString(GL_VERSION);
		int soft = !r || strstr(r, "GDI Generic") || strstr(r, "llvmpipe") || strstr(r, "Basic Render");
		fprintf(stderr, "rol-3d: OpenGL from %s: %s, %s%s\n", v ? v : "?", r ? r : "?", ver ? ver : "?",
			soft ? " (software: no GPU)" : "");
		fflush(stderr);
	}
	return 1;
}

static EGLBoolean DestroyContext(void *d, void *ctx)
{
	(void)d;
	if (wglGetCurrentContext() == (HGLRC)ctx)
		wglMakeCurrent(NULL, NULL);
	wglDeleteContext((HGLRC)ctx);
	return 1;
}

static EGLint GetError(void)
{
	EGLint e = error;
	error = EGL_SUCCESS;
	return e;
}

/* an OpenGL function: the driver's (wglGetProcAddress, for the current
   context: rol-3d asks once one is current), else opengl32.dll's own
   (OpenGL 1.1's) */
static void (*GetProcAddress_(const char *name))(void)
{
	PROC p = wglGetProcAddress(name);
	intptr_t v = (intptr_t)p;
	if (v == 0 || v == 1 || v == 2 || v == 3 || v == -1)
		p = opengl ? GetProcAddress(opengl, name) : NULL;
	return (void (*)(void))(void *)p;
}

/* in the order of rol-3d.c's egl table */
void rowin_egl_table(void **fns)
{
	fns[0] = (void *)GetPlatformDisplay;
	fns[1] = (void *)Initialize;
	fns[2] = (void *)BindAPI;
	fns[3] = (void *)ChooseConfig;
	fns[4] = (void *)CreateContext;
	fns[5] = (void *)MakeCurrent;
	fns[6] = (void *)DestroyContext;
	fns[7] = (void *)GetError;
	fns[8] = (void *)GetProcAddress_;
}

const char *romac_es_shader(const char *src, int len, int *outlen);

/* A GLES shader for desktop OpenGL: GLSL ES 1.00 (no #version, or 100) as
   GLSL 1.20 (es_shader.c); NULL for one of GLSL ES 3 ("#version 300 es"),
   which goes to the driver as it is (ARB_ES3_compatibility, in the
   drivers of GPUs with OpenGL 4.3 on) */
const char *rowin_es_shader(const char *src, int len, int *outlen)
{
	for (int i = 0; i + 9 < len; i++)
		if (!memcmp(src + i, "#version", 8)) {
			int j = i + 8;
			while (j < len && (src[j] == ' ' || src[j] == '\t'))
				j++;
			if (j < len && src[j] >= '2' && src[j] <= '9')
				return NULL;
			break;
		}
	return romac_es_shader(src, len, outlen);
}
