/*************************************************************************/
/*  godot_server.cpp                                                     */
/*************************************************************************/
/*                       This file is part of:                           */
/*                           GODOT ENGINE                                */
/*                      https://godotengine.org                          */
/*************************************************************************/
/* Copyright (c) 2007-2021 Juan Linietsky, Ariel Manzur.                 */
/* Copyright (c) 2014-2021 Godot Engine contributors (cf. AUTHORS.md).   */
/*                                                                       */
/* Permission is hereby granted, free of charge, to any person obtaining */
/* a copy of this software and associated documentation files (the       */
/* "Software"), to deal in the Software without restriction, including   */
/* without limitation the rights to use, copy, modify, merge, publish,   */
/* distribute, sublicense, and/or sell copies of the Software, and to    */
/* permit persons to whom the Software is furnished to do so, subject to */
/* the following conditions:                                             */
/*                                                                       */
/* The above copyright notice and this permission notice shall be        */
/* included in all copies or substantial portions of the Software.       */
/*                                                                       */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,       */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF    */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.*/
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY  */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,  */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE     */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                */
/*************************************************************************/

#include "main/main.h"
#include "launcher_menu.h"
#include "os_sf3500.h"

#include <fcntl.h>
#include <stdio.h>

// Crash report for the device (no debugger there): where it faulted, a backtrace and the memory map, on stderr.
#include <execinfo.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <ucontext.h>

static void _crash(int sig, siginfo_t *si, void *ctx) {
	char buf[256];
	ucontext_t *uc = (ucontext_t *)ctx;
	int n = snprintf(buf, sizeof(buf), "\npt: CRASH signal %d code %d fault addr %p pc %p ra %p\n", sig, si->si_code, si->si_addr,
#if defined(__mips__)
			(void *)(long)uc->uc_mcontext.pc, (void *)(long)uc->uc_mcontext.gregs[31]
#else
			(void *)0, (void *)0
#endif
	);
	write(2, buf, n);
	void *bt[40];
	int c = backtrace(bt, 40);
	backtrace_symbols_fd(bt, c, 2);
	int fd = open("/proc/self/maps", O_RDONLY);
	if (fd >= 0) {
		char m[4096];
		ssize_t r = read(fd, m, sizeof(m));
		if (r > 0) write(2, m, r);
		close(fd);
	}
	_exit(139);
}

int main(int argc, char *argv[]) {

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = _crash;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGFPE, &sa, NULL);

	setvbuf(stdout, NULL, _IOLBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);

	// On the device a settings screen (display mode, sound) comes first when a game file is being started.
	bool launching = false;
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--main-pack")) launching = true;
	if (launching && !pt_launcher_menu()) return 0;

	OS_SF3500 os;

	Error err = Main::setup(argv[0], argc - 1, &argv[1]);
	if (err != OK)
		return 255;

	if (Main::start())
		os.run(); // it is actually the OS that decides how to run
	Main::cleanup();

	return os.get_exit_code();
}
