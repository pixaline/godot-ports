/**************************************************************************/
/*  xp_compat.cpp                                                         */
/**************************************************************************/
/*  Windows XP shims for Vista+ kernel32 imports pulled in by prebuilt    */
/*  toolchain libraries (e.g. Debian's libwinpthread).                    */
/*                                                                        */
/*  Defining the __imp_ pointer here means the linker never pulls the     */
/*  import stub from libkernel32.a, so the exe doesn't import the symbol. */
/**************************************************************************/

#if defined(__MINGW32__) && !defined(_WIN64) && (_WIN32_WINNT < 0x0600)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

typedef ULONGLONG(WINAPI *GetTickCount64Fn)(void);

static ULONGLONG WINAPI xp_get_tick_count_64(void);

// GetTickCount64 (referenced by libwinpthread misc.o).
extern "C" {
__attribute__((used)) GetTickCount64Fn xp_imp_GetTickCount64 __asm__("__imp__GetTickCount64@0") = xp_get_tick_count_64;
}

static GetTickCount64Fn volatile native_get_tick_count_64 = NULL;
static volatile LONG native_checked = 0;

static volatile LONG tick_lock = 0;
static DWORD tick_last = 0;
static ULONGLONG tick_high = 0;

static ULONGLONG WINAPI xp_get_tick_count_64(void) {
	if (!native_checked) {
		HMODULE k32 = GetModuleHandleA("kernel32.dll");
		native_get_tick_count_64 = k32 ? (GetTickCount64Fn)(void *)GetProcAddress(k32, "GetTickCount64") : NULL;
		InterlockedExchange(&native_checked, 1);
	}
	if (native_get_tick_count_64) {
		return native_get_tick_count_64();
	}

	// XP: extend the 32-bit counter. Wrap is detected as long as this is
	// called at least once per ~49.7 days.
	while (InterlockedExchange(&tick_lock, 1)) {
		Sleep(0);
	}
	DWORD now = GetTickCount();
	if (now < tick_last) {
		tick_high += 0x100000000ULL;
	}
	tick_last = now;
	ULONGLONG result = tick_high | now;
	InterlockedExchange(&tick_lock, 0);
	return result;
}

#endif
