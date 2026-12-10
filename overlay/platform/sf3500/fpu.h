/* Round tiny numbers to zero. A fading sound, or a body coming to rest, otherwise ends up in "denormal" values, which
 * this MIPS FPU hands to the kernel to compute in software, hundreds of times slower. Applies to the calling thread. */
#ifndef SF3500_FPU_H
#define SF3500_FPU_H

static inline void pt_flush_denormals(void) {
#if defined(__mips_hard_float)
	unsigned int fcsr;
	__asm__ __volatile__("cfc1 %0, $31" : "=r"(fcsr));
	fcsr |= 1u << 24; // FS
	__asm__ __volatile__("ctc1 %0, $31" : : "r"(fcsr));
#endif
}

#endif
