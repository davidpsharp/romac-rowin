/*
 * egl_cgl.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* egl_cgl.c: the few EGL calls Andy's rol-3d makes, on the Mac's OpenGL
 * (CGL). Contexts have no window: rol-3d draws into a framebuffer object
 * of its own and reads the frame back. The compatibility profile (OpenGL
 * 2.1, Apple's "legacy" one) is what RISC OS programs' OpenGL 1.x and 2.x
 * need; a program asking for 3.x or 4.x gets the core profile (4.1).
 * GLES isn't offered, so rol-3d takes desktop OpenGL for GLES 2 programs
 * (as it does on Linux where Mesa has no GLES), and romac_es_shader turns
 * their shaders into GLSL 1.20.
 */
#ifndef GL_SILENCE_DEPRECATION
#define GL_SILENCE_DEPRECATION
#endif
#include <OpenGL/OpenGL.h>
#include <dlfcn.h>
#include <stdint.h>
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

static EGLint error = EGL_SUCCESS;
static EGLenum api = EGL_OPENGL_API;
static void *opengl;

static void *gl_lib(void)
{
	if (!opengl)
		opengl = dlopen("/System/Library/Frameworks/OpenGL.framework/OpenGL", RTLD_NOW | RTLD_GLOBAL);
	return opengl;
}

static void *GetPlatformDisplay(EGLenum platform, void *native, const intptr_t *attrs)
{
	(void)platform; (void)native; (void)attrs;
	return gl_lib() ? (void *)1 : NULL;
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

static void *CreateContext(void *d, void *cfg, void *share, const EGLint *attrs)
{
	(void)d; (void)cfg;
	int major = 0;
	for (const EGLint *a = attrs; a && a[0] != EGL_NONE; a += 2)
		if (a[0] == EGL_CONTEXT_MAJOR_VERSION)
			major = a[1];
	CGLPixelFormatAttribute pa[] = {
		kCGLPFAAccelerated, kCGLPFAAllowOfflineRenderers,
		kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)(major >= 3 ? kCGLOGLPVersion_GL4_Core : kCGLOGLPVersion_Legacy),
		kCGLPFAColorSize, (CGLPixelFormatAttribute)24, kCGLPFAAlphaSize, (CGLPixelFormatAttribute)8,
		kCGLPFADepthSize, (CGLPixelFormatAttribute)24, kCGLPFAStencilSize, (CGLPixelFormatAttribute)8,
		(CGLPixelFormatAttribute)0
	};
	CGLPixelFormatObj pf = NULL;
	GLint npf = 0;
	if (CGLChoosePixelFormat(pa, &pf, &npf) != kCGLNoError || !pf) {
		error = EGL_BAD_MATCH;
		return NULL;
	}
	CGLContextObj c = NULL;
	CGLError e = CGLCreateContext(pf, (CGLContextObj)share, &c);
	CGLDestroyPixelFormat(pf);
	if (e != kCGLNoError) {
		error = EGL_BAD_MATCH;
		return NULL;
	}
	return c;
}

static EGLBoolean MakeCurrent(void *d, void *draw, void *read, void *ctx)
{
	(void)d; (void)draw; (void)read;
	return CGLSetCurrentContext((CGLContextObj)ctx) == kCGLNoError;
}

static EGLBoolean DestroyContext(void *d, void *ctx)
{
	(void)d;
	if (CGLGetCurrentContext() == ctx)
		CGLSetCurrentContext(NULL);
	CGLDestroyContext((CGLContextObj)ctx);
	return 1;
}

static EGLint GetError(void)
{
	EGLint e = error;
	error = EGL_SUCCESS;
	return e;
}

static void (*GetProcAddress(const char *name))(void)
{
	return (void (*)(void))dlsym(gl_lib(), name);
}

/* in the order of rol-3d.c's egl table */
void romac_egl_table(void **fns)
{
	fns[0] = (void *)GetPlatformDisplay;
	fns[1] = (void *)Initialize;
	fns[2] = (void *)BindAPI;
	fns[3] = (void *)ChooseConfig;
	fns[4] = (void *)CreateContext;
	fns[5] = (void *)MakeCurrent;
	fns[6] = (void *)DestroyContext;
	fns[7] = (void *)GetError;
	fns[8] = (void *)GetProcAddress;
}

/* romac_es_shader, the GLSL ES rewriting: es_shader.c (RoWin uses it too) */
