/**************************************************************************/
/*  platform_config.h                                                     */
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

#include <alloca.h>

// Deployment-target feature levels, derived from the SDK's own availability
// macros (set by -mmacosx-version-min) rather than from the build system, so
// they stay correct for any arch and any way of invoking the compiler.
// MAC_OS_X_10_N_FEATURES means: APIs introduced in 10.N are guaranteed to be
// present at runtime. For "the SDK declares it" use MAC_OS_X_VERSION_MAX_ALLOWED.
#include <AvailabilityMacros.h>

#if MAC_OS_X_VERSION_MIN_REQUIRED >= 1050
#define MAC_OS_X_10_5_FEATURES 1
#endif
#if MAC_OS_X_VERSION_MIN_REQUIRED >= 1060
#define MAC_OS_X_10_6_FEATURES 1
#endif
#if MAC_OS_X_VERSION_MIN_REQUIRED >= 1070
#define MAC_OS_X_10_7_FEATURES 1
#endif

// `@available` / `__builtin_available` (clang 5+). Old GCC can't even parse
// them, so code using them must be wrapped in #ifdef OSX_HAS_AT_AVAILABLE.
#if defined(__has_builtin)
#if __has_builtin(__builtin_available)
#define OSX_HAS_AT_AVAILABLE 1
#endif
#endif

// IOHIDManager (used by JoypadOSX) is 10.5+.
#ifdef MAC_OS_X_10_5_FEATURES
#define OSX_JOYPAD_ENABLED
#endif

#ifdef GLAD_ENABLED
#define GLES3_INCLUDE_H "thirdparty/glad/glad/glad.h"
#define GLES2_INCLUDE_H "thirdparty/glad/glad/glad.h"
#else
#define GLES3_INCLUDE_H "platform/osx/gl_legacy_osx.h"
#define GLES2_INCLUDE_H "platform/osx/gl_legacy_osx.h"
#endif

#ifdef MAC_OS_X_10_6_FEATURES
#define PTHREAD_RENAME_SELF
#else
// pthread_setname_np() is 10.6+.
#define PTHREAD_NO_RENAME
#endif
