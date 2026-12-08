/* Settings screen shown before the game starts: display mode, sound, start/exit.
 * Reads and writes settings.ini (plain key=value lines with comments, hand-editable), then sets the environment the
 * engine reads (PT_FRAME, PT_NOAUDIO). */
#ifndef LAUNCHER_MENU_H
#define LAUNCHER_MENU_H

/* Returns 1 to start the game, 0 to leave without starting it. Does nothing (returns 1) when there is no device display
 * driver (desktop and QEMU runs), when PT_NOMENU is set, or when settings.ini says show_menu=no and SELECT is not held. */
int pt_launcher_menu(void);

#endif
