/**************************************************************************/
/*  audio_driver_psp.cpp                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/


#include "audio_driver_psp.h"

#include "core/os/os.h"

#include "core/os/memory.h"

#include <pspaudio.h>
#include <pspthreadman.h>

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

// Lower number = higher priority. The main thread runs at 0x20.
#define AUDIO_THREAD_PRIORITY 0x12

Error AudioDriverPSP::init() {
	hw_channel = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, PSP_AUDIO_SAMPLE_ALIGN(BUFFER_FRAMES), PSP_AUDIO_FORMAT_STEREO);
	ERR_FAIL_COND_V_MSG(hw_channel < 0, ERR_CANT_OPEN, "sceAudioChReserve() failed: " + itos(hw_channel) + ".");

	samples_in = memnew_arr(int32_t, BUFFER_FRAMES * CHANNELS);
	for (int i = 0; i < 2; i++) {
		// sceAudio reads the buffer by DMA: 64-byte alignment keeps it clear of
		// cache lines shared with other data.
		samples_out[i] = (int16_t *)memalign(64, BUFFER_FRAMES * CHANNELS * sizeof(int16_t));
		ERR_FAIL_COND_V(!samples_out[i], ERR_OUT_OF_MEMORY);
		memset(samples_out[i], 0, BUFFER_FRAMES * CHANNELS * sizeof(int16_t));
	}

	return OK;
}

uint64_t AudioDriverPSP::mix_us = 0;

void AudioDriverPSP::thread_func(void *p_udata) {
	AudioDriverPSP *ad = (AudioDriverPSP *)p_udata;

	sceKernelChangeThreadPriority(sceKernelGetThreadId(), AUDIO_THREAD_PRIORITY);

	int current = 0;
	while (!ad->exit_thread.is_set()) {
		int16_t *out = ad->samples_out[current];

		if (ad->active.is_set()) {
			ad->lock();
			uint64_t t0 = OS::get_singleton()->get_ticks_usec();
			ad->start_counting_ticks();
			ad->audio_server_process(BUFFER_FRAMES, ad->samples_in);
			ad->stop_counting_ticks();
			mix_us += OS::get_singleton()->get_ticks_usec() - t0;
			ad->unlock();

			for (int i = 0; i < BUFFER_FRAMES * CHANNELS; i++) {
				out[i] = ad->samples_in[i] >> 16;
			}
		} else {
			memset(out, 0, BUFFER_FRAMES * CHANNELS * sizeof(int16_t));
		}

		sceAudioOutputPannedBlocking(ad->hw_channel, PSP_AUDIO_VOLUME_MAX, PSP_AUDIO_VOLUME_MAX, out);
		current ^= 1;
	}
}

void AudioDriverPSP::start() {
	active.set();
	exit_thread.clear();
	thread.start(AudioDriverPSP::thread_func, this);
}

int AudioDriverPSP::get_mix_rate() const {
	return MIX_RATE;
}

AudioDriver::SpeakerMode AudioDriverPSP::get_speaker_mode() const {
	return SPEAKER_MODE_STEREO;
}

void AudioDriverPSP::lock() {
	mutex.lock();
}

void AudioDriverPSP::unlock() {
	mutex.unlock();
}

void AudioDriverPSP::finish() {
	exit_thread.set();
	if (thread.is_started()) {
		thread.wait_to_finish();
	}

	if (hw_channel >= 0) {
		sceAudioChRelease(hw_channel);
		hw_channel = -1;
	}

	if (samples_in) {
		memdelete_arr(samples_in);
		samples_in = nullptr;
	}
	for (int i = 0; i < 2; i++) {
		if (samples_out[i]) {
			free(samples_out[i]);
			samples_out[i] = nullptr;
		}
	}
}

AudioDriverPSP::AudioDriverPSP() {
}

AudioDriverPSP::~AudioDriverPSP() {
}
