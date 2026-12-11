#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <signal.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <linux/kd.h>

#include "engine.h"
#include "game.h"
#include "backend.h"

static bool g_debugEnabled;
static struct timespec g_start;
static volatile sig_atomic_t g_quit;

static int g_kdFd = -1;
static bool g_kdSet;
static bool g_termSet;
static struct termios g_term;

// ---------------------------------------------------------------------------
// system

static double nowSeconds(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)(t.tv_sec - g_start.tv_sec) + (t.tv_nsec - g_start.tv_nsec) * 1e-9;
}

float assGetTime(void)
{
	return (float)nowSeconds();
}

void assDebug(const char *format, const char *func, int line, ...)
{
	if (!g_debugEnabled) {
		return;
	}

	va_list args;
	va_start(args, line);
	char buffer[2048];
	int siz1 = stbsp_vsnprintf(buffer, sizeof(buffer), format, args) + 1;
	if (siz1 > (int)sizeof(buffer)) {
		siz1 = sizeof(buffer);
	}
	int siz2 = stbsp_snprintf(&buffer[siz1], sizeof(buffer) - siz1, "[%.9f] [%s:%d] %s\n", assGetTime(), func, line, buffer);
	fwrite(&buffer[siz1], siz2, 1, stderr);
	va_end(args);
}

// ---------------------------------------------------------------------------
// console: hide the text console and stop key presses from echoing

static void consoleRestore(void)
{
	if (g_kdSet) {
		ioctl(g_kdFd, KDSETMODE, KD_TEXT);
		g_kdSet = false;
	}
	if (g_kdFd > 0) {
		close(g_kdFd);
	}
	g_kdFd = -1;
	if (g_termSet) {
		tcflush(STDIN_FILENO, TCIFLUSH);
		tcsetattr(STDIN_FILENO, TCSANOW, &g_term);
		g_termSet = false;
	}
}

static void consoleSetup(void)
{
	if (ioctl(STDIN_FILENO, KDSETMODE, KD_GRAPHICS) == 0) {
		g_kdFd = STDIN_FILENO;
		g_kdSet = true;
	} else {
		int fd = open("/dev/tty0", O_RDWR | O_CLOEXEC);
		if (fd >= 0) {
			if (ioctl(fd, KDSETMODE, KD_GRAPHICS) == 0) {
				g_kdFd = fd;
				g_kdSet = true;
			} else {
				close(fd);
			}
		}
	}
	LOG_DEBUG("Console graphics mode: %s", g_kdSet ? "yes" : "no");

	if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &g_term) == 0) {
		struct termios t = g_term;
		t.c_lflag &= ~(ECHO | ICANON);
		if (tcsetattr(STDIN_FILENO, TCSANOW, &t) == 0) {
			g_termSet = true;
		}
	}
}

static void cleanup(void)
{
	assInputShutdown();
	assFbShutdown();
	consoleRestore();
}

static void onQuitSignal(int sig)
{
	(void)sig;
	g_quit = 1;
}

static void onCrashSignal(int sig)
{
	consoleRestore();
	signal(sig, SIG_DFL);
	raise(sig);
}

static void installSignals(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sigemptyset(&sa.sa_mask);
	sa.sa_handler = onQuitSignal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	sa.sa_handler = onCrashSignal;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGABRT, &sa, NULL);
	sigaction(SIGFPE, &sa, NULL);
}

static void sleepUntil(double target)
{
	double now = nowSeconds();
	if (target <= now) {
		return;
	}
	double d = target - now;
	struct timespec ts;
	ts.tv_sec = (time_t)d;
	ts.tv_nsec = (long)((d - (double)ts.tv_sec) * 1e9);
	nanosleep(&ts, NULL);
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  -f <device>  framebuffer device (default $FRAMEBUFFER or /dev/fb0)\n"
		"  -1           force single-buffer mode (no page flipping)\n"
		"  -d           debug log to stderr\n"
		"  -o <file>    offscreen test: render frames without a framebuffer and save the last as PPM\n"
		"  -n <frames>  number of frames to render in offscreen mode (default 120)\n"
		"  -h           this help\n"
		"\n"
		"Keyboard: Up/W thrust, Left/A Right/D rotate, Space fire, Enter restart after death,\n"
		"          R new level, Esc quit\n"
		"Gamepad:  A/Cross thrust, R2/B/Circle fire, D-pad/left stick rotate, Start restart,\n"
		"          Start+Select quit\n",
		argv0);
}

int main(int argc, char **argv)
{
	const char *fbdev = getenv("FRAMEBUFFER");
	const char *ppm = NULL;
	bool single = false;
	int frames = 120;

	if (!fbdev || !*fbdev) {
		fbdev = "/dev/fb0";
	}

	int opt;
	while ((opt = getopt(argc, argv, "f:1do:n:h")) != -1) {
		switch (opt) {
		case 'f':
			fbdev = optarg;
			break;
		case '1':
			single = true;
			break;
		case 'd':
			g_debugEnabled = true;
			break;
		case 'o':
			ppm = optarg;
			break;
		case 'n':
			frames = atoi(optarg);
			break;
		case 'h':
			usage(argv[0]);
			return EXIT_SUCCESS;
		default:
			usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	clock_gettime(CLOCK_MONOTONIC, &g_start);
	srand(time(NULL));

	LOG_DEBUG("Assteroids Linux framebuffer version");

	if (ppm) {
		if (!assFbInitOffscreen(640, 480)) {
			return EXIT_FAILURE;
		}
	} else {
		if (!assFbInit(fbdev, single)) {
			return EXIT_FAILURE;
		}
		installSignals();
		atexit(cleanup);
		consoleSetup();
		assInputInit();
	}

	io_t io;
	memset(&io, 0, sizeof(io));
	io.resize = true;

	const double frameTime = 1.0 / 60.0;
	double prev = nowSeconds();
	double nextFrame = prev;
	int frame = 0;

	LOG_DEBUG("Entering main loop");
	while (!g_quit) {
		double t = nowSeconds();
		float deltaTime = ppm ? (float)frameTime : (float)(t - prev);
		prev = t;

		// FPS counter, moving average per 10 frames (same as PS2)
		float curFps = deltaTime == 0.0f ? 0.0f : 1.0f / deltaTime;
		io.fps += (curFps - io.fps) / 10.0f;
		io.deltaTime = deltaTime;
		io.time = (float)t;

		if (ppm) {
			assGameUpdate(&io);
			if (++frame >= frames) {
				break;
			}
			continue;
		}

		assInputPoll(&io);
		if (io.exit) {
			break;
		}
		double tInput = nowSeconds();

		assGameUpdate(&io);
		double tGame = nowSeconds();

		assFbPresent();
		double tPresent = nowSeconds();

		if (!assFbIsSynced()) {
			// no vsync available, cap the frame rate
			nextFrame += frameTime;
			double now = nowSeconds();
			if (now - nextFrame > 0.1) {
				nextFrame = now;
			}
			sleepUntil(nextFrame);
		}

		// report frames that took much longer than usual (stall hunting)
		double tEnd = nowSeconds();
		if (++frame > 10 && tEnd - t > 0.030) {
			LOG_DEBUG("Slow frame: %.1f ms | input %.2f ms, game %.2f ms, present %.2f ms, sleep %.2f ms",
				(tEnd - t) * 1000.0, (tInput - t) * 1000.0, (tGame - tInput) * 1000.0,
				(tPresent - tGame) * 1000.0, (tEnd - tPresent) * 1000.0);
		}
	}
	LOG_DEBUG("Main loop exit");

	if (ppm) {
		bool ok = assFbWritePPM(ppm);
		assFbShutdown();
		return ok ? EXIT_SUCCESS : EXIT_FAILURE;
	}

	cleanup();
	return EXIT_SUCCESS;
}
