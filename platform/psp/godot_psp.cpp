/**************************************************************************/
/*  godot_psp.cpp                                                         */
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

#include "main/main.h"
#include "os_psp.h"

#include <pspdebug.h>
#include <pspkernel.h>
#include <psploadexec.h>
#include <psppower.h>
#include <pspthreadman.h>

#include <stdio.h>
#include <string.h>

#ifndef PSP_MAIN_STACK_KB
#define PSP_MAIN_STACK_KB 1024
#endif
#ifndef PSP_HEAP_RESERVE_KB
#define PSP_HEAP_RESERVE_KB 1024 // thread stacks use ~0.25 MB at run time
#endif
#ifndef PSP_CPU_MHZ
#define PSP_CPU_MHZ 333
#endif

PSP_MODULE_INFO(Godot, PSP_MODULE_USER, 1, 0);
// VFPU access for the main thread; Godot runs on it.
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU);
PSP_MAIN_THREAD_STACK_SIZE_KB(PSP_MAIN_STACK_KB);
// The heap takes all free user memory except PSP_HEAP_RESERVE_KB, which is
// left for thread stacks (allocated by the kernel, not from the heap).
PSP_HEAP_SIZE_KB(-1);
PSP_HEAP_THRESHOLD_SIZE_KB(PSP_HEAP_RESERVE_KB);

// HOME -> "Exit game": ask the main loop to stop, then let main() return.
static int psp_exit_callback(int p_arg1, int p_arg2, void *p_common) {
	OS_PSP::request_exit();
	return 0;
}

static int psp_callback_thread(SceSize p_args, void *p_argp) {
	int cbid = sceKernelCreateCallback("Exit Callback", psp_exit_callback, nullptr);
	sceKernelRegisterExitCallback(cbid);
	sceKernelSleepThreadCB();
	return 0;
}

static void psp_setup_callbacks() {
	int thid = sceKernelCreateThread("godot_callbacks", psp_callback_thread, 0x11, 0x1000, PSP_THREAD_ATTR_USER, nullptr);
	if (thid >= 0) {
		sceKernelStartThread(thid, 0, nullptr);
	}
}

static void psp_set_cpu_clock(int p_mhz) {
	switch (p_mhz) {
		case 222:
			scePowerSetClockFrequency(222, 222, 111);
			break;
		case 266:
			scePowerSetClockFrequency(266, 266, 133);
			break;
		case 333:
			scePowerSetClockFrequency(333, 333, 166);
			break;
		default:
			break;
	}
}

int main(int argc, char *argv[]) {
	// newlib's stdout/stderr write each piece straight through (stderr is
	// unbuffered), so one Godot error became a dozen log lines. Buffer by line.
	setvbuf(stdout, nullptr, _IOLBF, 1024);
	setvbuf(stderr, nullptr, _IOLBF, 1024);

	psp_setup_callbacks();
	psp_set_cpu_clock(PSP_CPU_MHZ);

#ifdef PSP_DEBUG_SCREEN_ENABLED
	pspDebugScreenInit();
#endif

	// argv[0] is the EBOOT's path (e.g. ms0:/PSP/GAME/MyGame/EBOOT.PBP);
	// Godot loads <path without extension>.pck next to it.
	static char fallback_path[] = "ms0:/PSP/GAME/Godot/EBOOT.PBP";
	char *execpath = (argc > 0 && argv[0] && strlen(argv[0]) > 0) ? argv[0] : fallback_path;

	OS_PSP os;
	os.set_executable_path(execpath);

	Error err = Main::setup(execpath, argc > 0 ? argc - 1 : 0, argc > 0 ? &argv[1] : argv);
	if (err != OK) {
		OS_PSP::show_fatal_error("Main::setup() failed. Is EBOOT.pck next to EBOOT.PBP?");
		sceKernelExitGame();
		return 255;
	}

	if (Main::start()) {
		os.run();
	}
	Main::cleanup();

	int exit_code = os.get_exit_code();
	sceKernelExitGame();
	return exit_code;
}
