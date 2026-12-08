#include "launcher_menu.h"

#include "glue/font8x8_basic.h"
#include "glue/hwdisp.hpp"
#include "glue/joykey.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SETTINGS_FILE "settings.ini"

struct Settings {
	int display_fast; // 1 = small frame scaled by the display hardware, 0 = 640x480 frame with an exact 3x zoom
	int sound_on;
	int show_menu;
};

static void load_settings(Settings &s) {
	s.display_fast = 1;
	s.sound_on = 1;
	s.show_menu = 1;
	FILE *f = fopen(SETTINGS_FILE, "r");
	if (!f) return;
	char line[160];
	while (fgets(line, sizeof(line), f)) {
		if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
		char key[48], val[48];
		if (sscanf(line, " %47[^= \t] = %47s", key, val) != 2) continue;
		if (!strcmp(key, "display")) s.display_fast = strcmp(val, "sharp") != 0;
		else if (!strcmp(key, "sound")) s.sound_on = strcmp(val, "off") != 0 && strcmp(val, "no") != 0;
		else if (!strcmp(key, "show_menu")) s.show_menu = strcmp(val, "no") != 0 && strcmp(val, "off") != 0 && strcmp(val, "0") != 0;
	}
	fclose(f);
}

static void save_settings(const Settings &s) {
	FILE *f = fopen(SETTINGS_FILE, "w");
	if (!f) return;
	fprintf(f, "# Pocket Tactics settings. Changed on the screen shown before the game starts; editing this file by hand works too.\n");
	fprintf(f, "# display: fast = small frame scaled up by the display hardware (lighter, slightly soft edges)\n");
	fprintf(f, "#          sharp = 640x480 frame with an exact 3x zoom (pixel-exact, a little heavier)\n");
	fprintf(f, "display=%s\n", s.display_fast ? "fast" : "sharp");
	fprintf(f, "# sound: on or off (off does not start the sound driver at all)\n");
	fprintf(f, "sound=%s\n", s.sound_on ? "on" : "off");
	fprintf(f, "# show_menu: yes = show the settings screen before every start; no = start at once\n");
	fprintf(f, "#            (hold SELECT while the game starts to get the screen back)\n");
	fprintf(f, "show_menu=%s\n", s.show_menu ? "yes" : "no");
	fclose(f);
	sync();
}

/* ---- drawing: 640x480 RGB565, the game's own palette, 8x8 font at 2x / 3x ---- */
static unsigned short g_fb[640 * 480];
static const unsigned short COL_BG = (16 >> 3) << 11 | (52 >> 2) << 5 | (67 >> 3);   /* #103443 */
static const unsigned short COL_PANEL = (12 >> 3) << 11 | (40 >> 2) << 5 | (52 >> 3);
static const unsigned short COL_TEXT = (234 >> 3) << 11 | (255 >> 2) << 5 | (221 >> 3);  /* #EAFFDD */
static const unsigned short COL_DIM = (60 >> 3) << 11 | (150 >> 2) << 5 | (110 >> 3);
static const unsigned short COL_HI = (154 >> 3) << 11 | (222 >> 2) << 5 | (140 >> 3);

static void fill(int x, int y, int w, int h, unsigned short c) {
	for (int j = y; j < y + h; j++) {
		if (j < 0 || j >= 480) continue;
		for (int i = x; i < x + w; i++)
			if (i >= 0 && i < 640) g_fb[j * 640 + i] = c;
	}
}

static void text(int x, int y, int scale, unsigned short c, const char *s) {
	for (; *s; s++, x += 8 * scale) {
		const unsigned char *g = font8x8_basic[(unsigned char)*s & 127];
		for (int r = 0; r < 8; r++)
			for (int b = 0; b < 8; b++)
				if (g[r] & (1 << b)) fill(x + b * scale, y + r * scale, scale, scale, c);
	}
}

static int text_w(int scale, const char *s) {
	return (int)strlen(s) * 8 * scale;
}

static void centered(int y, int scale, unsigned short c, const char *s) {
	text((640 - text_w(scale, s)) / 2, y, scale, c, s);
}

enum { ITEM_START, ITEM_DISPLAY, ITEM_SOUND, ITEM_EXIT, ITEM_COUNT };

static void draw_menu(const Settings &s, int cur, bool have_pck) {
	fill(0, 0, 640, 480, COL_BG);
	centered(48, 4, COL_TEXT, "POCKET TACTICS");
	centered(96, 2, COL_DIM, "game settings");
	fill(110, 150, 420, 230, COL_PANEL);
	char line[64];
	const char *labels[ITEM_COUNT];
	labels[ITEM_START] = "Start game";
	snprintf(line, sizeof(line), "Display:  %s", s.display_fast ? "Fast" : "Sharp");
	static char l1[64], l2[64];
	snprintf(l1, sizeof(l1), "%s", line);
	labels[ITEM_DISPLAY] = l1;
	snprintf(l2, sizeof(l2), "Sound:    %s", s.sound_on ? "On" : "Off");
	labels[ITEM_SOUND] = l2;
	labels[ITEM_EXIT] = "Exit";
	for (int i = 0; i < ITEM_COUNT; i++) {
		int y = 175 + i * 48;
		bool dim = (i == ITEM_START && !have_pck);
		text(150, y, 3, i == cur ? COL_TEXT : COL_DIM, labels[i]);
		if (i == cur) text(122, y, 3, COL_HI, ">");
		(void)dim;
	}
	if (!have_pck) {
		centered(392, 2, COL_HI, "game data not found:");
		centered(416, 2, COL_HI, "put pocket_tactics.pck in gamedata/");
	} else if (cur == ITEM_DISPLAY) {
		centered(400, 2, COL_DIM, s.display_fast ? "Fast: small frame, lighter on CPU" : "Sharp: exact 3x pixels, heavier");
	} else if (cur == ITEM_SOUND) {
		centered(400, 2, COL_DIM, s.sound_on ? "Sound on" : "Off: sound driver not started");
	}
	centered(448, 2, COL_DIM, "D-pad: move  A: select  START: play");
}

static bool pck_present() {
	return access("gamedata/pocket_tactics.pck", R_OK) == 0 || access("gamedata/PocketTactics.pck", R_OK) == 0 ||
			access("pocket_tactics.pck", R_OK) == 0 || access("PocketTactics.pck", R_OK) == 0;
}

static void apply(const Settings &s) {
	if (!getenv("PT_FRAME") && s.display_fast) setenv("PT_FRAME", "256x144", 1);
	if (!s.sound_on) setenv("PT_NOAUDIO", "1", 1);
}

int pt_launcher_menu(void) {
	if (getenv("PT_NOMENU")) return 1;

	Settings s;
	load_settings(s);

	/* PT_MENU_SHOT=file.ppm: draw the screen once into a picture and leave (to check the layout on a desktop) */
	if (getenv("PT_MENU_SHOT")) {
		draw_menu(s, ITEM_DISPLAY, pck_present());
		FILE *f = fopen(getenv("PT_MENU_SHOT"), "wb");
		if (f) {
			fprintf(f, "P6\n640 480\n255\n");
			for (int i = 0; i < 640 * 480; i++) {
				unsigned short p = g_fb[i];
				unsigned char rgb[3] = { (unsigned char)(((p >> 11) & 31) * 255 / 31), (unsigned char)(((p >> 5) & 63) * 255 / 63), (unsigned char)((p & 31) * 255 / 31) };
				fwrite(rgb, 1, 3, f);
			}
			fclose(f);
		}
		return 0;
	}

	if (hwdisp_init() != 0) return 1; /* no device display driver: a desktop or QEMU run, nothing to ask */
	joykey_init();

	/* the file is created on the first run so there is something to look at and edit */
	if (access(SETTINGS_FILE, F_OK) != 0) save_settings(s);

	unsigned int pad = joykey_read();
	if (!s.show_menu && !(pad & (1u << JK_SELECT))) {
		apply(s);
		return 1;
	}

	bool have_pck = pck_present();
	int cur = ITEM_START;
	unsigned int prev = 0xffffffffu; /* nothing counts until every button has been let go once */
	bool armed = false;
	bool dirty = true;
	time_t last_draw = 0;
	Settings before = s;

	for (;;) {
		unsigned int now = joykey_read();
		if (!armed) {
			if (now == 0) {
				armed = true;
				prev = 0;
			}
		} else {
			unsigned int pressed = now & ~prev;
			prev = now;
			if ((now & (1u << JK_SELECT)) && (now & (1u << JK_START))) return 0; /* the usual way out */
			if (pressed & (1u << JK_UP)) cur = (cur + ITEM_COUNT - 1) % ITEM_COUNT, dirty = true;
			if (pressed & (1u << JK_DOWN)) cur = (cur + 1) % ITEM_COUNT, dirty = true;
			bool change = pressed & ((1u << JK_LEFT) | (1u << JK_RIGHT) | (1u << JK_A));
			if (change && cur == ITEM_DISPLAY) s.display_fast = !s.display_fast, dirty = true;
			else if (change && cur == ITEM_SOUND) s.sound_on = !s.sound_on, dirty = true;
			else if ((pressed & ((1u << JK_A) | (1u << JK_START))) && cur == ITEM_START && have_pck) break;
			else if ((pressed & (1u << JK_START)) && have_pck) break;
			else if ((pressed & (1u << JK_A)) && cur == ITEM_EXIT) {
				if (memcmp(&before, &s, sizeof(s)) != 0) save_settings(s);
				return 0;
			}
		}
		time_t t = time(NULL);
		if (dirty || t != last_draw) {
			draw_menu(s, cur, have_pck);
			hwdisp_present(g_fb, 640, 480, 640 * 2);
			dirty = false;
			last_draw = t;
		}
		usleep(16000);
	}
	if (memcmp(&before, &s, sizeof(s)) != 0) save_settings(s);
	apply(s);
	return 1;
}
