#include "audio_driver_sf3500.h"

#include "core/os/os.h"
#include "fpu.h"
#include "glue/hwaudio.hpp"

static uint64_t g_mix_us = 0, g_mix_max = 0;
static uint32_t g_chunks = 0;
uint32_t pt_audio_peak = 0; // loudest sample sent to the device since the log last read it (0 = the game is silent)

#define SF_CHUNK HWAUDIO_CHUNK /* 480 frames = 10 ms at 48 kHz, fixed by the device driver */
#define SF_TARGET_FILL (SF_CHUNK * 6) /* keep about 60 ms queued ahead of the driver */

Error AudioDriverSF3500::init() {

	active = false;
	thread_exited = false;
	exit_thread = false;
	samples_in = NULL;
	samples_out = NULL;

	chunk_frames = SF_CHUNK;
	mix_rate = HWAUDIO_RATE;

	hw = hwaudio_init() == 0;
	if (!hw) {
		print_line("SF3500 audio: device driver not available, mixing silently");
	}

	samples_in = memnew_arr(int32_t, chunk_frames * 2);
	samples_out = memnew_arr(int16_t, chunk_frames * 2);

	thread.start(AudioDriverSF3500::thread_func, this);
	return OK;
}

void AudioDriverSF3500::thread_func(void *p_udata) {

	AudioDriverSF3500 *ad = (AudioDriverSF3500 *)p_udata;
	pt_flush_denormals();

	while (!ad->exit_thread) {

		if (!ad->active) {
			OS::get_singleton()->delay_usec(5000);
			continue;
		}

		unsigned fill = 0;
		if (ad->hw) {
			hwaudio_get_stats(NULL, NULL, &fill);
		} else {
			// no device: pace like a real one
			OS::get_singleton()->delay_usec(10000);
		}

		if (ad->hw && fill >= SF_TARGET_FILL) {
			OS::get_singleton()->delay_usec(3000);
			continue;
		}

		uint64_t t0 = OS::get_singleton()->get_ticks_usec();
		ad->lock();
		ad->audio_server_process(ad->chunk_frames, ad->samples_in);
		ad->unlock();

		if (ad->hw) {
			// Godot mixes 32-bit samples with the 16-bit signal in the top half
			for (unsigned i = 0; i < ad->chunk_frames * 2; i++) {
				int32_t v = ad->samples_in[i] >> 16;
				if (v > 32767) v = 32767;
				if (v < -32768) v = -32768;
				ad->samples_out[i] = (int16_t)v;
				uint32_t a = v < 0 ? -v : v;
				if (a > pt_audio_peak) pt_audio_peak = a;
			}
			hwaudio_write(ad->samples_out, ad->chunk_frames);
		}

		uint64_t cost = OS::get_singleton()->get_ticks_usec() - t0;
		g_mix_us += cost;
		if (cost > g_mix_max) g_mix_max = cost;
		g_chunks++;

		// This device has one slow core and the game shares it: never take more than about half of it.
		// If mixing cannot keep up, the sound breaks up but the game keeps running.
		if (cost > 0) OS::get_singleton()->delay_usec(cost > 20000 ? 20000 : cost);
	}

	ad->thread_exited = true;
}

void AudioDriverSF3500::take_stats(uint32_t &r_chunks, uint64_t &r_avg_us, uint64_t &r_max_us, uint32_t &r_underruns, uint32_t &r_dropped, uint32_t &r_fill) {
	r_chunks = g_chunks;
	r_avg_us = g_chunks ? g_mix_us / g_chunks : 0;
	r_max_us = g_mix_max;
	g_mix_us = g_mix_max = 0;
	g_chunks = 0;
	unsigned u = 0, d = 0, f = 0;
	hwaudio_get_stats(&u, &d, &f);
	r_underruns = u;
	r_dropped = d;
	r_fill = f;
}

void AudioDriverSF3500::start() {
	active = true;
}

int AudioDriverSF3500::get_mix_rate() const {
	return mix_rate;
}

AudioDriver::SpeakerMode AudioDriverSF3500::get_speaker_mode() const {
	return SPEAKER_MODE_STEREO;
}

void AudioDriverSF3500::lock() {
	mutex.lock();
}

void AudioDriverSF3500::unlock() {
	mutex.unlock();
}

void AudioDriverSF3500::finish() {

	exit_thread = true;
	thread.wait_to_finish();

	if (hw) {
		hwaudio_deinit();
		hw = false;
	}
	if (samples_in) {
		memdelete_arr(samples_in);
		samples_in = NULL;
	}
	if (samples_out) {
		memdelete_arr(samples_out);
		samples_out = NULL;
	}
}

AudioDriverSF3500::AudioDriverSF3500() {
	hw = false;
	active = false;
	samples_in = NULL;
	samples_out = NULL;
	exit_thread = false;
	thread_exited = false;
	chunk_frames = SF_CHUNK;
	mix_rate = HWAUDIO_RATE;
}

AudioDriverSF3500::~AudioDriverSF3500() {
}
