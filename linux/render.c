#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>

#include "engine.h"
#include "backend.h"

#include "stb_easy_font.h"

typedef struct {
	float x;
	float y;
	float z;
	unsigned char color[4];
} stb_font_vertex_t;

// Drawing target in the framebuffer's native pixel format
typedef struct surface {
	uint8_t *pixels;
	uint32_t stride;	// bytes per row
	uint32_t width;
	uint32_t height;
	uint32_t bpp;		// bytes per pixel (2 or 4)
	uint8_t rOff, gOff, bOff;
	uint8_t rLen, gLen, bLen;
	uint32_t aMask;		// constant alpha bits OR-ed into every pixel
} surface_t;

static surface_t g_surf;

static int g_fd = -1;
static uint8_t *g_fbmem;
static size_t g_fbsize;
static struct fb_var_screeninfo g_var;
static struct fb_var_screeninfo g_origVar;
static struct fb_fix_screeninfo g_fix;
static bool g_varChanged;
static bool g_flip;			// page flipping enabled
static bool g_vsync;		// FBIO_WAITFORVSYNC works
static bool g_panBlocks;	// FBIOPAN_DISPLAY waits for vblank by itself
static uint32_t g_page;		// page currently being drawn (flip mode)
static uint8_t *g_back;		// RAM back buffer (single-buffer / offscreen mode)

// ---------------------------------------------------------------------------
// pixel helpers

static inline uint32_t packRGB(uint32_t r, uint32_t g, uint32_t b)
{
	const surface_t *s = &g_surf;
	return ((r >> (8 - s->rLen)) << s->rOff) |
		((g >> (8 - s->gLen)) << s->gOff) |
		((b >> (8 - s->bLen)) << s->bOff) |
		s->aMask;
}

static inline void unpackRGB(uint32_t p, int *r, int *g, int *b)
{
	const surface_t *s = &g_surf;
	*r = ((p >> s->rOff) & ((1u << s->rLen) - 1)) << (8 - s->rLen);
	*g = ((p >> s->gOff) & ((1u << s->gLen) - 1)) << (8 - s->gLen);
	*b = ((p >> s->bOff) & ((1u << s->bLen) - 1)) << (8 - s->bLen);
}

static inline uint8_t *pixelAddr(int x, int y)
{
	return g_surf.pixels + (size_t)y * g_surf.stride + (size_t)x * g_surf.bpp;
}

static inline uint32_t getPixel(int x, int y)
{
	uint8_t *p = pixelAddr(x, y);
	return g_surf.bpp == 4 ? *(uint32_t *)p : *(uint16_t *)p;
}

static inline void putPixel(int x, int y, uint32_t c)
{
	uint8_t *p = pixelAddr(x, y);
	if (g_surf.bpp == 4) {
		*(uint32_t *)p = c;
	} else {
		*(uint16_t *)p = (uint16_t)c;
	}
}

// weight: 0..256
static inline void blendPixel(int x, int y, int r, int g, int b, int weight)
{
	if ((unsigned)x >= g_surf.width || (unsigned)y >= g_surf.height || weight <= 0) {
		return;
	}
	if (weight >= 256) {
		putPixel(x, y, packRGB(r, g, b));
		return;
	}
	int dr, dg, db;
	unpackRGB(getPixel(x, y), &dr, &dg, &db);
	dr += ((r - dr) * weight) >> 8;
	dg += ((g - dg) * weight) >> 8;
	db += ((b - db) * weight) >> 8;
	putPixel(x, y, packRGB(dr, dg, db));
}

static void fillRect(int x0, int y0, int x1, int y1, uint32_t c)
{
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > (int)g_surf.width) x1 = g_surf.width;
	if (y1 > (int)g_surf.height) y1 = g_surf.height;
	if (x0 >= x1 || y0 >= y1) {
		return;
	}

	for (int y = y0; y < y1; y++) {
		if (g_surf.bpp == 4) {
			uint32_t *row = (uint32_t *)pixelAddr(x0, y);
			for (int x = x0; x < x1; x++) {
				*row++ = c;
			}
		} else {
			uint16_t *row = (uint16_t *)pixelAddr(x0, y);
			for (int x = x0; x < x1; x++) {
				*row++ = (uint16_t)c;
			}
		}
	}
}

// ---------------------------------------------------------------------------
// Xiaolin Wu anti-aliased line, integer coordinates are pixel centers

static inline float fpart(float x)
{
	return x - floorf(x);
}

static inline void plotAA(bool steep, int x, int y, int r, int g, int b, float weight)
{
	if (steep) {
		blendPixel(y, x, r, g, b, (int)weight);
	} else {
		blendPixel(x, y, r, g, b, (int)weight);
	}
}

static void drawLineAA(float x0, float y0, float x1, float y1, int r, int g, int b, float weight)
{
	const float w = (float)g_surf.width;
	const float h = (float)g_surf.height;
	const float lim = 1e6f;

	// trivial reject (also filters NaN / insane values)
	if (!(fabsf(x0) < lim && fabsf(y0) < lim && fabsf(x1) < lim && fabsf(y1) < lim)) {
		return;
	}
	if ((x0 < -1.0f && x1 < -1.0f) || (y0 < -1.0f && y1 < -1.0f) ||
		(x0 > w && x1 > w) || (y0 > h && y1 > h)) {
		return;
	}

	float t;
	bool steep = fabsf(y1 - y0) > fabsf(x1 - x0);
	if (steep) {
		t = x0; x0 = y0; y0 = t;
		t = x1; x1 = y1; y1 = t;
	}
	if (x0 > x1) {
		t = x0; x0 = x1; x1 = t;
		t = y0; y0 = y1; y1 = t;
	}

	float dx = x1 - x0;
	float dy = y1 - y0;
	float grad = dx == 0.0f ? 1.0f : dy / dx;
	int limit = steep ? (int)g_surf.height : (int)g_surf.width;

	// first endpoint
	float xend = floorf(x0 + 0.5f);
	float yend = y0 + grad * (xend - x0);
	float xgap = 1.0f - fpart(x0 + 0.5f);
	int xp1 = (int)xend;
	float fy = fpart(yend);
	int yp = (int)floorf(yend);
	plotAA(steep, xp1, yp, r, g, b, (1.0f - fy) * xgap * weight);
	plotAA(steep, xp1, yp + 1, r, g, b, fy * xgap * weight);
	float intery = yend + grad;

	// second endpoint
	xend = floorf(x1 + 0.5f);
	yend = y1 + grad * (xend - x1);
	xgap = fpart(x1 + 0.5f);
	int xp2 = (int)xend;
	fy = fpart(yend);
	yp = (int)floorf(yend);
	plotAA(steep, xp2, yp, r, g, b, (1.0f - fy) * xgap * weight);
	plotAA(steep, xp2, yp + 1, r, g, b, fy * xgap * weight);

	// main span, clipped along the major axis
	int xs = xp1 + 1;
	int xe = xp2 - 1;
	if (xs < 0) {
		intery += grad * (float)(0 - xs);
		xs = 0;
	}
	if (xe > limit - 1) {
		xe = limit - 1;
	}
	for (int x = xs; x <= xe; x++) {
		float yf = floorf(intery);
		float f = intery - yf;
		int y = (int)yf;
		plotAA(steep, x, y, r, g, b, (1.0f - f) * weight);
		plotAA(steep, x, y + 1, r, g, b, f * weight);
		intery += grad;
	}
}

// ---------------------------------------------------------------------------
// engine API used by game.c

float assGsTvAspectRatio(void)
{
	return 1.0f;
}

unsigned assGsWidth(void)
{
	return g_surf.width;
}

unsigned assGsHeight(void)
{
	return g_surf.height;
}

void assGsClear(const color_t *color)
{
	uint32_t c = packRGB(color->r, color->g, color->b);
	if (c == 0) {
		size_t row = (size_t)g_surf.width * g_surf.bpp;
		if (row == g_surf.stride) {
			memset(g_surf.pixels, 0, row * g_surf.height);
		} else {
			for (uint32_t y = 0; y < g_surf.height; y++) {
				memset(pixelAddr(0, y), 0, row);
			}
		}
		return;
	}
	fillRect(0, 0, g_surf.width, g_surf.height, c);
}

void assGsDrawMesh(const mesh_t *mesh, const color_t *color, const VU_MATRIX *m)
{
	// PS2 GS alpha convention: 0x80 == 1.0
	int alpha = color->a > 128 ? 128 : color->a;
	if (mesh->count < 2 || alpha == 0) {
		return;
	}
	float weight = (float)(alpha * 2);
	float hw = g_surf.width * 0.5f;
	float hh = g_surf.height * 0.5f;

	VU_VECTOR v;
	float px = 0.0f, py = 0.0f;
	for (uint32_t i = 0; i < mesh->count; i++) {
		Vu0ApplyMatrix((VU_MATRIX *)m, (VU_VECTOR *)&mesh->data[i], &v);
		float x = (v.x + 1.0f) * hw - 0.5f;
		float y = (v.y + 1.0f) * hh - 0.5f;
		if (i > 0) {
			drawLineAA(px, py, x, y, color->r, color->g, color->b, weight);
		}
		px = x;
		py = y;
	}
}

void assGsDrawText(float x, float y, const char *str, const color_t *color, const VU_MATRIX *m)
{
	// fill color with 1.0f constant to override w component
	static const float one = 1.0f;
	static stb_font_vertex_t buffer[4096];
	VU_VECTOR *temp = (VU_VECTOR *)&buffer[0];

	int quads = stb_easy_font_print(x, -y, (char *)str, (unsigned char *)&one, buffer, sizeof(buffer));
	float hw = g_surf.width * 0.5f;
	float hh = g_surf.height * 0.5f;
	uint32_t c = packRGB(color->r, color->g, color->b);

	// the OSD matrix is scale + translation only, so every quad stays an axis aligned rectangle
	for (int q = 0; q < quads; q++) {
		float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
		for (int i = 0; i < 4; i++) {
			VU_VECTOR v = temp[q * 4 + i];
			v.y *= -1.0f;
			Vu0ApplyMatrix((VU_MATRIX *)m, &v, &v);
			float sx = (v.x + 1.0f) * hw;
			float sy = (v.y + 1.0f) * hh;
			minx = sx < minx ? sx : minx;
			maxx = sx > maxx ? sx : maxx;
			miny = sy < miny ? sy : miny;
			maxy = sy > maxy ? sy : maxy;
		}
		fillRect((int)lroundf(minx), (int)lroundf(miny), (int)lroundf(maxx), (int)lroundf(maxy), c);
	}
}

// ---------------------------------------------------------------------------
// framebuffer setup

static bool setupFormat(const struct fb_var_screeninfo *v)
{
	surface_t *s = &g_surf;
	if (v->bits_per_pixel != 16 && v->bits_per_pixel != 32) {
		fprintf(stderr, "Unsupported framebuffer depth: %u bpp (need 16 or 32)\n", v->bits_per_pixel);
		return false;
	}
	if (v->grayscale || v->nonstd ||
		v->red.length == 0 || v->red.length > 8 ||
		v->green.length == 0 || v->green.length > 8 ||
		v->blue.length == 0 || v->blue.length > 8) {
		fprintf(stderr, "Unsupported framebuffer pixel layout\n");
		return false;
	}

	s->bpp = v->bits_per_pixel / 8;
	s->rOff = v->red.offset;
	s->gOff = v->green.offset;
	s->bOff = v->blue.offset;
	s->rLen = v->red.length;
	s->gLen = v->green.length;
	s->bLen = v->blue.length;
	s->aMask = v->transp.length ? (((1u << v->transp.length) - 1) << v->transp.offset) : 0;
	return true;
}

static bool panTo(uint32_t yoffset)
{
	struct fb_var_screeninfo v = g_var;
	v.yoffset = yoffset;
	v.activate = FB_ACTIVATE_VBL;
	if (ioctl(g_fd, FBIOPAN_DISPLAY, &v) != 0) {
		return false;
	}
	g_var.yoffset = yoffset;
	return true;
}

// Try to get two pages of video memory; returns true if yres_virtual >= 2 * yres afterwards
static bool tryEnlargeVirtual(void)
{
	uint32_t yres = g_var.yres;
	if (g_var.yres_virtual >= 2 * yres) {
		return true;
	}

	struct fb_var_screeninfo v = g_var;
	v.yres_virtual = 2 * yres;
	v.yoffset = 0;
	v.activate = FB_ACTIVATE_NOW;
	if (ioctl(g_fd, FBIOPUT_VSCREENINFO, &v) != 0) {
		LOG_DEBUG("Driver refused yres_virtual=%u: %s", 2 * yres, strerror(errno));
		return false;
	}
	g_varChanged = true;

	if (ioctl(g_fd, FBIOGET_VSCREENINFO, &g_var) != 0 || ioctl(g_fd, FBIOGET_FSCREENINFO, &g_fix) != 0) {
		return false;
	}
	LOG_DEBUG("yres_virtual is now %u", g_var.yres_virtual);
	return g_var.yres_virtual >= 2 * yres;
}

static bool probePageFlip(void)
{
	uint32_t yres = g_var.yres;
	size_t page = (size_t)g_fix.line_length * yres;

	if (g_fbsize < 2 * page) {
		LOG_DEBUG("Video memory too small for two pages (%zu < %zu)", g_fbsize, 2 * page);
		return false;
	}
	if (g_fix.ypanstep == 0 || yres % g_fix.ypanstep != 0) {
		LOG_DEBUG("Driver does not support y panning (ypanstep=%u)", g_fix.ypanstep);
		return false;
	}

	// blank both pages so the probe does not show garbage
	memset(g_fbmem, 0, 2 * page);
	if (!panTo(yres)) {
		LOG_DEBUG("FBIOPAN_DISPLAY to page 1 failed: %s", strerror(errno));
		return false;
	}
	if (!panTo(0)) {
		LOG_DEBUG("FBIOPAN_DISPLAY to page 0 failed: %s", strerror(errno));
		return false;
	}
	return true;
}

bool assFbInit(const char *device, bool forceSingleBuffer)
{
	g_fd = open(device, O_RDWR | O_CLOEXEC);
	if (g_fd < 0) {
		fprintf(stderr, "Cannot open %s: %s\n", device, strerror(errno));
		return false;
	}
	if (ioctl(g_fd, FBIOGET_VSCREENINFO, &g_var) != 0 || ioctl(g_fd, FBIOGET_FSCREENINFO, &g_fix) != 0) {
		fprintf(stderr, "%s: cannot query screen info: %s\n", device, strerror(errno));
		goto fail;
	}
	g_origVar = g_var;

	LOG_DEBUG("%s: %s %ux%u (virtual %ux%u) %ubpp stride %u, smem %u",
		device, g_fix.id, g_var.xres, g_var.yres, g_var.xres_virtual, g_var.yres_virtual,
		g_var.bits_per_pixel, g_fix.line_length, g_fix.smem_len);

	bool twoPages = !forceSingleBuffer && tryEnlargeVirtual();

	if (!setupFormat(&g_var)) {
		goto fail;
	}

	g_fbsize = g_fix.smem_len ? g_fix.smem_len : (size_t)g_fix.line_length * g_var.yres_virtual;
	g_fbmem = mmap(NULL, g_fbsize, PROT_READ | PROT_WRITE, MAP_SHARED, g_fd, 0);
	if (g_fbmem == MAP_FAILED) {
		g_fbmem = NULL;
		fprintf(stderr, "%s: mmap failed: %s\n", device, strerror(errno));
		goto fail;
	}

	g_surf.width = g_var.xres;
	g_surf.height = g_var.yres;
	g_surf.stride = g_fix.line_length;

	g_flip = twoPages && probePageFlip();
	if (g_flip) {
		// page 0 is visible, draw into page 1
		g_page = 1;
		g_surf.pixels = g_fbmem + (size_t)g_page * g_var.yres * g_surf.stride + (size_t)g_var.xoffset * g_surf.bpp;
	} else {
		g_back = calloc(g_var.yres, g_surf.stride);
		if (!g_back) {
			fprintf(stderr, "Out of memory\n");
			goto fail;
		}
		g_surf.pixels = g_back;
	}

	uint32_t arg = 0;
	g_vsync = ioctl(g_fd, FBIO_WAITFORVSYNC, &arg) == 0;

	LOG_DEBUG("Render mode: %s, vsync %s, %ux%u %ubpp (R%u:%u G%u:%u B%u:%u)",
		g_flip ? "page-flip" : "single-buffer", g_vsync ? "yes" : "no",
		g_surf.width, g_surf.height, g_surf.bpp * 8,
		g_surf.rOff, g_surf.rLen, g_surf.gOff, g_surf.gLen, g_surf.bOff, g_surf.bLen);
	return true;

fail:
	assFbShutdown();
	return false;
}

bool assFbInitOffscreen(unsigned width, unsigned height)
{
	surface_t *s = &g_surf;
	s->width = width;
	s->height = height;
	s->bpp = 4;
	s->stride = width * 4;
	s->rOff = 16; s->gOff = 8; s->bOff = 0;
	s->rLen = 8; s->gLen = 8; s->bLen = 8;
	s->aMask = 0;
	g_back = calloc(height, s->stride);
	s->pixels = g_back;
	return g_back != NULL;
}

static double nowSeconds(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

void assFbPresent(void)
{
	if (g_fd < 0) {
		return;
	}

	uint32_t arg = 0;
	if (g_flip) {
		// show the page we just drew; on DRM fbdev emulation the pan itself waits for vblank,
		// on legacy drivers it only latches the offset, so wait for vsync explicitly to
		// make sure the old front page is no longer scanned out before we draw into it
		double t0 = nowSeconds();
		if (!panTo(g_page * g_var.yres)) {
			LOG_DEBUG("FBIOPAN_DISPLAY failed (%s), switching to single-buffer", strerror(errno));
			g_flip = false;
			g_back = calloc(g_var.yres, g_surf.stride);
			if (g_back) {
				memcpy(g_back, g_surf.pixels, (size_t)g_var.yres * g_surf.stride);
				g_surf.pixels = g_back;
			}
			return;
		}
		if (nowSeconds() - t0 > 0.002) {
			g_panBlocks = true;
		} else if (g_vsync) {
			ioctl(g_fd, FBIO_WAITFORVSYNC, &arg);
		}
		g_page ^= 1;
		g_surf.pixels = g_fbmem + (size_t)g_page * g_var.yres * g_surf.stride + (size_t)g_var.xoffset * g_surf.bpp;
		return;
	}

	if (!g_back) {
		return;
	}
	if (g_vsync) {
		ioctl(g_fd, FBIO_WAITFORVSYNC, &arg);
	}
	uint8_t *dst = g_fbmem + (size_t)g_var.yoffset * g_fix.line_length + (size_t)g_var.xoffset * g_surf.bpp;
	if (g_var.xoffset == 0) {
		memcpy(dst, g_back, (size_t)g_surf.stride * g_surf.height);
	} else {
		size_t row = (size_t)g_surf.width * g_surf.bpp;
		for (uint32_t y = 0; y < g_surf.height; y++) {
			memcpy(dst + (size_t)y * g_fix.line_length, g_back + (size_t)y * g_surf.stride, row);
		}
	}
}

bool assFbIsSynced(void)
{
	return g_vsync || g_panBlocks;
}

bool assFbWritePPM(const char *path)
{
	FILE *f = fopen(path, "wb");
	if (!f) {
		fprintf(stderr, "Cannot write %s: %s\n", path, strerror(errno));
		return false;
	}
	fprintf(f, "P6\n%u %u\n255\n", g_surf.width, g_surf.height);
	for (uint32_t y = 0; y < g_surf.height; y++) {
		for (uint32_t x = 0; x < g_surf.width; x++) {
			int r, g, b;
			unpackRGB(getPixel(x, y), &r, &g, &b);
			fputc(r, f);
			fputc(g, f);
			fputc(b, f);
		}
	}
	fclose(f);
	return true;
}

void assFbShutdown(void)
{
	if (g_fbmem) {
		// leave a black screen behind, the console redraws itself on KD_TEXT
		memset(g_fbmem, 0, g_fbsize);
		munmap(g_fbmem, g_fbsize);
		g_fbmem = NULL;
	}
	if (g_fd >= 0) {
		if (g_varChanged) {
			g_origVar.activate = FB_ACTIVATE_NOW;
			ioctl(g_fd, FBIOPUT_VSCREENINFO, &g_origVar);
		} else if (g_var.yoffset != g_origVar.yoffset) {
			struct fb_var_screeninfo v = g_origVar;
			ioctl(g_fd, FBIOPAN_DISPLAY, &v);
		}
		close(g_fd);
		g_fd = -1;
	}
	free(g_back);
	g_back = NULL;
	g_surf.pixels = NULL;
	g_flip = false;
	g_varChanged = false;
}
