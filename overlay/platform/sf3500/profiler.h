/* PT_PROFILE=1: sample which code is running (on CPU time, all threads) and print the busiest places to the log.
 * tools/profsym.py turns the addresses into function names with the unstripped binary. */
#ifndef SF3500_PROFILER_H
#define SF3500_PROFILER_H

void pt_profile_start(void); // call from the main thread; does nothing without PT_PROFILE
void pt_profile_report(const char *p_phase); // prints what was collected since the last report, then starts over
void pt_mark(const char *p_what); // a time stamp line (milliseconds since the first mark)

#endif
