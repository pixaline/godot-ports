/**************************************************************************/
/*  glfixes.h                                                             */
/**************************************************************************/
/* Maps the GL 3.x / ES names used by the GLES2 driver onto the ARB/EXT/APPLE
 * extension entry points available in legacy macOS SDKs (10.4-10.6), for
 * builds that don't use GLAD (use_glad=no). */

#ifndef OSX_GLFIXES_H
#define OSX_GLFIXES_H

#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

// Older SDKs declare GLint/GLuint as `long`; the GLES2 driver casts its
// 32-bit integer members to GLint*/GLuint*, which is only valid if they match.
#ifdef __cplusplus
static_assert(sizeof(GLint) == 4 && sizeof(GLuint) == 4, "GLint/GLuint must be 32-bit for the GLES2 driver casts.");
#endif

// Enum values that older glext.h versions may lack.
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

#define glGenVertexArrays 			glGenVertexArraysAPPLE
#define glBindVertexArray 			glBindVertexArrayAPPLE
#define glDeleteVertexArrays 		glDeleteVertexArraysAPPLE
#define glIsVertexArray 			glIsVertexArrayAPPLE

#define glGenFramebuffers 			glGenFramebuffersEXT
#define glBindFramebuffer 			glBindFramebufferEXT
#define glFramebufferTexture2D 		glFramebufferTexture2DEXT
#define glDeleteFramebuffers		glDeleteFramebuffersEXT
#define glCheckFramebufferStatus 	glCheckFramebufferStatusEXT

#define GL_MAX_SAMPLES				GL_MAX_SAMPLES_EXT

#define GL_FRAMEBUFFER 				GL_FRAMEBUFFER_EXT
#define GL_READ_FRAMEBUFFER			GL_READ_FRAMEBUFFER_EXT
#define GL_DRAW_FRAMEBUFFER			GL_DRAW_FRAMEBUFFER_EXT
#define GL_FRAMEBUFFER_COMPLETE 	GL_FRAMEBUFFER_COMPLETE_EXT

#ifndef GL_PIXEL_PACK_BUFFER
#define GL_PIXEL_PACK_BUFFER		GL_PIXEL_PACK_BUFFER_ARB
#endif

#define glGenerateMipmap 			glGenerateMipmapEXT

#define glBindRenderbuffer 			glBindRenderbufferEXT
#define glGenRenderbuffers 			glGenRenderbuffersEXT
#define glDeleteRenderbuffers 		glDeleteRenderbuffersEXT
#define glIsRenderbuffer 			glIsRenderbufferEXT
#define glRenderbufferStorage 		glRenderbufferStorageEXT
#define glFramebufferRenderbuffer	glFramebufferRenderbufferEXT

#define glBindBufferBase			glBindBufferBaseEXT
#define glBeginTransformFeedback	glBeginTransformFeedbackEXT
#define glEndTransformFeedback	glEndTransformFeedbackEXT

#define GL_INVALID_FRAMEBUFFER_OPERATION GL_INVALID_FRAMEBUFFER_OPERATION_EXT

#define GL_RENDERBUFFER				GL_RENDERBUFFER_EXT

#define GL_RGBA32F					GL_RGBA32F_ARB
#define GL_RGB32F					GL_RGB32F_ARB
#define GL_HALF_FLOAT				GL_HALF_FLOAT_ARB

#define GL_DEPTH_ATTACHMENT			GL_DEPTH_ATTACHMENT_EXT
#define GL_COLOR_ATTACHMENT0 		GL_COLOR_ATTACHMENT0_EXT
#define GL_COLOR_ATTACHMENT1 		GL_COLOR_ATTACHMENT1_EXT
#define GL_COLOR_ATTACHMENT2 		GL_COLOR_ATTACHMENT2_EXT
#define GL_COLOR_ATTACHMENT3 		GL_COLOR_ATTACHMENT3_EXT

#define glClearDepthf glClearDepth
#define glDepthRangef glDepthRange

// MSAA render targets need both EXT_framebuffer_multisample and
// EXT_framebuffer_blit (for the resolve). SDKs without them get no-op
// stubs, and RasterizerStorageGLES2 keeps MSAA disabled (GLFIXES_NO_MSAA).
#if defined(GL_EXT_framebuffer_multisample) && defined(GL_EXT_framebuffer_blit)
#define glBlitFramebuffer glBlitFramebufferEXT
#define glRenderbufferStorageMultisample glRenderbufferStorageMultisampleEXT
#else
#define GLFIXES_NO_MSAA
#define glBlitFramebuffer(...) ((void)0)
#define glRenderbufferStorageMultisample(...) ((void)0)
#endif

#endif // OSX_GLFIXES_H
