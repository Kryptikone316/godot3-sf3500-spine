/* Settings screen shown before the game starts: (display mode,) (effects,) sound, start/exit.
 * What is specific to a game comes from game.ini next to the program; the player's choices are kept in settings.ini
 * (both plain key=value lines, hand-editable). The result is passed on in the environment the engine reads
 * (PT_FRAME, PT_NOAUDIO, PT_MEDIUM, PT_LIGHT). */
#ifndef LAUNCHER_MENU_H
#define LAUNCHER_MENU_H

/* p_pck: the game file about to be started. Returns 1 to start the game, 0 to leave without starting it. Only applies
 * game.ini and returns 1 when there is no device display driver (desktop and QEMU runs), when PT_NOMENU is set, or when
 * settings.ini says show_menu=no and SELECT is not held. */
int pt_launcher_menu(const char *p_pck);

#endif
