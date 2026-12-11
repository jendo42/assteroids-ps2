#pragma once
#include <stdbool.h>

struct io;

// framebuffer / software renderer (render.c)
bool assFbInit(const char *device, bool forceSingleBuffer);
bool assFbInitOffscreen(unsigned width, unsigned height);
void assFbPresent(void);
bool assFbIsSynced(void);
bool assFbWritePPM(const char *path);
void assFbShutdown(void);

// evdev input (input.c)
void assInputInit(void);
void assInputPoll(struct io *io);
void assInputShutdown(void);
