/**************************************************************************/
/*  windows_compat.h                                                      */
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

#ifndef WINDOWS_COMPAT_H
#define WINDOWS_COMPAT_H

// Support for builds targeting Windows XP (target_win_version < 0x0600).
//
// Vista+ entry points are called directly when the build targets Vista or
// later (their import libraries are linked, see detect.py). Legacy builds
// resolve them at runtime instead, so an XP build still uses them when it
// runs on a newer Windows, and degrades gracefully on XP itself.

#include <windows.h>

// Declared by Vista+ headers only, but XP also receives it from mice
// whose drivers support horizontal scrolling (e.g. IntelliPoint).
#ifndef WM_MOUSEHWHEEL
#define WM_MOUSEHWHEEL 0x020E
#endif

// AVRT_PRIORITY_CRITICAL, without depending on avrt.h's declarations.
#define WINDOWS_COMPAT_AVRT_PRIORITY_CRITICAL 2

#if _WIN32_WINNT >= 0x0600
#include <avrt.h>
#include <dwmapi.h>
#include <shlobj.h>
#endif

namespace WindowsCompat {

#if _WIN32_WINNT >= 0x0600

static inline HRESULT dwm_is_composition_enabled(BOOL *r_enabled) {
	return DwmIsCompositionEnabled(r_enabled);
}

static inline HRESULT dwm_flush() {
	return DwmFlush();
}

static inline HANDLE av_set_mm_thread_characteristics(const char *p_task, DWORD *r_task_index) {
	return AvSetMmThreadCharacteristicsA(p_task, r_task_index);
}

static inline BOOL av_set_mm_thread_priority(HANDLE p_handle, int p_priority) {
	return AvSetMmThreadPriority(p_handle, (AVRT_PRIORITY)p_priority);
}

static inline HRESULT sh_get_known_folder_path(const GUID &p_folder_id, DWORD p_flags, HANDLE p_token, PWSTR *r_path) {
	return SHGetKnownFolderPath(p_folder_id, p_flags, p_token, r_path);
}

#else // Legacy target: resolve at runtime.

static inline FARPROC _get_proc(const char *p_dll, const char *p_function) {
	HMODULE lib = GetModuleHandleA(p_dll);
	if (!lib) {
		lib = LoadLibraryA(p_dll); // Intentionally never freed.
	}
	return lib ? GetProcAddress(lib, p_function) : nullptr;
}

static inline HRESULT dwm_is_composition_enabled(BOOL *r_enabled) {
	typedef HRESULT(WINAPI * Func)(BOOL *);
	static Func func = (Func)_get_proc("dwmapi.dll", "DwmIsCompositionEnabled");
	if (!func) {
		*r_enabled = FALSE;
		return E_NOTIMPL;
	}
	return func(r_enabled);
}

static inline HRESULT dwm_flush() {
	typedef HRESULT(WINAPI * Func)();
	static Func func = (Func)_get_proc("dwmapi.dll", "DwmFlush");
	return func ? func() : E_NOTIMPL;
}

static inline HANDLE av_set_mm_thread_characteristics(const char *p_task, DWORD *r_task_index) {
	typedef HANDLE(WINAPI * Func)(LPCSTR, LPDWORD);
	static Func func = (Func)_get_proc("avrt.dll", "AvSetMmThreadCharacteristicsA");
	return func ? func(p_task, r_task_index) : nullptr;
}

static inline BOOL av_set_mm_thread_priority(HANDLE p_handle, int p_priority) {
	typedef BOOL(WINAPI * Func)(HANDLE, int);
	static Func func = (Func)_get_proc("avrt.dll", "AvSetMmThreadPriority");
	return func ? func(p_handle, p_priority) : FALSE;
}

// Returns E_NOTIMPL on XP; the caller then falls back to SHGetFolderPathW.
static inline HRESULT sh_get_known_folder_path(const GUID &p_folder_id, DWORD p_flags, HANDLE p_token, PWSTR *r_path) {
	typedef HRESULT(WINAPI * Func)(const GUID &, DWORD, HANDLE, PWSTR *);
	static Func func = (Func)_get_proc("shell32.dll", "SHGetKnownFolderPath");
	return func ? func(p_folder_id, p_flags, p_token, r_path) : E_NOTIMPL;
}

#endif // _WIN32_WINNT >= 0x0600

} // namespace WindowsCompat

#endif // WINDOWS_COMPAT_H
