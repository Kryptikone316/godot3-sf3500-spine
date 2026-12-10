#include "os_sf3500.h"

#include "node_overrides.h"
#include "profiler.h"

#include "core/os/dir_access.h"
#include "core/os/keyboard.h"
#include "core/print_string.h"
#include "core/project_settings.h"
#include "core/version.h"
#include "drivers/sw/rasterizer_sw.h"
#include "main/main.h"
#include "servers/visual/visual_server_raster.h"

#include "core/os/os.h"
#include "core/io/resource_loader.h"
#include "scene/main/scene_tree.h"
#include "scene/main/viewport.h"

#include "glue/hwaudio.hpp"
#include "glue/hwdisp.hpp"
#include "glue/joykey.hpp"

#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern bool pt_timing; // main.cpp: time the three parts of a physics step

// ---------------------------------------------------------------------------
// pad: SF3500 button -> Godot joypad button index (the game's own InputMap uses
// the Xbox layout: accept = button 1 (east), cancel = button 0 (south), pause =
// 11 (start), select/back = 8, d-pad = 12..15; the SF3500 has the SNES layout, so
// A is east and B is south).
static const struct {
	int jk;
	int joy;
} k_pad_map[] = {
	{ JK_A, 1 },
	{ JK_B, 0 },
	{ JK_X, 3 },
	{ JK_Y, 2 },
	{ JK_L1, 4 },
	{ JK_R1, 5 },
	{ JK_SELECT, 8 },
	{ JK_START, 11 },
	{ JK_UP, 12 },
	{ JK_DOWN, 13 },
	{ JK_LEFT, 14 },
	{ JK_RIGHT, 15 },
};

// ---------------------------------------------------------------------------
// keymap.ini (next to the binary, optional): buttons that act as keyboard keys, for games that only map keys.
//   a=Z              the button sends this key (Godot key names: Z, Enter, Home, Space ...) instead of its joypad button
//   l1+r1=M          held together the buttons send the key (the single buttons keep their own meaning)
// A button that is not listed stays a joypad button. Without the file nothing changes.
struct KeyBind {
	unsigned int mask; // JK_* bits that must all be held
	uint32_t scancode;
};
static KeyBind k_keys[32];
static int k_key_count = 0;
static unsigned int k_keyed_buttons = 0; // single buttons that send a key instead of a joypad button

// Virtual mouse (keymap.ini, optional), for games that need a mouse pointer:
//   mouse_hold=l1,r1     while any of these buttons is held, the D-pad moves a pointer and the pointer is drawn
//   mouse_left=a         ... this button is the left mouse button (default a)
//   mouse_right=b        ... this button is the right mouse button (default b)
//   mouse_speed=480      top speed of the pointer in pixels per second of the window (default 480)
// While the pointer is out, the hold, D-pad and click buttons do not reach the game as joypad buttons or keys. Releasing the
// hold button removes the pointer.
static unsigned int k_mouse_hold = 0, k_mouse_left = 0, k_mouse_right = 0;
static float k_mouse_speed = 480.0f;

static const struct {
	const char *name;
	int jk;
} k_button_names[] = { { "a", JK_A }, { "b", JK_B }, { "x", JK_X }, { "y", JK_Y }, { "l1", JK_L1 }, { "r1", JK_R1 }, { "l2", JK_L2 }, { "r2", JK_R2 },
	{ "start", JK_START }, { "select", JK_SELECT }, { "up", JK_UP }, { "down", JK_DOWN }, { "left", JK_LEFT }, { "right", JK_RIGHT } };

static unsigned int _button_mask(const String &list) { // "l1,r1" -> bits, 0 when a name is unknown
	Vector<String> parts = list.to_lower().split(",");
	unsigned int mask = 0;
	for (int i = 0; i < parts.size(); i++) {
		bool found = false;
		for (unsigned n = 0; n < sizeof(k_button_names) / sizeof(k_button_names[0]); n++) {
			if (parts[i].strip_edges() == k_button_names[n].name) {
				mask |= 1u << k_button_names[n].jk;
				found = true;
			}
		}
		if (!found) return 0;
	}
	return mask;
}

static void _load_keymap() {
	FILE *f = fopen("keymap.ini", "r");
	if (!f) return;
	char line[128];
	while (fgets(line, sizeof(line), f) && k_key_count < (int)(sizeof(k_keys) / sizeof(k_keys[0]))) {
		String l = String(line).strip_edges();
		if (l.empty() || l.begins_with("#")) continue;
		int eq = l.find("=");
		if (eq <= 0) continue;
		if (l.begins_with("mouse_")) {
			String mk = l.substr(0, eq).strip_edges().to_lower();
			String mv = l.substr(eq + 1, l.length() - eq - 1).strip_edges();
			if (mk == "mouse_hold") k_mouse_hold = _button_mask(mv);
			else if (mk == "mouse_left") k_mouse_left = _button_mask(mv);
			else if (mk == "mouse_right") k_mouse_right = _button_mask(mv);
			else if (mk == "mouse_speed") k_mouse_speed = MAX(60, mv.to_int());
			else fprintf(stderr, "pt: keymap.ini: line ignored: %s\n", l.utf8().get_data());
			continue;
		}
		Vector<String> buttons = l.substr(0, eq).strip_edges().to_lower().split("+");
		String key = l.substr(eq + 1, l.length() - eq - 1).strip_edges();
		unsigned int mask = 0;
		bool ok = true;
		for (int i = 0; i < buttons.size(); i++) {
			bool found = false;
			for (unsigned n = 0; n < sizeof(k_button_names) / sizeof(k_button_names[0]); n++) {
				if (buttons[i].strip_edges() == k_button_names[n].name) {
					mask |= 1u << k_button_names[n].jk;
					found = true;
				}
			}
			ok = ok && found;
		}
		int code = find_keycode(key);
		if (!ok || !mask || code == 0) {
			fprintf(stderr, "pt: keymap.ini: line ignored: %s\n", l.utf8().get_data());
			continue;
		}
		k_keys[k_key_count].mask = mask;
		k_keys[k_key_count].scancode = code;
		k_key_count++;
		if (buttons.size() == 1) k_keyed_buttons |= mask;
	}
	fclose(f);
	if (k_mouse_hold) {
		if (!k_mouse_left) k_mouse_left = 1u << JK_A;
		if (!k_mouse_right) k_mouse_right = 1u << JK_B;
	}
	fprintf(stderr, "pt: keymap.ini: %d key bindings%s\n", k_key_count, k_mouse_hold ? ", virtual mouse" : "");
}


// ---------------------------------------------------------------------------
// diagnostics: stage markers and a memory line every 2 s on stderr (the launcher's log.txt). A hard lock
// of the device leaves nothing else to go on.
extern uint32_t pt_audio_peak;

// the device's volume byte (0 = muted), the same one the system's volume keys change; -1 when it cannot be read
static int _device_volume() {
	int fd = open("/dev/sndC0i2so", O_RDONLY);
	if (fd < 0) return -1;
	unsigned char v = 0;
	int r = ioctl(fd, 0x4001080c, &v);
	close(fd);
	return r < 0 ? -1 : (int)v;
}

static void _read_status(long &rss, long &anon, long &file) {
	rss = anon = file = -1;
	FILE *f = fopen("/proc/self/status", "r");
	if (!f) return;
	char line[128];
	while (fgets(line, sizeof(line), f)) {
		long v;
		if (sscanf(line, "VmRSS: %ld", &v) == 1) rss = v;
		else if (sscanf(line, "RssAnon: %ld", &v) == 1) anon = v;
		else if (sscanf(line, "RssFile: %ld", &v) == 1) file = v;
	}
	fclose(f);
}

static long _meminfo(const char *key) {
	long r = -1;
	FILE *f = fopen("/proc/meminfo", "r");
	if (!f) return r;
	char line[128];
	size_t n = strlen(key);
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, key, n) == 0) {
			sscanf(line + n, " %ld", &r);
			break;
		}
	}
	fclose(f);
	return r;
}

static void _log_stage(const char *p_what) {
	long rss, anon, file;
	_read_status(rss, anon, file);
	fprintf(stderr, "pt: stage %s (rss %ld kB, anon %ld kB, MemAvailable %ld kB)\n", p_what, rss, anon, _meminfo("MemAvailable:"));
	fflush(stderr);
}

static void *_memlog_thread(void *) {
	// Guard: this device has ~170 MB of RAM in total and hangs hard when it runs out. If the free memory
	// drops under the limit, leave at once (the OS then gets its memory back) and say so in the log.
	long limit = 16000;
	const char *env = getenv("PT_MINAVAIL_KB");
	if (env && *env) limit = atol(env);
	int tick = 0;
	for (;;) {
		usleep(500000);
		long avail = _meminfo("MemAvailable:");
		if (limit > 0 && avail >= 0 && avail < limit) {
			long rss, anon, file;
			_read_status(rss, anon, file);
			fprintf(stderr, "pt: LOW MEMORY GUARD: MemAvailable %ld kB < %ld kB (rss %ld kB anon %ld kB): leaving\n", avail, limit, rss, anon);
			fflush(stderr);
			_exit(3);
		}
		if (++tick % 20 == 0) {
			long rss, anon, file;
			_read_status(rss, anon, file);
			fprintf(stderr, "pt: mem rss %ld kB anon %ld kB file %ld kB | MemFree %ld kB MemAvailable %ld kB | device volume %d\n", rss, anon, file, _meminfo("MemFree:"), avail, _device_volume());
			fflush(stderr);
		}
	}
	return NULL;
}


// ---------------------------------------------------------------------------
// PT_BENCH=1: a few micro benchmarks at start-up so the log says what this CPU is slow at (ns per operation).
#include <math.h>
#include <stdlib.h>
#include <time.h>

static double _now_ns() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e9 + ts.tv_nsec;
}

struct BenchObj {
	void *vt;
	float a[20];
};

static void _bench() {
	const int N = 200000;
	volatile float vf = 1.2345f;
	volatile int vi = 7;
	float acc = 0.5f;
	double t;

	t = _now_ns();
	for (int i = 0; i < N; i++) acc = acc * 1.0001f + vf;
	fprintf(stderr, "pt: bench float mul-add        %6.1f ns\n", (_now_ns() - t) / N);

	t = _now_ns();
	int sink = 0;
	for (int i = 0; i < N; i++) sink += (int)(vf * (float)i);
	fprintf(stderr, "pt: bench float->int cast      %6.1f ns (%d)\n", (_now_ns() - t) / N, sink);

	t = _now_ns();
	for (int i = 0; i < N; i++) acc += fabsf(vf - (float)i);
	fprintf(stderr, "pt: bench fabsf                %6.1f ns\n", (_now_ns() - t) / N);

	t = _now_ns();
	for (int i = 0; i < N; i++) acc += floorf(vf + (float)i * 0.37f);
	fprintf(stderr, "pt: bench floorf               %6.1f ns\n", (_now_ns() - t) / N);

	t = _now_ns();
	int cnt = 0;
	for (int i = 0; i < N; i++) cnt += (vf * (float)i < 100.0f);
	fprintf(stderr, "pt: bench float compare        %6.1f ns (%d)\n", (_now_ns() - t) / N, cnt);

	t = _now_ns();
	for (int i = 0; i < N; i++) vi += i;
	fprintf(stderr, "pt: bench int add (volatile)   %6.1f ns\n", (_now_ns() - t) / N);

	t = _now_ns();
	for (int i = 0; i < 2000; i++) {
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
	}
	fprintf(stderr, "pt: bench clock_gettime        %6.1f ns\n", (_now_ns() - t) / 2000);

	// 2500 separately allocated 100-byte objects, visited in order (what the canvas command list looks like)
	const int M = 2500;
	BenchObj **objs = (BenchObj **)malloc(M * sizeof(BenchObj *));
	for (int i = 0; i < M; i++) {
		objs[i] = (BenchObj *)malloc(sizeof(BenchObj));
		for (int k = 0; k < 20; k++) objs[i]->a[k] = (float)(i + k);
		if (i % 3 == 0) free(malloc(24 + (i % 40))); // some fragmentation
	}
	t = _now_ns();
	float s2 = 0;
	for (int rep = 0; rep < 20; rep++)
		for (int i = 0; i < M; i++) s2 += objs[i]->a[0] + objs[i]->a[7];
	fprintf(stderr, "pt: bench 2500 heap objects     %6.1f ns per visit (%g)\n", (_now_ns() - t) / (20.0 * M), s2);

	// the reject test of the rasterizer on those objects
	t = _now_ns();
	int rej = 0;
	for (int rep = 0; rep < 20; rep++)
		for (int i = 0; i < M; i++) {
			const float *r = objs[i]->a;
			float ax = r[0] * 1.0f + r[2], ay = r[1] * 1.0f + r[3], bx = ax + r[4], by = ay + r[5];
			float lx = ax < bx ? ax : bx, hx = ax < bx ? bx : ax, ly = ay < by ? ay : by, hy = ay < by ? by : ay;
			bool axis = fabsf(r[6]) < 1e-6f && fabsf(r[8]) < 1e-6f;
			if (axis && (hx < -1 || lx > 161 || hy < -1 || ly > 145)) rej++;
		}
	fprintf(stderr, "pt: bench reject test x2500     %6.1f ns per object (%d rejected)\n", (_now_ns() - t) / (20.0 * M), rej);
	for (int i = 0; i < M; i++) free(objs[i]);
	free(objs);
	fprintf(stderr, "pt: bench done (%g)\n", acc);
}

static void _start_memlog() {
	pthread_t t;
	if (pthread_create(&t, NULL, _memlog_thread, NULL) == 0) pthread_detach(t);
}

int OS_SF3500::get_video_driver_count() const {
	return 1;
}

const char *OS_SF3500::get_video_driver_name(int p_driver) const {
	return "Software";
}

int OS_SF3500::get_audio_driver_count() const {
	return 1;
}

const char *OS_SF3500::get_audio_driver_name(int p_driver) const {
	return "SF3500";
}

int OS_SF3500::get_current_video_driver() const {
	return video_driver_index;
}

void OS_SF3500::initialize_core() {
	OS_Unix::initialize_core();
}

Error OS_SF3500::initialize(const VideoMode &p_desired, int p_video_driver, int p_audio_driver) {

	args = OS::get_singleton()->get_cmdline_args();
	current_videomode = p_desired;
	main_loop = NULL;

	// The game is 160x144; show it at an integer scale inside the 640x480 canvas the display driver takes.
	// base size = the project's own window size (not the test size the editor may override it with)
	int base_w = ProjectSettings::get_singleton()->get("display/window/size/width");
	int base_h = ProjectSettings::get_singleton()->get("display/window/size/height");
	if (base_w <= 0 || base_h <= 0) {
		base_w = p_desired.width;
		base_h = p_desired.height;
	}
	// Frame handed to the display driver: 640x480 (default, game at an integer zoom, black borders) or e.g.
	// PT_FRAME=256x144: a tiny widescreen frame (160x144 game + black sides) that the display hardware scales up itself
	// (far less memory traffic on this device; the zoom is then not an integer).
	int frame_w = 640, frame_h = 480;
	if (has_environment("PT_FRAME")) {
		Vector<String> wh = get_environment("PT_FRAME").split("x");
		if (wh.size() == 2 && wh[0].to_int() >= 160 && wh[1].to_int() >= 144) {
			frame_w = wh[0].to_int();
			frame_h = wh[1].to_int();
		}
	}
	int scale = MAX(1, MIN(frame_w / base_w, frame_h / base_h));
	if (scale > 3) scale = 3;
	if (has_environment("PT_SCALE")) {
		scale = get_environment("PT_SCALE").to_int();
	}
	if (scale < 1) scale = 1;
	if (base_w * scale > frame_w || base_h * scale > frame_h) {
		scale = MAX(1, MIN(frame_w / base_w, frame_h / base_h));
	}
	current_videomode.width = base_w * scale;
	current_videomode.height = base_h * scale;
	if (base_w > frame_w || base_h > frame_h) {
		// the game's base size is bigger than the frame (a 1920x1080 project, say): shrink the window to fit with the
		// same aspect; the project's stretch mode then scales the game down to it (1920x1080 -> 640x360 is exactly 1/3)
		float fit = MIN((float)frame_w / base_w, (float)frame_h / base_h);
		current_videomode.width = MAX(1, (int)(base_w * fit + 0.5f));
		current_videomode.height = MAX(1, (int)(base_h * fit + 0.5f));
	}
	current_videomode.fullscreen = true;
	current_videomode.resizable = false;

	video_driver_index = p_video_driver;

	_log_stage("rasterizer");
	RasterizerSW::make_current();
	RasterizerSW::set_screen_size(current_videomode.width, current_videomode.height, frame_w, frame_h);

	visual_server = memnew(VisualServerRaster);
	visual_server->init();

	input = memnew(InputDefault);

	// Same order as every other port on this device: display driver first, then the pad, then sound
	// (the two drivers share the graphics/audio hardware; sound first has hung the device).
	_log_stage("display driver");
	if (hwdisp_init() != 0) {
		print_line("SF3500: device display driver not available (screenshots only)");
	}
	joykey_init();
	_load_keymap();
	_log_stage("sound driver");
	// PT_NOAUDIO: the engine's own silent dummy driver (the last one in the list) instead of the device sound driver
	AudioDriverManager::initialize(has_environment("PT_NOAUDIO") ? AudioDriverManager::get_driver_count() - 1 : p_audio_driver);
	_log_stage("drivers up");
	if (has_environment("PT_BENCH")) _bench();
	_start_memlog();

	perf_enabled = has_environment("PT_MEMLOG") || has_environment("PT_PERF");
	pt_timing = perf_enabled; // the physics step is timed in three parts
	capture_enabled = has_environment("PT_CAPTURE");
	int fps = 60;
	if (has_environment("PT_FPS")) {
		fps = get_environment("PT_FPS").to_int();
	}
	if (fps > 0) {
		Engine::get_singleton()->set_target_fps(fps);
	}

	return OK;
}

void OS_SF3500::finalize() {

	if (main_loop)
		memdelete(main_loop);
	main_loop = NULL;

	visual_server->finish();
	memdelete(visual_server);

	memdelete(input);

	hwdisp_deinit();

	args.clear();
}

void OS_SF3500::set_mouse_show(bool p_show) {
}

void OS_SF3500::set_mouse_grab(bool p_grab) {
	grab = p_grab;
}

bool OS_SF3500::is_mouse_grab_enabled() const {
	return grab;
}

int OS_SF3500::get_mouse_button_state() const {
	return 0;
}

Point2 OS_SF3500::get_mouse_position() const {
	return Point2();
}

void OS_SF3500::set_window_title(const String &p_title) {
}

void OS_SF3500::set_video_mode(const VideoMode &p_video_mode, int p_screen) {
}

OS::VideoMode OS_SF3500::get_video_mode(int p_screen) const {
	return current_videomode;
}

Size2 OS_SF3500::get_window_size() const {
	return Vector2(current_videomode.width, current_videomode.height);
}

void OS_SF3500::get_fullscreen_mode_list(List<VideoMode> *p_list, int p_screen) const {
}

MainLoop *OS_SF3500::get_main_loop() const {
	return main_loop;
}

void OS_SF3500::delete_main_loop() {
	if (main_loop)
		memdelete(main_loop);
	main_loop = NULL;
}

void OS_SF3500::set_main_loop(MainLoop *p_main_loop) {
	main_loop = p_main_loop;
	input->set_main_loop(p_main_loop);
}

bool OS_SF3500::can_draw() const {
	return true;
}

// ---------------------------------------------------------------------------
// Frame burst capture (PT_CAPTURE=1, set by run.sh when the "debug" file exists): L1+R1 together keeps the next frames
// exactly as they are handed to the display driver and writes them to capture/burstN.bin (header: 'PTCP', w, h, count;
// then count frames of w*h RGB565). tools/capture2png.py turns them into pictures.
void OS_SF3500::_capture_begin() {
	if (capture_left > 0 || capture_buf) return;
	int w, h;
	RasterizerSW::get_frame(w, h);
	size_t frame_bytes = (size_t)w * h * 2;
	capture_max = (int)MIN((size_t)120, (size_t)(20 * 1024 * 1024) / frame_bytes);
	if (capture_max < 4) return;
	capture_buf = (uint8_t *)malloc(frame_bytes * capture_max);
	if (!capture_buf) return;
	capture_w = w;
	capture_h = h;
	capture_taken = 0;
	capture_left = capture_max;
	fprintf(stderr, "pt: capture started (%d frames of %dx%d)\n", capture_max, w, h);
}

void OS_SF3500::_capture_frame(const uint16_t *px, int w, int h) {
	if (capture_left <= 0 || !capture_buf || w != capture_w || h != capture_h) return;
	memcpy(capture_buf + (size_t)capture_taken * w * h * 2, px, (size_t)w * h * 2);
	capture_taken++;
	if (--capture_left == 0) _capture_write();
}

void OS_SF3500::_capture_write() {
	static int n = 0;
	mkdir("capture", 0777);
	char name[64];
	snprintf(name, sizeof(name), "capture/burst%d.bin", n++);
	FILE *f = fopen(name, "wb");
	if (f) {
		uint32_t hdr[4] = { 0x50435450u, (uint32_t)capture_w, (uint32_t)capture_h, (uint32_t)capture_taken };
		fwrite(hdr, 4, 4, f);
		fwrite(capture_buf, (size_t)capture_w * capture_h * 2, capture_taken, f);
		fclose(f);
		sync();
		fprintf(stderr, "pt: capture written to %s (%d frames)\n", name, capture_taken);
	} else {
		fprintf(stderr, "pt: capture: cannot write %s\n", name);
	}
	free(capture_buf);
	capture_buf = NULL;
	capture_left = 0;
}

static bool _cursor_visible();
static uint64_t g_present_us = 0, g_present_max_us = 0;
static uint32_t g_presents = 0;

void OS_SF3500::swap_buffers() {
	int w, h;
	const uint16_t *px = RasterizerSW::get_frame(w, h);
	if (capture_enabled && px) _capture_frame(px, w, h);
	bool cursor = px && _cursor_visible();
	if (cursor) _cursor_draw((uint16_t *)px, w, h);
	uint64_t t0 = get_ticks_usec();
	if (px && hwdisp_active()) {
		hwdisp_present(px, w, h, w * 2);
	}
	uint64_t d = get_ticks_usec() - t0;
	g_present_us += d;
	if (d > g_present_max_us) g_present_max_us = d;
	g_presents++;
	RasterizerSW::frame_presented();
	if (cursor) _cursor_restore((uint16_t *)px, w, h);
}

String OS_SF3500::get_name() const {
	return "SF3500";
}

void OS_SF3500::move_window_to_foreground() {
}

bool OS_SF3500::_check_internal_feature_support(const String &p_feature) {
	return p_feature == "mobile" || p_feature == "etc";
}

void OS_SF3500::_poll_pad() {

	unsigned int now = joykey_read();
	if (!now && has_environment("PT_PAD")) {
		_scripted_pad();
		return;
	}
	if ((now & (1u << JK_SELECT)) && (now & (1u << JK_START))) {
		force_quit = true; // Select + Start leaves, like every other port
		return;
	}
	_apply_pad(now);
}

// ---- virtual mouse -------------------------------------------------------------------------------------------------
static float g_cx = -1, g_cy = 0; // pointer position in window pixels
static bool g_cursor_on = false;
static unsigned int g_cursor_btn = 0; // 1 = left, 2 = right, as pressed now
static unsigned int g_sticky = 0; // buttons the pointer took: they stay hidden from the game until released
static uint64_t g_cursor_us = 0;
static float g_cursor_held = 0; // seconds a direction has been held (the pointer speeds up)
static bool _cursor_visible() { return g_cursor_on; }

// Takes the raw pad state, runs the pointer, returns what the game is to see.
unsigned int OS_SF3500::_mouse_filter(unsigned int now) {
	if (!k_mouse_hold) return now;
	uint64_t t = get_ticks_usec();
	float dt = g_cursor_us ? (t - g_cursor_us) / 1000000.0f : 0.0f;
	g_cursor_us = t;
	if (dt > 0.1f) dt = 0.1f;
	const unsigned int dpad = (1u << JK_UP) | (1u << JK_DOWN) | (1u << JK_LEFT) | (1u << JK_RIGHT);
	bool active = (now & k_mouse_hold) != 0;
	Size2 win = get_window_size();
	if (active) {
		if (!g_cursor_on) {
			g_cursor_on = true;
			if (g_cx < 0) {
				g_cx = win.x / 2;
				g_cy = win.y / 2;
			}
			Ref<InputEventMouseMotion> mm;
			mm.instance();
			mm->set_position(Point2(g_cx, g_cy));
			mm->set_global_position(Point2(g_cx, g_cy));
			input->parse_input_event(mm);
		}
		g_sticky |= now & (k_mouse_hold | dpad | k_mouse_left | k_mouse_right);
		int dx = ((now >> JK_RIGHT) & 1) - ((now >> JK_LEFT) & 1);
		int dy = ((now >> JK_DOWN) & 1) - ((now >> JK_UP) & 1);
		if (dx || dy) {
			g_cursor_held += dt;
			float f = g_cursor_held / 0.6f;
			float speed = 90.0f + (k_mouse_speed - 90.0f) * (f > 1 ? 1 : f);
			float step = speed * dt;
			if (dx && dy) step *= 0.7071f;
			float nx = CLAMP(g_cx + dx * step, 0, win.x - 1), ny = CLAMP(g_cy + dy * step, 0, win.y - 1);
			if (nx != g_cx || ny != g_cy) {
				Ref<InputEventMouseMotion> mm;
				mm.instance();
				mm->set_position(Point2(nx, ny));
				mm->set_global_position(Point2(nx, ny));
				mm->set_relative(Vector2(nx - g_cx, ny - g_cy));
				mm->set_button_mask(g_cursor_btn);
				g_cx = nx;
				g_cy = ny;
				input->parse_input_event(mm);
			}
		} else {
			g_cursor_held = 0;
		}
		unsigned int want = ((now & k_mouse_left) ? 1 : 0) | ((now & k_mouse_right) ? 2 : 0);
		for (int b = 0; b < 2; b++) {
			unsigned int bit = 1u << b;
			if ((want ^ g_cursor_btn) & bit) {
				g_cursor_btn = (g_cursor_btn & ~bit) | (want & bit);
				Ref<InputEventMouseButton> mb;
				mb.instance();
				mb->set_position(Point2(g_cx, g_cy));
				mb->set_global_position(Point2(g_cx, g_cy));
				mb->set_button_index(b + 1);
				mb->set_pressed((want & bit) != 0);
				mb->set_button_mask(g_cursor_btn);
				input->parse_input_event(mb);
			}
		}
	} else if (g_cursor_on) {
		for (int b = 0; b < 2; b++) {
			unsigned int bit = 1u << b;
			if (g_cursor_btn & bit) {
				g_cursor_btn &= ~bit;
				Ref<InputEventMouseButton> mb;
				mb.instance();
				mb->set_position(Point2(g_cx, g_cy));
				mb->set_global_position(Point2(g_cx, g_cy));
				mb->set_button_index(b + 1);
				mb->set_pressed(false);
				mb->set_button_mask(g_cursor_btn);
				input->parse_input_event(mb);
			}
		}
		g_cursor_on = false;
		g_cursor_held = 0;
	}
	g_sticky &= now;
	return now & ~g_sticky;
}

// the pointer is drawn into the frame just for the time of the hand-over (the renderer keeps its frame between draws)
static const char *k_arrow[16] = {
	"X          ", "XX         ", "XoX        ", "XooX       ", "XoooX      ", "XooooX     ", "XoooooX    ", "XooooooX   ",
	"XoooooooX  ", "XooooooooX ", "XoooooXXXXX", "XooXooX    ", "XoX XooX   ", "XX  XooX   ", "X    XooX  ", "     XXX   "
};
static uint16_t g_under[16 * 11];
static int g_under_x, g_under_y;

void OS_SF3500::_cursor_draw(uint16_t *fb, int w, int h) {
	g_under_x = (int)(g_cx * w / get_window_size().x);
	g_under_y = (int)(g_cy * h / get_window_size().y);
	for (int y = 0; y < 16; y++) {
		for (int x = 0; x < 11; x++) {
			int px = g_under_x + x, py = g_under_y + y;
			if (px >= w || py >= h) continue;
			g_under[y * 11 + x] = fb[py * w + px];
			char c = k_arrow[y][x];
			if (c == 'X') fb[py * w + px] = 0x0000;
			else if (c == 'o') fb[py * w + px] = 0xFFFF;
		}
	}
}

void OS_SF3500::_cursor_restore(uint16_t *fb, int w, int h) {
	for (int y = 0; y < 16; y++) {
		for (int x = 0; x < 11; x++) {
			int px = g_under_x + x, py = g_under_y + y;
			if (px >= w || py >= h) continue;
			if (k_arrow[y][x] != ' ') fb[py * w + px] = g_under[y * 11 + x];
		}
	}
}

void OS_SF3500::_apply_pad(unsigned int now) {

	if (capture_enabled) {
		bool combo = (now & (1u << JK_L1)) && (now & (1u << JK_R1));
		if (combo && !capture_prev_combo) _capture_begin();
		capture_prev_combo = combo;
	}
	now = _mouse_filter(now);
	unsigned int changed = now ^ pad_prev;
	if (!changed) return;
	for (unsigned i = 0; i < sizeof(k_pad_map) / sizeof(k_pad_map[0]); i++) {
		unsigned bit = 1u << k_pad_map[i].jk;
		if ((changed & bit) && !(k_keyed_buttons & bit)) {
			input->joy_button(0, k_pad_map[i].joy, (now & bit) != 0);
		}
	}
	for (int i = 0; i < k_key_count; i++) {
		// Several buttons may send the same key. The key is down while any of them is held: pressing a second button
		// does not press it again (a title screen's "press any key" would run twice), letting go of one does not release it.
		bool first = true, was = false, is = false;
		for (int j = 0; j < k_key_count; j++) {
			if (k_keys[j].scancode != k_keys[i].scancode) continue;
			if (j < i) first = false;
			was = was || (pad_prev & k_keys[j].mask) == k_keys[j].mask;
			is = is || (now & k_keys[j].mask) == k_keys[j].mask;
		}
		if (!first || was == is) continue;
		Ref<InputEventKey> ev;
		ev.instance();
		ev->set_scancode(k_keys[i].scancode);
#if VERSION_MAJOR == 3 && VERSION_MINOR >= 4
		ev->set_physical_scancode(k_keys[i].scancode);
#endif
		ev->set_pressed(is);
		input->parse_input_event(ev);
	}
	pad_prev = now;
}

// PT_PAD="ms:mask,frame:mask,..." (mask = bits of JK_*), for runs without a device
void OS_SF3500::_scripted_pad() {

	static Vector<String> parts;
	static bool parsed = false;
	if (!parsed) {
		parsed = true;
		parts = get_environment("PT_PAD").split(",");
	}
	static unsigned int script_now = 0; // the scripted state itself (pad_prev holds what the game was shown)
	unsigned int now = script_now;
	for (int i = 0; i < parts.size(); i++) {
		Vector<String> kv = parts[i].split(":");
		if (kv.size() == 2 && (uint64_t)kv[0].to_int() <= get_ticks_msec() && (uint64_t)kv[0].to_int() > last_script_ms) {
			now = (unsigned int)kv[1].hex_to_int(false);
		}
	}
	last_script_ms = get_ticks_msec();
	script_now = now;
	if ((now & (1u << JK_SELECT)) && (now & (1u << JK_START))) {
		force_quit = true;
		return;
	}
	_apply_pad(now);
}


// PT_TESTSCENE=res://x.tscn: change to this scene after PT_TESTSCENE_AFTER ms (default 2000), to reach a stage directly.
static void _apply_scene_hook() {
	SceneTree *st = Object::cast_to<SceneTree>(OS::get_singleton()->get_main_loop());
	if (!st) return;
	String path = OS::get_singleton()->get_environment("PT_TESTSCENE");
	Error err = st->change_scene(path);
	fprintf(stderr, "pt: scene hook: %s (err %d)\n", path.utf8().get_data(), (int)err);
}

// Developer hook (host / QEMU tests only): PT_TESTLEVEL=N jumps to level N of the game, PT_TESTTEAM=cyan,ogre adds
// party members, so placement and combat can be reached without playing through the story.

static void _apply_test_hook() {
	SceneTree *st = Object::cast_to<SceneTree>(OS::get_singleton()->get_main_loop());
	if (!st || !st->get_root()) return;
	Node *g = st->get_root()->get_node_or_null(NodePath("Game"));
	if (!g) return;
	OS *o = OS::get_singleton();
	if (o->has_environment("PT_TESTLEVEL")) g->set("level", o->get_environment("PT_TESTLEVEL").to_int());
	if (o->has_environment("PT_TESTTEAM")) {
		Array team = g->get("team");
		Vector<String> names = o->get_environment("PT_TESTTEAM").split(",");
		for (int i = 0; i < names.size(); i++) {
			RES r = ResourceLoader::load("res://resources/" + names[i] + ".tres");
			if (r.is_valid()) {
				r->set("control", 0);
				team.push_back(r);
			}
		}
		g->set("team", team);
	}
	fprintf(stderr, "pt: test hook applied (level %d, team size %d)\n", (int)g->get("level"), (int)Array(g->get("team")).size());
}

// PT_TESTGUI=team: once the world scene exists, open the team select panel (placement) directly.
static bool _apply_gui_hook() {
	SceneTree *st = Object::cast_to<SceneTree>(OS::get_singleton()->get_main_loop());
	if (!st || !st->get_root()) return false;
	Node *gui = st->get_root()->get_node_or_null(NodePath("World/gui"));
	Node *g = st->get_root()->get_node_or_null(NodePath("Game"));
	if (!gui || !g) return false;
	if (OS::get_singleton()->get_environment("PT_TESTGUI") == "team") {
		Variant team = g->get("team");
		const Variant *args[1] = { &team };
		Variant::CallError ce;
		gui->call("team_select", args, 1, ce);
		fprintf(stderr, "pt: gui hook: team_select called (err %d)\n", (int)ce.error);
	}
	if (OS::get_singleton()->get_environment("PT_TESTGUI") == "battle") {
		Node *world = st->get_root()->get_node_or_null(NodePath("World"));
		if (!world) return false;
		Dictionary cur = world->get("current");
		Array players = cur[0];
		Array ais = cur[1];
		if (players.size() == 0 || ais.size() == 0) return false;
		Variant a = players[0], b = ais[0];
		const Variant *args[2] = { &a, &b };
		Variant::CallError ce;
		gui->call("battle", args, 2, ce);
		fprintf(stderr, "pt: gui hook: battle called (err %d, %d players, %d enemies)\n", (int)ce.error, (int)players.size(), (int)ais.size());
	}
	return true;
}

// running totals kept by main.cpp (patches/speed-edits.patch)
extern uint64_t pt_time_physics, pt_time_idle, pt_time_draw;
extern uint32_t pt_physics_steps_done;
extern uint64_t pt_time_p_scene, pt_time_p_step, pt_time_p_msgs;

void OS_SF3500::run() {

	force_quit = false;

	if (!main_loop)
		return;

	pt_node_overrides_start(Object::cast_to<SceneTree>(main_loop));
	main_loop->init();
	pt_mark("first scene ready");

	driver_sf3500.start();
	bool startup_reported = false;

	uint64_t perf_t0 = get_ticks_usec();
	uint64_t it_sum = 0, it_max = 0, pres_sum = 0, pres_max = 0;
	uint32_t its = 0, pres = 0;
	g_present_us = 0;
	g_presents = 0;
	g_present_max_us = 0;

	uint64_t sp_physics = pt_time_physics, sp_idle = pt_time_idle, sp_draw = pt_time_draw;
	uint32_t sp_steps = pt_physics_steps_done;
	uint64_t sp_p_scene = pt_time_p_scene, sp_p_step = pt_time_p_step, sp_p_msgs = pt_time_p_msgs;
	uint64_t worst = 0, worst_physics = 0, worst_idle = 0, worst_draw = 0;

	while (!force_quit) {

		_poll_pad();
#if VERSION_MAJOR == 3 && VERSION_MINOR >= 5
		input->flush_buffered_events(); // 3.5 queues input events until the platform releases them
#endif

		if (!scene_hook_done && has_environment("PT_TESTSCENE") && get_ticks_msec() > (uint64_t)(has_environment("PT_TESTSCENE_AFTER") ? get_environment("PT_TESTSCENE_AFTER").to_int() : 2000)) {
			scene_hook_done = true;
			_apply_scene_hook();
		}

		if (!test_hook_done && get_ticks_msec() > 1200 && (has_environment("PT_TESTLEVEL") || has_environment("PT_TESTTEAM"))) {
			test_hook_done = true;
			_apply_test_hook();
		}

		if (!gui_hook_done && has_environment("PT_TESTGUI") && get_ticks_msec() > gui_hook_after_ms) {
			if (_apply_gui_hook()) gui_hook_done = true;
		}

		uint64_t before_physics = pt_time_physics, before_idle = pt_time_idle, before_draw = pt_time_draw;
		uint64_t a = get_ticks_usec();
		if (Main::iteration())
			break;
		uint64_t d = get_ticks_usec() - a;
		if (d > worst) {
			worst = d;
			worst_physics = pt_time_physics - before_physics;
			worst_idle = pt_time_idle - before_idle;
			worst_draw = pt_time_draw - before_draw;
		}
		it_sum += d;
		if (d > it_max) it_max = d;
		its++;

		frame_count++;
		if (!startup_reported && frame_count >= 3) {
			startup_reported = true;
			pt_mark("third frame done");
			pt_profile_report("start-up");
		}

		uint64_t now = get_ticks_usec();
		if (perf_enabled && now - perf_t0 >= 1000000) {
			uint64_t r_us, b_us;
			uint32_t rn, bn;
			RasterizerSW::take_perf(r_us, rn, b_us, bn);
			fprintf(stderr, "pt: perf %u it/s (avg %llu max %llu us incl. sleep) | drawn %u: render %llu us/frame, blit %llu us/frame, present %llu us/frame (max %llu)\n",
					its, (unsigned long long)(its ? it_sum / its : 0), (unsigned long long)it_max, g_presents,
					(unsigned long long)(rn ? r_us / rn : 0), (unsigned long long)(bn ? b_us / bn : 0),
					(unsigned long long)(g_presents ? g_present_us / g_presents : 0), (unsigned long long)g_present_max_us);
			// where the time of a frame goes; "scripts" is the per-frame part of the game logic
			if (its) {
				fprintf(stderr, "pt: split us/frame: physics %llu (%.1f steps) scripts %llu draw %llu | longest %llu ms: physics %llu scripts %llu draw %llu\n",
						(unsigned long long)((pt_time_physics - sp_physics) / its), (double)(pt_physics_steps_done - sp_steps) / its,
						(unsigned long long)((pt_time_idle - sp_idle - (pt_time_draw - sp_draw)) / its), (unsigned long long)((pt_time_draw - sp_draw) / its),
						(unsigned long long)(worst / 1000), (unsigned long long)(worst_physics / 1000),
						(unsigned long long)((worst_idle - worst_draw) / 1000), (unsigned long long)(worst_draw / 1000));
			}
			if (its && pt_physics_steps_done > sp_steps) {
				// per step, not per frame: scene = the scripts' _physics_process, signals and timers; step = the physics server; queued = deferred calls
				uint64_t n = pt_physics_steps_done - sp_steps;
				fprintf(stderr, "pt: physics us/step (%llu steps): scene %llu step %llu queued %llu\n", (unsigned long long)n,
						(unsigned long long)((pt_time_p_scene - sp_p_scene) / n), (unsigned long long)((pt_time_p_step - sp_p_step) / n),
						(unsigned long long)((pt_time_p_msgs - sp_p_msgs) / n));
			}
			sp_p_scene = pt_time_p_scene;
			sp_p_step = pt_time_p_step;
			sp_p_msgs = pt_time_p_msgs;
			sp_physics = pt_time_physics;
			sp_idle = pt_time_idle;
			sp_draw = pt_time_draw;
			sp_steps = pt_physics_steps_done;
			worst = 0;
			if (hwaudio_active()) {
				uint32_t ch, un, dr, fi;
				uint64_t av, mx;
				AudioDriverSF3500::take_stats(ch, av, mx, un, dr, fi);
				fprintf(stderr, "pt: audio %u chunks/s, mix %llu us avg %llu max per 10 ms chunk, ring fill %u frames, underruns %u dropped %u (totals), peak %u of 32767\n", ch, (unsigned long long)av, (unsigned long long)mx, fi, un, dr, pt_audio_peak);
				pt_audio_peak = 0;
			}
			it_sum = it_max = 0;
			its = 0;
			g_present_us = g_present_max_us = 0;
			g_presents = 0;
			perf_t0 = now;
		}
	};

	pt_profile_report("play");
	pt_node_overrides_finish();
	main_loop->finish();
}

String OS_SF3500::get_config_path() const {

	if (has_environment("XDG_CONFIG_HOME")) {
		return get_environment("XDG_CONFIG_HOME");
	} else if (has_environment("HOME")) {
		return get_environment("HOME").plus_file(".config");
	} else {
		return ".";
	}
}

String OS_SF3500::get_data_path() const {

	if (has_environment("XDG_DATA_HOME")) {
		return get_environment("XDG_DATA_HOME");
	} else if (has_environment("HOME")) {
		return get_environment("HOME").plus_file(".local/share");
	} else {
		return get_config_path();
	}
}

String OS_SF3500::get_cache_path() const {

	if (has_environment("XDG_CACHE_HOME")) {
		return get_environment("XDG_CACHE_HOME");
	} else if (has_environment("HOME")) {
		return get_environment("HOME").plus_file(".cache");
	} else {
		return get_config_path();
	}
}

String OS_SF3500::get_system_dir(SystemDir p_dir, bool p_shared_storage) const {
	return ".";
}

OS_SF3500::OS_SF3500() {

	grab = false;
	force_quit = false;
	pad_prev = 0;
	frame_count = 0;
	last_script_ms = 0;
	perf_enabled = false;
	test_hook_done = false;
	scene_hook_done = false;
	capture_enabled = false;
	capture_prev_combo = false;
	capture_left = capture_taken = capture_max = 0;
	capture_buf = NULL;
	capture_w = capture_h = 0;
	gui_hook_done = false;
	gui_hook_after_ms = has_environment("PT_TESTGUI_AFTER") ? get_environment("PT_TESTGUI_AFTER").to_int() : 6000;
	AudioDriverManager::add_driver(&driver_sf3500);
}
