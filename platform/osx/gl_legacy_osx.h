/**************************************************************************/
/*  gl_legacy_osx.h                                                       */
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

#ifndef GL_LEGACY_OSX_H
#define GL_LEGACY_OSX_H

// OpenGL header for macOS builds without GLAD (use_glad=no, the default for
// 10.4-10.6 targets): GLES2_INCLUDE_H in platform_config.h. GLES3 is never
// built without GLAD, so only names the GLES2 driver uses are mapped here.
//
// The GLES2 driver is written against core GL 3 / GLES 2 names. Legacy SDKs
// only declare the extension versions, so these map one onto the other:
//
// - GL_EXT_framebuffer_object: framebuffers, renderbuffers, glGenerateMipmap.
// - GL_APPLE_vertex_array_object: vertex array objects.
// - GL_ARB_pixel_buffer_object, GL_ARB_texture_float, GL_ARB_half_float_pixel.
// - GL_EXT_framebuffer_multisample + GL_EXT_framebuffer_blit: MSAA (optional).
//
// These are compile-time renames only. Whether the running driver supports
// the extensions is up to RasterizerGLES2::is_viable() and the
// RasterizerStorageGLES2 capability checks.
//
// The core names are only defined when the SDK doesn't already provide them.

#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

// Older SDKs declare GLint/GLuint as `long`; the GLES2 driver casts its
// 32-bit integer members to GLint*/GLuint*, which is only valid if they match.
#ifdef __cplusplus
static_assert(sizeof(GLint) == 4 && sizeof(GLuint) == 4, "GLint/GLuint must be 32-bit for the GLES2 driver casts.");
#endif

/* Enum values that older glext.h versions lack. */

#ifndef GL_READ_FRAMEBUFFER_EXT
#define GL_READ_FRAMEBUFFER_EXT 0x8CA8
#endif
#ifndef GL_DRAW_FRAMEBUFFER_EXT
#define GL_DRAW_FRAMEBUFFER_EXT 0x8CA9
#endif
#ifndef GL_MAX_SAMPLES_EXT
#define GL_MAX_SAMPLES_EXT 0x8D57
#endif
#ifndef GL_R32F
#define GL_R32F 0x822E
#endif

/* GL_EXT_framebuffer_object */

#define glGenFramebuffers glGenFramebuffersEXT
#define glBindFramebuffer glBindFramebufferEXT
#define glFramebufferTexture2D glFramebufferTexture2DEXT
#define glDeleteFramebuffers glDeleteFramebuffersEXT
#define glCheckFramebufferStatus glCheckFramebufferStatusEXT
#define glGenerateMipmap glGenerateMipmapEXT

#define glBindRenderbuffer glBindRenderbufferEXT
#define glGenRenderbuffers glGenRenderbuffersEXT
#define glDeleteRenderbuffers glDeleteRenderbuffersEXT
#define glIsRenderbuffer glIsRenderbufferEXT
#define glRenderbufferStorage glRenderbufferStorageEXT
#define glFramebufferRenderbuffer glFramebufferRenderbufferEXT

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER GL_FRAMEBUFFER_EXT
#endif
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER GL_READ_FRAMEBUFFER_EXT
#endif
#ifndef GL_DRAW_FRAMEBUFFER
#define GL_DRAW_FRAMEBUFFER GL_DRAW_FRAMEBUFFER_EXT
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE GL_FRAMEBUFFER_COMPLETE_EXT
#endif
#ifndef GL_INVALID_FRAMEBUFFER_OPERATION
#define GL_INVALID_FRAMEBUFFER_OPERATION GL_INVALID_FRAMEBUFFER_OPERATION_EXT
#endif
#ifndef GL_RENDERBUFFER
#define GL_RENDERBUFFER GL_RENDERBUFFER_EXT
#endif
#ifndef GL_DEPTH_ATTACHMENT
#define GL_DEPTH_ATTACHMENT GL_DEPTH_ATTACHMENT_EXT
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 GL_COLOR_ATTACHMENT0_EXT
#endif
#ifndef GL_COLOR_ATTACHMENT1
#define GL_COLOR_ATTACHMENT1 GL_COLOR_ATTACHMENT1_EXT
#endif
#ifndef GL_COLOR_ATTACHMENT2
#define GL_COLOR_ATTACHMENT2 GL_COLOR_ATTACHMENT2_EXT
#endif
#ifndef GL_COLOR_ATTACHMENT3
#define GL_COLOR_ATTACHMENT3 GL_COLOR_ATTACHMENT3_EXT
#endif

/* GL_APPLE_vertex_array_object */

#define glGenVertexArrays glGenVertexArraysAPPLE
#define glBindVertexArray glBindVertexArrayAPPLE
#define glDeleteVertexArrays glDeleteVertexArraysAPPLE
#define glIsVertexArray glIsVertexArrayAPPLE

/* GL_ARB_pixel_buffer_object, GL_ARB_texture_float, GL_ARB_half_float_pixel */

#ifndef GL_PIXEL_PACK_BUFFER
#define GL_PIXEL_PACK_BUFFER GL_PIXEL_PACK_BUFFER_ARB
#endif
#ifndef GL_RGBA32F
#define GL_RGBA32F GL_RGBA32F_ARB
#endif
#ifndef GL_RGB32F
#define GL_RGB32F GL_RGB32F_ARB
#endif
#ifndef GL_HALF_FLOAT
#define GL_HALF_FLOAT GL_HALF_FLOAT_ARB
#endif

/* GLES 2 float variants of core GL 1.0 functions. */

#define glClearDepthf glClearDepth
#define glDepthRangef glDepthRange

/* GL_EXT_framebuffer_multisample + GL_EXT_framebuffer_blit */

#ifndef GL_MAX_SAMPLES
#define GL_MAX_SAMPLES GL_MAX_SAMPLES_EXT
#endif

// MSAA render targets need both extensions (the blit does the resolve). SDKs
// without them get no-op stubs, and RasterizerStorageGLES2 keeps MSAA
// disabled (GL_LEGACY_OSX_NO_MSAA).
#if defined(GL_EXT_framebuffer_multisample) && defined(GL_EXT_framebuffer_blit)
#define glBlitFramebuffer glBlitFramebufferEXT
#define glRenderbufferStorageMultisample glRenderbufferStorageMultisampleEXT
#else
#define GL_LEGACY_OSX_NO_MSAA
#define glBlitFramebuffer(...) ((void)0)
#define glRenderbufferStorageMultisample(...) ((void)0)
#endif

#endif // GL_LEGACY_OSX_H
