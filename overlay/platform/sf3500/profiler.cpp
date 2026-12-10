#include "profiler.h"

#include <link.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define SLOT_BITS 14
#define SLOTS (1 << SLOT_BITS)

static uintptr_t s_pc[SLOTS];
#define COLS 7
static uint32_t s_count[SLOTS][COLS]; // main thread, other threads, then the main thread's share while in each physics phase 1..5 (see pt_phase in main.cpp)
volatile int pt_phase = 0;
static uint32_t s_total[2], s_lost;
static long s_main_tid;
static bool s_on = false;

static void _sample(int, siginfo_t *, void *p_ctx) {
	ucontext_t *uc = (ucontext_t *)p_ctx;
#if defined(__mips__)
	uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
#elif defined(__x86_64__)
	uintptr_t pc = (uintptr_t)uc->uc_mcontext.gregs[16]; // REG_RIP
#else
	uintptr_t pc = 0;
#endif
	if (!pc) return;
	int other = syscall(SYS_gettid) != s_main_tid;
	s_total[other]++;
	uint32_t at = ((uint32_t)(pc >> 2) * 2654435761u) >> (32 - SLOT_BITS);
	for (int probe = 0; probe < 32; probe++) {
		uint32_t i = (at + probe) & (SLOTS - 1);
		if (s_pc[i] == pc || !s_pc[i]) {
			s_pc[i] = pc;
			s_count[i][other]++;
			if (!other && pt_phase >= 1 && pt_phase <= 5) s_count[i][1 + pt_phase]++;
			return;
		}
	}
	s_lost++;
}

void pt_mark(const char *p_what) {
	static double first = -1;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	double now = ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
	if (first < 0) first = now;
	fprintf(stderr, "pt: t=%.0f ms %s\n", now - first, p_what);
}

void pt_profile_start(void) {
	if (!getenv("PT_PROFILE")) return;
	s_on = true;
	s_main_tid = syscall(SYS_gettid);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = _sample;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigaction(SIGPROF, &sa, NULL);
	struct itimerval it;
	it.it_interval.tv_sec = 0;
	it.it_interval.tv_usec = getenv("PT_PROFILE_US") ? atoi(getenv("PT_PROFILE_US")) : 10000; // a shorter run (emulator) wants more samples
	it.it_value = it.it_interval;
	setitimer(ITIMER_PROF, &it, NULL);
}

/* which loaded file an address belongs to */
struct Module {
	uintptr_t start, end, base;
	char name[48];
};
static Module s_modules[64];
static int s_module_count;

static int _module_cb(struct dl_phdr_info *info, size_t, void *) {
	for (int i = 0; i < info->dlpi_phnum && s_module_count < 64; i++) {
		if (info->dlpi_phdr[i].p_type != PT_LOAD || !(info->dlpi_phdr[i].p_flags & PF_X)) continue;
		Module &m = s_modules[s_module_count++];
		m.base = info->dlpi_addr;
		m.start = info->dlpi_addr + info->dlpi_phdr[i].p_vaddr;
		m.end = m.start + info->dlpi_phdr[i].p_memsz;
		const char *n = info->dlpi_name && info->dlpi_name[0] ? info->dlpi_name : "program";
		const char *slash = strrchr(n, '/');
		snprintf(m.name, sizeof(m.name), "%s", slash ? slash + 1 : n);
	}
	return 0;
}

static int _by_count(const void *a, const void *b) {
	int i = *(const int *)a, j = *(const int *)b;
	long x = (long)s_count[i][0] + s_count[i][1], y = (long)s_count[j][0] + s_count[j][1];
	return x < y ? 1 : (x > y ? -1 : 0);
}

void pt_profile_report(const char *p_phase) {
	if (!s_on) return;
	sigset_t block, old;
	sigemptyset(&block);
	sigaddset(&block, SIGPROF);
	sigprocmask(SIG_BLOCK, &block, &old);

	s_module_count = 0;
	dl_iterate_phdr(_module_cb, NULL);
	static int order[SLOTS];
	int n = 0;
	for (int i = 0; i < SLOTS; i++)
		if (s_pc[i]) order[n++] = i;
	qsort(order, n, sizeof(int), _by_count);
	fprintf(stderr, "pt: prof %s: %u samples main thread, %u other threads, %u not stored, %d places\n", p_phase, s_total[0], s_total[1], s_lost, n);
	for (int k = 0; k < n; k++) {
		int i = order[k];
		const char *name = "?";
		uintptr_t offset = s_pc[i];
		for (int m = 0; m < s_module_count; m++) {
			if (s_pc[i] >= s_modules[m].start && s_pc[i] < s_modules[m].end) {
				name = s_modules[m].name;
				offset = s_pc[i] - s_modules[m].base;
				break;
			}
		}
		fprintf(stderr, "pt: pc %s %lx %u %u %u %u %u %u %u\n", name, (unsigned long)offset, s_count[i][0], s_count[i][1], s_count[i][2], s_count[i][3], s_count[i][4], s_count[i][5], s_count[i][6]);
	}
	memset(s_pc, 0, sizeof(s_pc));
	memset(s_count, 0, sizeof(s_count));
	s_total[0] = s_total[1] = s_lost = 0;
	sigprocmask(SIG_SETMASK, &old, NULL);
}
