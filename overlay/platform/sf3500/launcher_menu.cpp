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
	int effects; // 0 = full, 1 = also read medium.ini, 2 = also read light.ini (each offered when its file exists)
};

enum { FX_FULL, FX_MEDIUM, FX_LIGHT, FX_COUNT };

static int fx_from_name(const char *val) {
	return !strcmp(val, "light") ? FX_LIGHT : !strcmp(val, "medium") ? FX_MEDIUM : FX_FULL;
}

/* game.ini: what the screen shows and how this game wants its frame.
 *   title=DIVER DOWN            shown at the top
 *   frame=384x216               frame handed to the display driver (default 640x480, the game at an exact zoom)
 *   fast_frame=256x144          set this to offer "Display: Fast / Sharp"; Fast uses this frame, Sharp uses "frame"
 *   help=A: jump   B: dive      a line of help on the screen (up to 3 of them)
 *   light_help=...              explains "Effects: Light" (the option appears when light.ini exists)
 *   medium_help=...             explains "Effects: Medium" (the option appears when medium.ini exists)
 *   default_effects=medium      the level a new install starts on (full, medium or light; default full; used only if that level's file exists)
 *   color_bg / color_panel / color_text / color_dim / color_hi = RRGGBB */
struct Game {
	char title[40];
	char frame[16];
	char fast_frame[16];
	char help[3][48];
	int helps;
	char light_help[48];
	char medium_help[48];
	int has_light;
	int has_medium;
	int default_fx; // FX_*, what settings.ini starts as
};

static unsigned short rgb565(unsigned int c) {
	return (unsigned short)((((c >> 16) & 255) >> 3) << 11 | (((c >> 8) & 255) >> 2) << 5 | ((c & 255) >> 3));
}

static unsigned short COL_BG, COL_PANEL, COL_TEXT, COL_DIM, COL_HI;

static void load_game(Game &g) {
	memset(&g, 0, sizeof(g));
	snprintf(g.title, sizeof(g.title), "GAME");
	COL_BG = rgb565(0x1b1f2e);
	COL_PANEL = rgb565(0x141724);
	COL_TEXT = rgb565(0xf0f0f0);
	COL_DIM = rgb565(0x7a8096);
	COL_HI = rgb565(0xa6e05a);
	g.has_light = access("light.ini", R_OK) == 0;
	g.has_medium = access("medium.ini", R_OK) == 0;
	FILE *f = fopen("game.ini", "r");
	if (!f) return;
	char line[160];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		char *eq = strchr(line, '=');
		if (line[0] == '#' || !eq) continue;
		*eq = 0;
		const char *key = line, *val = eq + 1;
		unsigned int c = (unsigned int)strtoul(val, NULL, 16);
		if (!strcmp(key, "title")) snprintf(g.title, sizeof(g.title), "%s", val);
		else if (!strcmp(key, "frame")) snprintf(g.frame, sizeof(g.frame), "%s", val);
		else if (!strcmp(key, "fast_frame")) snprintf(g.fast_frame, sizeof(g.fast_frame), "%s", val);
		else if (!strcmp(key, "help") && g.helps < 3) snprintf(g.help[g.helps++], sizeof(g.help[0]), "%s", val);
		else if (!strcmp(key, "light_help")) snprintf(g.light_help, sizeof(g.light_help), "%s", val);
		else if (!strcmp(key, "default_effects")) g.default_fx = fx_from_name(val);
		else if (!strcmp(key, "medium_help")) snprintf(g.medium_help, sizeof(g.medium_help), "%s", val);
		else if (!strcmp(key, "color_bg")) COL_BG = rgb565(c);
		else if (!strcmp(key, "color_panel")) COL_PANEL = rgb565(c);
		else if (!strcmp(key, "color_text")) COL_TEXT = rgb565(c);
		else if (!strcmp(key, "color_dim")) COL_DIM = rgb565(c);
		else if (!strcmp(key, "color_hi")) COL_HI = rgb565(c);
	}
	fclose(f);
}

static bool fx_offered(const Game &g, int fx);

static void load_settings(Settings &s, const Game &g) {
	s.display_fast = 1;
	s.sound_on = 1;
	s.show_menu = 1;
	s.effects = fx_offered(g, g.default_fx) ? g.default_fx : FX_FULL;
	FILE *f = fopen(SETTINGS_FILE, "r");
	if (!f) return;
	char line[160];
	while (fgets(line, sizeof(line), f)) {
		if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
		char key[48], val[48];
		if (sscanf(line, " %47[^= \t] = %47s", key, val) != 2) continue;
		if (!strcmp(key, "display")) s.display_fast = strcmp(val, "sharp") != 0;
		else if (!strcmp(key, "sound")) s.sound_on = strcmp(val, "off") != 0 && strcmp(val, "no") != 0;
		else if (!strcmp(key, "effects")) s.effects = fx_from_name(val);
		else if (!strcmp(key, "show_menu")) s.show_menu = strcmp(val, "no") != 0 && strcmp(val, "off") != 0 && strcmp(val, "0") != 0;
	}
	fclose(f);
}

static const char *fx_name(int fx) {
	return fx == FX_LIGHT ? "light" : fx == FX_MEDIUM ? "medium" : "full";
}

static bool fx_offered(const Game &g, int fx) {
	return fx == FX_FULL || (fx == FX_MEDIUM && g.has_medium) || (fx == FX_LIGHT && g.has_light);
}

/* the next level that has its file, going round: Full, Medium, Light, Full... */
static int fx_next(const Game &g, int fx) {
	do fx = (fx + 1) % FX_COUNT;
	while (!fx_offered(g, fx));
	return fx;
}

static void save_settings(const Settings &s, const Game &g) {
	FILE *f = fopen(SETTINGS_FILE, "w");
	if (!f) return;
	fprintf(f, "# %s settings. Changed on the screen shown before the game starts; editing this file by hand works too.\n", g.title);
	if (g.fast_frame[0]) {
		fprintf(f, "# display: fast = small frame scaled up by the display hardware (lighter, slightly soft edges)\n");
		fprintf(f, "#          sharp = exact pixel zoom (a little heavier)\n");
		fprintf(f, "display=%s\n", s.display_fast ? "fast" : "sharp");
	}
	if (g.has_light || g.has_medium) {
		fprintf(f, "# effects: full = as the game makes them");
		if (g.has_medium) fprintf(f, "; medium = the changes in medium.ini (a little faster)");
		if (g.has_light) fprintf(f, "; light = the changes in light.ini (fastest)");
		fprintf(f, "\n");
		fprintf(f, "effects=%s\n", fx_name(s.effects));
	}
	fprintf(f, "# sound: on or off (off does not start the sound driver at all)\n");
	fprintf(f, "sound=%s\n", s.sound_on ? "on" : "off");
	fprintf(f, "# show_menu: yes = show the settings screen before every start; no = start at once\n");
	fprintf(f, "#            (hold SELECT while the game starts to get the screen back)\n");
	fprintf(f, "show_menu=%s\n", s.show_menu ? "yes" : "no");
	fclose(f);
	sync();
}

/* ---- drawing: 640x480 RGB565, colours from game.ini, 8x8 font at 2x / 3x / 4x ---- */
static unsigned short g_fb[640 * 480];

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

enum { ITEM_START, ITEM_DISPLAY, ITEM_EFFECTS, ITEM_SOUND, ITEM_EXIT, ITEM_COUNT };

static bool offered(const Game &g, int item) {
	if (item == ITEM_DISPLAY) return g.fast_frame[0] != 0;
	if (item == ITEM_EFFECTS) return g.has_light != 0 || g.has_medium != 0;
	return true;
}

static void draw_menu(const Settings &s, const Game &g, int cur, bool have_pck, const char *pck_name) {
	fill(0, 0, 640, 480, COL_BG);
	centered(36, 4, COL_TEXT, g.title);
	centered(84, 2, COL_DIM, "game settings");
	char l1[64], l2[64], l3[64];
	const char *labels[ITEM_COUNT];
	labels[ITEM_START] = "Start game";
	snprintf(l1, sizeof(l1), "Display:  %s", s.display_fast ? "Fast" : "Sharp");
	labels[ITEM_DISPLAY] = l1;
	snprintf(l3, sizeof(l3), "Effects:  %s", s.effects == FX_LIGHT ? "Light" : s.effects == FX_MEDIUM ? "Medium" : "Full");
	labels[ITEM_EFFECTS] = l3;
	snprintf(l2, sizeof(l2), "Sound:    %s", s.sound_on ? "On" : "Off");
	labels[ITEM_SOUND] = l2;
	labels[ITEM_EXIT] = "Exit";
	int rows = 0;
	for (int i = 0; i < ITEM_COUNT; i++) rows += offered(g, i);
	int step = rows > 4 ? 40 : 44;
	fill(90, 120, 460, rows * step + 24, COL_PANEL);
	int y = 140;
	for (int i = 0; i < ITEM_COUNT; i++) {
		if (!offered(g, i)) continue;
		text(140, y, 3, i == cur ? COL_TEXT : COL_DIM, labels[i]);
		if (i == cur) text(112, y, 3, COL_HI, ">");
		y += step;
	}
	if (!have_pck) {
		char msg[64];
		snprintf(msg, sizeof(msg), "put %.30s in gamedata/", pck_name);
		centered(352, 2, COL_HI, "game data not found:");
		centered(376, 2, COL_HI, msg);
	} else {
		for (int i = 0; i < g.helps; i++) centered(344 + i * 26, 2, COL_TEXT, g.help[i]);
		if (cur == ITEM_DISPLAY) centered(422, 2, COL_DIM, s.display_fast ? "Fast: small frame, lighter on CPU" : "Sharp: exact pixels, heavier");
		else if (cur == ITEM_EFFECTS && s.effects == FX_MEDIUM && g.medium_help[0]) centered(422, 2, COL_DIM, g.medium_help);
		else if (cur == ITEM_EFFECTS && s.effects == FX_LIGHT && g.light_help[0]) centered(422, 2, COL_DIM, g.light_help);
		else if (cur == ITEM_SOUND && !s.sound_on) centered(422, 2, COL_DIM, "Off: sound driver not started");
	}
	centered(452, 2, COL_DIM, "D-pad: move  A: select  START: play");
}

static void apply(const Settings &s, const Game &g) {
	const char *frame = (g.fast_frame[0] && s.display_fast) ? g.fast_frame : g.frame;
	if (!getenv("PT_FRAME") && frame[0]) setenv("PT_FRAME", frame, 1);
	if (!s.sound_on) setenv("PT_NOAUDIO", "1", 1);
	if (g.has_medium && s.effects == FX_MEDIUM) setenv("PT_MEDIUM", "1", 1);
	if (g.has_light && s.effects == FX_LIGHT) setenv("PT_LIGHT", "1", 1);
}

int pt_launcher_menu(const char *p_pck) {
	Game g;
	load_game(g);
	Settings s;
	load_settings(s, g);

	const char *slash = strrchr(p_pck, '/');
	const char *pck_name = slash ? slash + 1 : p_pck;

	/* PT_MENU_SHOT=file.ppm: draw the screen once into a picture and leave (to check the layout on a desktop) */
	if (getenv("PT_MENU_SHOT")) {
		draw_menu(s, g, ITEM_START, access(p_pck, R_OK) == 0, pck_name);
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

	if (getenv("PT_NOMENU") || hwdisp_init() != 0) { /* no device display driver: a desktop or QEMU run, nothing to ask */
		apply(s, g);
		return 1;
	}
	joykey_init();

	/* the file is created on the first run so there is something to look at and edit */
	if (access(SETTINGS_FILE, F_OK) != 0) save_settings(s, g);

	unsigned int pad = joykey_read();
	if (!s.show_menu && !(pad & (1u << JK_SELECT))) {
		apply(s, g);
		return 1;
	}

	bool have_pck = access(p_pck, R_OK) == 0;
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
			int step = 0;
			if (pressed & (1u << JK_UP)) step = ITEM_COUNT - 1;
			if (pressed & (1u << JK_DOWN)) step = 1;
			if (step) {
				do cur = (cur + step) % ITEM_COUNT;
				while (!offered(g, cur));
				dirty = true;
			}
			bool change = pressed & ((1u << JK_LEFT) | (1u << JK_RIGHT) | (1u << JK_A));
			if (change && cur == ITEM_DISPLAY) s.display_fast = !s.display_fast, dirty = true;
			else if (change && cur == ITEM_EFFECTS) s.effects = fx_next(g, s.effects), dirty = true;
			else if (change && cur == ITEM_SOUND) s.sound_on = !s.sound_on, dirty = true;
			else if ((pressed & ((1u << JK_A) | (1u << JK_START))) && cur == ITEM_START && have_pck) break;
			else if ((pressed & (1u << JK_START)) && have_pck) break;
			else if ((pressed & (1u << JK_A)) && cur == ITEM_EXIT) {
				if (memcmp(&before, &s, sizeof(s)) != 0) save_settings(s, g);
				return 0;
			}
		}
		time_t t = time(NULL);
		if (dirty || t != last_draw) {
			draw_menu(s, g, cur, have_pck, pck_name);
			hwdisp_present(g_fb, 640, 480, 640 * 2);
			dirty = false;
			last_draw = t;
		}
		usleep(16000);
	}
	if (memcmp(&before, &s, sizeof(s)) != 0) save_settings(s, g);
	apply(s, g);
	return 1;
}
