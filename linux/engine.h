#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "sprintf.h"
#include "libvux.h"

#define LOG_DEBUG(f, ...) assDebug(f, __FUNCTION__, __LINE__, ##__VA_ARGS__)

#include "maths.h"

float assGetTime(void);
void assDebug(const char *format, const char *func, int line, ...);

void assGsDrawText(float x, float y, const char *str, const color_t *color, const VU_MATRIX *m);
void assGsDrawMesh(const mesh_t *mesh, const color_t *color, const VU_MATRIX *m);
void assGsClear(const color_t *color);
unsigned assGsHeight(void);
unsigned assGsWidth(void);
float assGsTvAspectRatio(void);
