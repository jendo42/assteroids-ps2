#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/inotify.h>
#include <linux/input.h>

#include "engine.h"
#include "game.h"
#include "backend.h"

#define MAX_DEVICES 16
#define MAX_IGNORED 64
#define RESCAN_INTERVAL 2.0f
#define DEAD_ZONE 0.2f

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NLONGS(x) (((x) + BITS_PER_LONG - 1) / BITS_PER_LONG)
#define TEST_BIT(bit, array) (((array)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1)

typedef struct device {
	int fd;
	char path[280];
	bool pad;
	bool hasAbsX;
	bool hasAbsRZ;
	struct input_absinfo absX;
	struct input_absinfo absRZ;
} device_t;

static device_t g_dev[MAX_DEVICES];
static int g_devCount;

// event nodes already probed and found useless (mice, power buttons, audio jacks, ...)
// opening an input device wakes up its driver (USB resume, ACPI, ...), so never probe them twice
static char g_ignored[MAX_IGNORED][32];
static int g_ignoredCount;

// hotplug: inotify on /dev/input, periodic rescan only as a fallback
static int g_inotify = -1;
static float g_lastScan;
static bool g_permWarned;

static struct {
	bool up, left, right, fire, start, test, esc;
} g_kb;

static struct {
	bool throttle, fire, trigger, start, select, test, left, right;
	int hatX;
	float stickX;
} g_pad;

static bool g_prevFire;
static bool g_prevStart;
static bool g_prevTest;

static bool isOpen(const char *path)
{
	for (int i = 0; i < g_devCount; i++) {
		if (!strcmp(g_dev[i].path, path)) {
			return true;
		}
	}
	return false;
}

static int findIgnored(const char *name)
{
	for (int i = 0; i < g_ignoredCount; i++) {
		if (!strcmp(g_ignored[i], name)) {
			return i;
		}
	}
	return -1;
}

static void addIgnored(const char *name)
{
	if (g_ignoredCount < MAX_IGNORED && strlen(name) < sizeof(g_ignored[0])) {
		strcpy(g_ignored[g_ignoredCount++], name);
	}
}

static void removeIgnored(const char *name)
{
	int i = findIgnored(name);
	if (i >= 0) {
		--g_ignoredCount;
		if (i != g_ignoredCount) {
			memcpy(g_ignored[i], g_ignored[g_ignoredCount], sizeof(g_ignored[i]));
		}
	}
}

static void probeDevice(const char *name)
{
	if (strncmp(name, "event", 5) || g_devCount >= MAX_DEVICES || findIgnored(name) >= 0) {
		return;
	}
	char path[280];
	snprintf(path, sizeof(path), "/dev/input/%s", name);
	if (isOpen(path)) {
		return;
	}

	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		// not cached: permissions may still change (udev sets them after the node appears)
		if (errno == EACCES && !g_permWarned) {
			g_permWarned = true;
			fprintf(stderr, "Cannot open %s (permission denied) - run as root or add the user to the 'input' group\n", path);
		}
		return;
	}

	unsigned long keys[NLONGS(KEY_CNT)];
	memset(keys, 0, sizeof(keys));
	bool keyboard = false;
	bool pad = false;
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0) {
		keyboard = TEST_BIT(KEY_SPACE, keys) && TEST_BIT(KEY_UP, keys);
		pad = TEST_BIT(BTN_SOUTH, keys) || TEST_BIT(BTN_START, keys);
	}
	if (!keyboard && !pad) {
		close(fd);
		addIgnored(name);
		return;
	}

	device_t *dev = &g_dev[g_devCount++];
	memset(dev, 0, sizeof(*dev));
	dev->fd = fd;
	dev->pad = pad;
	snprintf(dev->path, sizeof(dev->path), "%s", path);

	unsigned long abs[NLONGS(ABS_CNT)];
	memset(abs, 0, sizeof(abs));
	if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) >= 0) {
		dev->hasAbsX = TEST_BIT(ABS_X, abs) && ioctl(fd, EVIOCGABS(ABS_X), &dev->absX) >= 0;
		dev->hasAbsRZ = TEST_BIT(ABS_RZ, abs) && ioctl(fd, EVIOCGABS(ABS_RZ), &dev->absRZ) >= 0;
	}

	char devName[128] = "?";
	ioctl(fd, EVIOCGNAME(sizeof(devName)), devName);
	LOG_DEBUG("Input device %s: '%s' (%s)", path, devName, pad ? "gamepad" : "keyboard");
}

static void scanDevices(void)
{
	DIR *dir = opendir("/dev/input");
	if (!dir) {
		return;
	}
	struct dirent *e;
	while ((e = readdir(dir))) {
		probeDevice(e->d_name);
	}
	closedir(dir);
}

static void pollHotplug(void)
{
	if (g_inotify < 0) {
		float now = assGetTime();
		if (now - g_lastScan >= RESCAN_INTERVAL) {
			g_lastScan = now;
			scanDevices();
		}
		return;
	}

	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	for (;;) {
		ssize_t n = read(g_inotify, buf, sizeof(buf));
		if (n <= 0) {
			break;
		}
		for (char *p = buf; p < buf + n;) {
			struct inotify_event *ev = (struct inotify_event *)p;
			p += sizeof(struct inotify_event) + ev->len;
			if (!ev->len) {
				continue;
			}
			if (ev->mask & (IN_CREATE | IN_DELETE)) {
				// node (re)created or gone: event numbers get reused, forget the old verdict
				removeIgnored(ev->name);
			}
			if (ev->mask & (IN_CREATE | IN_ATTRIB)) {
				probeDevice(ev->name);
			}
		}
	}
}

static void removeDevice(int index)
{
	device_t *dev = &g_dev[index];
	LOG_DEBUG("Input device %s removed", dev->path);
	close(dev->fd);

	// forget any state held by the device
	if (dev->pad) {
		memset(&g_pad, 0, sizeof(g_pad));
	} else {
		memset(&g_kb, 0, sizeof(g_kb));
	}

	g_dev[index] = g_dev[--g_devCount];
}

static void handleKey(int code, bool down)
{
	switch (code) {
	// keyboard - same layout as the Windows build
	case KEY_UP:
	case KEY_W:
		g_kb.up = down;
		break;
	case KEY_LEFT:
	case KEY_A:
		g_kb.left = down;
		break;
	case KEY_RIGHT:
	case KEY_D:
		g_kb.right = down;
		break;
	case KEY_SPACE:
		g_kb.fire = down;
		break;
	case KEY_ENTER:
	case KEY_KPENTER:
		g_kb.start = down;
		break;
	case KEY_R:
		g_kb.test = down;
		break;
	case KEY_ESC:
		g_kb.esc = down;
		break;

	// gamepad - same layout as the PS2 build
	case BTN_SOUTH:
		g_pad.throttle = down;
		break;
	case BTN_TR2:
	case BTN_EAST:
		g_pad.fire = down;
		break;
	case BTN_START:
		g_pad.start = down;
		break;
	case BTN_SELECT:
		g_pad.select = down;
		break;
	case BTN_THUMBR:
		g_pad.test = down;
		break;
	case BTN_DPAD_LEFT:
		g_pad.left = down;
		break;
	case BTN_DPAD_RIGHT:
		g_pad.right = down;
		break;
	}
}

static float normalizeAxis(const struct input_absinfo *info, int value)
{
	int range = info->maximum - info->minimum;
	if (range <= 0) {
		return 0.0f;
	}
	return ((float)(value - info->minimum) / range) * 2.0f - 1.0f;
}

static void handleAbs(const device_t *dev, int code, int value)
{
	switch (code) {
	case ABS_HAT0X:
		g_pad.hatX = value;
		break;
	case ABS_X:
		if (dev->pad && dev->hasAbsX) {
			float x = normalizeAxis(&dev->absX, value);
			g_pad.stickX = fabsf(x) < DEAD_ZONE ? 0.0f : x;
		}
		break;
	case ABS_RZ:
		// analog right trigger (e.g. Xbox pads have no BTN_TR2)
		if (dev->pad && dev->hasAbsRZ && dev->absRZ.minimum >= 0) {
			g_pad.trigger = normalizeAxis(&dev->absRZ, value) > 0.5f;
		}
		break;
	}
}

void assInputInit(void)
{
	memset(&g_kb, 0, sizeof(g_kb));
	memset(&g_pad, 0, sizeof(g_pad));

	// watch before scanning so no device can slip in between
	g_inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (g_inotify >= 0 && inotify_add_watch(g_inotify, "/dev/input", IN_CREATE | IN_ATTRIB | IN_DELETE) < 0) {
		close(g_inotify);
		g_inotify = -1;
	}
	LOG_DEBUG("Input hotplug: %s", g_inotify >= 0 ? "inotify" : "periodic rescan");

	scanDevices();
	g_lastScan = assGetTime();
	if (!g_devCount) {
		fprintf(stderr, "No keyboard or gamepad found in /dev/input\n");
	}
}

void assInputPoll(io_t *io)
{
	pollHotplug();

	for (int i = 0; i < g_devCount; i++) {
		device_t *dev = &g_dev[i];
		struct input_event ev[64];
		for (;;) {
			ssize_t n = read(dev->fd, ev, sizeof(ev));
			if (n < 0) {
				if (errno != EAGAIN && errno != EINTR) {
					removeDevice(i--);
				}
				break;
			}
			if (n == 0) {
				break;
			}
			for (size_t j = 0; j < n / sizeof(ev[0]); j++) {
				switch (ev[j].type) {
				case EV_KEY:
					handleKey(ev[j].code, ev[j].value != 0);
					break;
				case EV_ABS:
					handleAbs(dev, ev[j].code, ev[j].value);
					break;
				}
			}
		}
	}

	bool fire = g_kb.fire || g_pad.fire || g_pad.trigger;
	bool start = g_kb.start || g_pad.start;
	bool test = g_kb.test || g_pad.test;

	io->throttle = (g_kb.up || g_pad.throttle) ? 1.0f : 0.0f;
	io->dirx = g_pad.stickX;
	io->diry = 0.0f;
	io->left = g_kb.left || g_pad.left || g_pad.hatX < 0;
	io->right = g_kb.right || g_pad.right || g_pad.hatX > 0;

	io->fire = fire;
	io->firePressed = fire && !g_prevFire;
	io->startPressed = start && !g_prevStart;
	io->test = test;
	io->testPressed = test && !g_prevTest;
	io->exit = g_kb.esc || (g_pad.start && g_pad.select);
	io->padDisconnected = g_devCount == 0;

	g_prevFire = fire;
	g_prevStart = start;
	g_prevTest = test;
}

void assInputShutdown(void)
{
	for (int i = 0; i < g_devCount; i++) {
		close(g_dev[i].fd);
	}
	g_devCount = 0;
	if (g_inotify >= 0) {
		close(g_inotify);
		g_inotify = -1;
	}
}
