/*
 * es_shader.c
 * Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
 * Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
 */
/* es_shader.c: GLES 2 shaders (GLSL ES 1.00) as desktop GLSL 1.20, for
 * the players whose OpenGL has no GLES (RoMac's egl_cgl.c, RoWin's
 * egl_wgl.c).
 */
#include <stdlib.h>
#include <string.h>

/* A GLES 2 shader (GLSL ES 1.00) as GLSL 1.20, which the Mac's OpenGL 2.1
   takes: its own #version line dropped for "#version 120", precision
   statements removed and the precision qualifiers defined away. The text
   lasts until the next call. */
const char *romac_es_shader(const char *src, int len, int *outlen)
{
	static char *buf;
	static size_t cap;
	static const char head[] = "#version 120\n#define lowp\n#define mediump\n#define highp\n";
	size_t need = sizeof head + (size_t)len + 2;
	if (need > cap) {
		char *b = realloc(buf, need);
		if (!b)
			return NULL;
		buf = b;
		cap = need;
	}
	size_t o = sizeof head - 1;
	memcpy(buf, head, o);
	int i = 0;
	while (i < len) {
		/* at a line start: "#version ..." goes */
		int j = i;
		while (j < len && (src[j] == ' ' || src[j] == '\t'))
			j++;
		if (j + 8 <= len && !memcmp(src + j, "#version", 8)) {
			while (i < len && src[i] != '\n')
				i++;
			continue;
		}
		/* to the end of the line, with "precision ... ;" taken out */
		while (i < len && src[i] != '\n') {
			if (i + 9 < len && !memcmp(src + i, "precision", 9) &&
			    (src[i + 9] == ' ' || src[i + 9] == '\t') &&
			    (i == 0 || !(src[i - 1] == '_' || (src[i - 1] >= 'a' && src[i - 1] <= 'z') ||
					 (src[i - 1] >= 'A' && src[i - 1] <= 'Z') || (src[i - 1] >= '0' && src[i - 1] <= '9')))) {
				int k = i;
				while (k < len && src[k] != ';')
					k++;
				i = k < len ? k + 1 : k;
				continue;
			}
			buf[o++] = src[i++];
		}
		if (i < len)
			buf[o++] = src[i++];
	}
	buf[o] = 0;
	*outlen = (int)o;
	return buf;
}
