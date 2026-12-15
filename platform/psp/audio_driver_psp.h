/**************************************************************************/
/*  audio_driver_psp.h                                                    */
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


#ifndef AUDIO_DRIVER_PSP_H
#define AUDIO_DRIVER_PSP_H

#include "servers/audio_server.h"

#include "core/os/mutex.h"
#include "core/os/thread.h"
#include "core/safe_refcount.h"

// One sceAudio hardware channel: 16-bit stereo at 44.1 kHz (the only rate
// the regular channels play). A thread mixes a block, then blocks in
// sceAudioOutputPannedBlocking() until the hardware takes it.
class AudioDriverPSP : public AudioDriver {
	enum {
		MIX_RATE = 44100,
		CHANNELS = 2,
		BUFFER_FRAMES = 1024, // ~23 ms; must be a multiple of 64
	};

	Thread thread;
	Mutex mutex;

	int hw_channel = -1;
	int32_t *samples_in = nullptr;
	int16_t *samples_out[2] = { nullptr, nullptr };

	SafeFlag active;
	SafeFlag exit_thread;

	static void thread_func(void *p_udata);

	// Time spent mixing (audio_server_process) since the last call, for
	// the verbose PSP report: the audio thread shares the one CPU.
	static uint64_t mix_us;

public:
	static uint64_t take_mix_us() {
		uint64_t us = mix_us;
		mix_us = 0;
		return us;
	}

public:
	virtual const char *get_name() const { return "PSP"; }

	virtual Error init();
	virtual void start();
	virtual int get_mix_rate() const;
	virtual SpeakerMode get_speaker_mode() const;
	virtual void lock();
	virtual void unlock();
	virtual void finish();

	AudioDriverPSP();
	~AudioDriverPSP();
};

#endif // AUDIO_DRIVER_PSP_H
