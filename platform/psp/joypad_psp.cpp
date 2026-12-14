/**************************************************************************/
/*  joypad_psp.cpp                                                        */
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


#include "joypad_psp.h"

#include <pspctrl.h>

static const struct {
	unsigned int psp_mask;
	int godot_button;
} psp_button_map[] = {
	{ PSP_CTRL_CROSS, JOY_SONY_X },
	{ PSP_CTRL_CIRCLE, JOY_SONY_CIRCLE },
	{ PSP_CTRL_SQUARE, JOY_SONY_SQUARE },
	{ PSP_CTRL_TRIANGLE, JOY_SONY_TRIANGLE },
	{ PSP_CTRL_LTRIGGER, JOY_L },
	{ PSP_CTRL_RTRIGGER, JOY_R },
	{ PSP_CTRL_SELECT, JOY_SELECT },
	{ PSP_CTRL_START, JOY_START },
	{ PSP_CTRL_UP, JOY_DPAD_UP },
	{ PSP_CTRL_DOWN, JOY_DPAD_DOWN },
	{ PSP_CTRL_LEFT, JOY_DPAD_LEFT },
	{ PSP_CTRL_RIGHT, JOY_DPAD_RIGHT },
};

float JoypadPSP::_axis_value(unsigned char p_raw) {
	// 0..255, centre 128. Dead zones are left to InputMap actions.
	float v = ((int)p_raw - 128) / 127.0f;
	return CLAMP(v, -1.0f, 1.0f);
}

void JoypadPSP::process() {
	SceCtrlData pad;
	if (sceCtrlPeekBufferPositive(&pad, 1) <= 0) {
		return;
	}

	unsigned int changed = pad.Buttons ^ last_buttons;
	if (changed) {
		for (unsigned int i = 0; i < sizeof(psp_button_map) / sizeof(psp_button_map[0]); i++) {
			if (changed & psp_button_map[i].psp_mask) {
				input->joy_button(0, psp_button_map[i].godot_button, (pad.Buttons & psp_button_map[i].psp_mask) != 0);
			}
		}
		last_buttons = pad.Buttons;
	}

	const float axes[2] = { _axis_value(pad.Lx), _axis_value(pad.Ly) };
	for (int i = 0; i < 2; i++) {
		if (axes[i] != last_axis[i]) {
			input->joy_axis(0, i == 0 ? JOY_ANALOG_LX : JOY_ANALOG_LY, axes[i]);
			last_axis[i] = axes[i];
		}
	}
}

JoypadPSP::JoypadPSP(InputDefault *p_input) {
	input = p_input;
	sceCtrlSetSamplingCycle(0);
	sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
	input->joy_connection_changed(0, true, "PSP", "");
}

JoypadPSP::~JoypadPSP() {
	input->joy_connection_changed(0, false, "");
}
