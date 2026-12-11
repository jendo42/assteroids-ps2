# Linux framebuffer (fbdev) backend - software rendering, evdev input.
#
#   make                                  # native build
#   make CC=aarch64-linux-gnu-gcc         # cross build (e.g. i.MX8)
#   make CFLAGS="-O2 -mcpu=cortex-a53"    # custom tuning

TARGET = assteroids
BUILD  = build

SRCS = ../game.c ../maths.c ../sprintf.c ../winapi/libvux.c main.c render.c input.c
OBJS = $(addprefix $(BUILD)/,$(notdir $(SRCS:.c=.o)))

vpath %.c . .. ../winapi

# user/SDK flags go into CFLAGS, mandatory flags stay here so a command line CFLAGS cannot drop them
CFLAGS ?= -O2
BASE_CFLAGS = -std=c99 -Wall -Wno-unused-function -Wno-unused-variable -Wno-switch -Wno-missing-braces -MMD -MP
BASE_CPPFLAGS = -I. -I.. -I../winapi
LDLIBS += -lm

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(BASE_CPPFLAGS) $(CPPFLAGS) $(BASE_CFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $@

clean:
	rm -rf $(BUILD) $(TARGET)

.PHONY: all clean

-include $(OBJS:.o=.d)
