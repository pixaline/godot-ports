/**************************************************************************/
/*  context_gl_windows.cpp                                                */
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

#if defined(OPENGL_ENABLED) || defined(GLES_ENABLED)

// Author: Juan Linietsky <reduzio@gmail.com>, (C) 2008

#include "context_gl_windows.h"
#include "windows_compat.h"

#include "core/print_string.h"

#include <dwmapi.h>

#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092
#define WGL_CONTEXT_FLAGS_ARB 0x2094
#define WGL_CONTEXT_FORWARD_COMPATIBLE_BIT_ARB 0x00000002
#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126
#define WGL_CONTEXT_CORE_PROFILE_BIT_ARB 0x00000001

#if defined(__GNUC__)
// Workaround GCC warning from -Wcast-function-type.
#define wglGetProcAddress (void *)wglGetProcAddress
#endif

typedef HGLRC(APIENTRY *PFNWGLCREATECONTEXTATTRIBSARBPROC)(HDC, HGLRC, const int *);

void ContextGL_Windows::release_current() {
	wglMakeCurrent(hDC, NULL);
}

void ContextGL_Windows::make_current() {
	wglMakeCurrent(hDC, hRC);
}

bool ContextGL_Windows::is_offscreen_available() const {
	return hRC_offscreen != NULL;
}

void ContextGL_Windows::make_offscreen_current() {
	ERR_FAIL_COND(!wglMakeCurrent(hDC, hRC_offscreen));
}

void ContextGL_Windows::release_offscreen_current() {
	ERR_FAIL_COND(!wglMakeCurrent(hDC, NULL));
}

HDC ContextGL_Windows::get_hdc() {
	return hDC;
}

HGLRC ContextGL_Windows::get_hglrc() {
	return hRC;
}

int ContextGL_Windows::get_window_width() {
	return OS::get_singleton()->get_video_mode().width;
}

int ContextGL_Windows::get_window_height() {
	return OS::get_singleton()->get_video_mode().height;
}

bool ContextGL_Windows::should_vsync_via_compositor() {
	if (OS::get_singleton()->is_window_fullscreen() || !OS::get_singleton()->is_vsync_via_compositor_enabled()) {
		return false;
	}

	// Note: Windows Vista and later have a compositor (it can be disabled
	// before Windows 8). XP has none, which WindowsCompat reports as an error.
	BOOL dwm_enabled;
	if (SUCCEEDED(WindowsCompat::dwm_is_composition_enabled(&dwm_enabled))) {
		return dwm_enabled;
	}

	return false;
}

void ContextGL_Windows::swap_buffers() {
	SwapBuffers(hDC);

	if (use_vsync) {
		bool vsync_via_compositor_now = should_vsync_via_compositor();

		if (vsync_via_compositor_now && wglGetSwapIntervalEXT() == 0) {
			WindowsCompat::dwm_flush();
		}

		if (vsync_via_compositor_now != vsync_via_compositor) {
			// The previous frame had a different operating mode than this
			// frame. Set the 'vsync_via_compositor' member variable and the
			// OpenGL swap interval to their proper values.
			set_use_vsync(true);
		}
	}
}

void ContextGL_Windows::set_use_vsync(bool p_use) {
	vsync_via_compositor = p_use && should_vsync_via_compositor();

	if (wglSwapIntervalEXT) {
		int swap_interval = (p_use && !vsync_via_compositor) ? 1 : 0;
		wglSwapIntervalEXT(swap_interval);
	}

	use_vsync = p_use;
}

bool ContextGL_Windows::is_using_vsync() const {
	return use_vsync;
}

#define _WGL_CONTEXT_DEBUG_BIT_ARB 0x0001

static bool _pixel_format_is_accelerated(const PIXELFORMATDESCRIPTOR &p_pfd) {
	return !(p_pfd.dwFlags & PFD_GENERIC_FORMAT) || (p_pfd.dwFlags & PFD_GENERIC_ACCELERATED);
}

// ChoosePixelFormat() may return Microsoft's software format (GDI Generic,
// OpenGL 1.1) when no hardware format has every requested buffer, e.g. alpha
// or stencil at a 16-bit desktop on XP-era drivers. Prefer hardware formats.
static int _prefer_accelerated_pixel_format(HDC p_hdc, int p_chosen, const PIXELFORMATDESCRIPTOR &p_wanted) {
	PIXELFORMATDESCRIPTOR pfd;
	const int count = DescribePixelFormat(p_hdc, p_chosen, sizeof(pfd), &pfd);
	if (count == 0 || _pixel_format_is_accelerated(pfd)) {
		return p_chosen;
	}

	const DWORD required = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
	int best = p_chosen;
	int best_score = -1;
	for (int i = 1; i <= count; i++) {
		if (!DescribePixelFormat(p_hdc, i, sizeof(pfd), &pfd)) {
			continue;
		}
		if ((pfd.dwFlags & required) != required || pfd.iPixelType != PFD_TYPE_RGBA || !_pixel_format_is_accelerated(pfd)) {
			continue;
		}
		int score = 0;
		score += pfd.cColorBits >= p_wanted.cColorBits ? 8 : 0;
		score += pfd.cDepthBits >= 24 ? 4 : (pfd.cDepthBits >= 16 ? 2 : 0);
		score += pfd.cStencilBits >= p_wanted.cStencilBits ? 2 : 0;
		score += pfd.cAlphaBits >= p_wanted.cAlphaBits ? 1 : 0;
		if (score > best_score) {
			best = i;
			best_score = score;
		}
	}
	return best;
}

static String _gl_get_string(unsigned int p_name) {
	// Called before any GL loader runs; GL 1.1 entry points are exported by opengl32.dll.
	typedef const unsigned char *(WINAPI * GetStringFunc)(unsigned int);
	HMODULE gl = GetModuleHandleA("opengl32.dll");
	GetStringFunc get_string = gl ? (GetStringFunc)(void *)GetProcAddress(gl, "glGetString") : nullptr;
	const unsigned char *str = get_string ? get_string(p_name) : nullptr;
	return str ? String((const char *)str) : String("(none)");
}

String ContextGL_Windows::get_diagnostics() const {
	return diagnostics;
}

Error ContextGL_Windows::initialize() {
	BYTE alpha_bits = OS::get_singleton()->is_layered_allowed() ? 8 : 0;
	BYTE stencil_bits = 0;
#ifdef GLFF_ENABLED
	// GLFF has no FBOs: transparent Viewports are captured from the window
	// backbuffer (needs destination alpha) and shadows are stencil volumes.
	// Requested for every context type, because a window's pixel format can
	// only be set once and a failed GLES3 context falls back to GLES2/GLFF on
	// the same window. The window stays opaque unless it is layered.
	alpha_bits = 8;
	stencil_bits = 8;
#endif

	PIXELFORMATDESCRIPTOR pfd = {
		sizeof(PIXELFORMATDESCRIPTOR), // Size Of This Pixel Format Descriptor
		1,
		PFD_DRAW_TO_WINDOW | // Format Must Support Window
				PFD_SUPPORT_OPENGL | // Format Must Support OpenGL
				PFD_DOUBLEBUFFER,
		(BYTE)PFD_TYPE_RGBA,
		(BYTE)(OS::get_singleton()->is_layered_allowed() ? 32 : 24),
		(BYTE)0, (BYTE)0, (BYTE)0, (BYTE)0, (BYTE)0, (BYTE)0, // Color Bits Ignored
		alpha_bits, // Alpha Buffer
		(BYTE)0, // Shift Bit Ignored
		(BYTE)0, // No Accumulation Buffer
		(BYTE)0, (BYTE)0, (BYTE)0, (BYTE)0, // Accumulation Bits Ignored
		(BYTE)24, // 24Bit Z-Buffer (Depth Buffer)
		stencil_bits, // Stencil Buffer
		(BYTE)0, // No Auxiliary Buffer
		(BYTE)PFD_MAIN_PLANE, // Main Drawing Layer
		(BYTE)0, // Reserved
		0, 0, 0 // Layer Masks Ignored
	};

	hDC = GetDC(hWnd);
	if (!hDC) {
		diagnostics = "GetDC failed (error " + itos(GetLastError()) + ")";
		return ERR_CANT_CREATE; // Return FALSE
	}

	// A window's pixel format can only be set once. When retrying with
	// another context type (e.g. GLES2 after a failed GLES3 context), reuse it.
	pixel_format = GetPixelFormat(hDC);
	if (!pixel_format) {
		pixel_format = ChoosePixelFormat(hDC, &pfd);
		if (!pixel_format) // Did Windows Find A Matching Pixel Format?
		{
			diagnostics = "ChoosePixelFormat failed (error " + itos(GetLastError()) + ")";
			return ERR_CANT_CREATE; // Return FALSE
		}
		pixel_format = _prefer_accelerated_pixel_format(hDC, pixel_format, pfd);

		PIXELFORMATDESCRIPTOR chosen_pfd;
		DescribePixelFormat(hDC, pixel_format, sizeof(chosen_pfd), &chosen_pfd);
		BOOL ret = SetPixelFormat(hDC, pixel_format, &chosen_pfd);
		if (!ret) // Are We Able To Set The Pixel Format?
		{
			diagnostics = "SetPixelFormat(" + itos(pixel_format) + ") failed (error " + itos(GetLastError()) + ")";
			return ERR_CANT_CREATE; // Return FALSE
		}
	}

	PIXELFORMATDESCRIPTOR current_pfd;
	DescribePixelFormat(hDC, pixel_format, sizeof(current_pfd), &current_pfd);
	diagnostics = "pixel format " + itos(pixel_format) + " (" + (_pixel_format_is_accelerated(current_pfd) ? "hardware" : "software") +
			", color " + itos(current_pfd.cColorBits) + ", alpha " + itos(current_pfd.cAlphaBits) +
			", depth " + itos(current_pfd.cDepthBits) + ", stencil " + itos(current_pfd.cStencilBits) + ")";

	hRC = wglCreateContext(hDC);
	if (!hRC) // Are We Able To Get A Rendering Context?
	{
		diagnostics += "; wglCreateContext failed (error " + itos(GetLastError()) + ")";
		return ERR_CANT_CREATE; // Return FALSE
	}

	if (!wglMakeCurrent(hDC, hRC)) {
		diagnostics += "; wglMakeCurrent failed (error " + itos(GetLastError()) + ")";
		wglDeleteContext(hRC);
		hRC = NULL;
		return ERR_CANT_CREATE;
	}

	if (opengl_3_context) {
		int attribs[] = {
			WGL_CONTEXT_MAJOR_VERSION_ARB, 3, //we want a 3.3 context
			WGL_CONTEXT_MINOR_VERSION_ARB, 3,
			//and it shall be forward compatible so that we can only use up to date functionality
			WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
			WGL_CONTEXT_FLAGS_ARB, WGL_CONTEXT_FORWARD_COMPATIBLE_BIT_ARB /*| _WGL_CONTEXT_DEBUG_BIT_ARB*/,
			0
		}; //zero indicates the end of the array

		PFNWGLCREATECONTEXTATTRIBSARBPROC wglCreateContextAttribsARB = NULL; //pointer to the method
		wglCreateContextAttribsARB = (PFNWGLCREATECONTEXTATTRIBSARBPROC)wglGetProcAddress("wglCreateContextAttribsARB");

		if (wglCreateContextAttribsARB == NULL) //OpenGL 3.0 is not supported
		{
			diagnostics += "; no wglCreateContextAttribsARB (" + _gl_get_string(0x1F01) + ", OpenGL " + _gl_get_string(0x1F02) + ")";
			wglMakeCurrent(hDC, NULL);
			wglDeleteContext(hRC);
			return ERR_CANT_CREATE;
		}

		HGLRC new_hRC = wglCreateContextAttribsARB(hDC, 0, attribs);
		if (!new_hRC) {
			diagnostics += "; wglCreateContextAttribsARB(3.3 core) failed (" + _gl_get_string(0x1F01) + ", OpenGL " + _gl_get_string(0x1F02) + ")";
			wglMakeCurrent(hDC, NULL);
			wglDeleteContext(hRC);
			return ERR_CANT_CREATE; // Return false
		}
		wglMakeCurrent(hDC, NULL);
		wglDeleteContext(hRC);
		hRC = new_hRC;

		if (!wglMakeCurrent(hDC, hRC)) // Try To Activate The Rendering Context
		{
			return ERR_CANT_CREATE; // Return FALSE
		}

		hRC_offscreen = wglCreateContextAttribsARB(hDC, 0, attribs);
	}

	// GL_VENDOR, GL_RENDERER, GL_VERSION
	diagnostics += "; " + _gl_get_string(0x1F00) + " / " + _gl_get_string(0x1F01) + " / OpenGL " + _gl_get_string(0x1F02);
	print_verbose("ContextGL_Windows: " + diagnostics);

	wglSwapIntervalEXT = (PFNWGLSWAPINTERVALEXTPROC)wglGetProcAddress("wglSwapIntervalEXT");
	wglGetSwapIntervalEXT = (PFNWGLGETSWAPINTERVALEXTPROC)wglGetProcAddress("wglGetSwapIntervalEXT");
	//glWrapperInit(wrapper_get_proc_address);

	return OK;
}

ContextGL_Windows::ContextGL_Windows(HWND hwnd, bool p_opengl_3_context) {
	opengl_3_context = p_opengl_3_context;
	hWnd = hwnd;
	hRC_offscreen = NULL;
	use_vsync = false;
	vsync_via_compositor = false;
}

ContextGL_Windows::~ContextGL_Windows() {
}

#endif
