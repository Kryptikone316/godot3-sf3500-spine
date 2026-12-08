/* Audio driver for the Datafrog SF3500: Godot's mixer feeds the device's own
 * sound driver through the shared ring buffer in glue/hwaudio.cpp. Falls back
 * to a silent, paced mixer when the driver is not there (host and QEMU runs). */
#ifndef AUDIO_DRIVER_SF3500_H
#define AUDIO_DRIVER_SF3500_H

#include "core/os/mutex.h"
#include "core/os/thread.h"
#include "servers/audio_server.h"

class AudioDriverSF3500 : public AudioDriver {

	Thread thread;
	Mutex mutex;

	int32_t *samples_in;
	int16_t *samples_out;

	static void thread_func(void *p_udata);

	unsigned int chunk_frames;
	unsigned int mix_rate;

	bool hw;
	bool active;
	bool thread_exited;
	volatile bool exit_thread;

public:
	const char *get_name() const { return "SF3500"; }

	virtual Error init();
	virtual void start();
	virtual int get_mix_rate() const;
	virtual SpeakerMode get_speaker_mode() const;
	virtual void lock();
	virtual void unlock();
	virtual void finish();

	// timing since the last call (for the log): mixing cost of one 10 ms chunk
	static void take_stats(uint32_t &r_chunks, uint64_t &r_avg_us, uint64_t &r_max_us, uint32_t &r_underruns, uint32_t &r_dropped, uint32_t &r_fill);

	AudioDriverSF3500();
	~AudioDriverSF3500();
};

#endif
