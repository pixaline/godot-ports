#include "rasterizer_storage_glff.h"

#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "core/project_settings.h"
#include "servers/visual_server.h"
#include "servers/visual/shader_types.h"
#include "servers/visual/visual_server_canvas.h"
#include "servers/visual/visual_server_globals.h"

#include <stdio.h>
#include <string.h>

#ifdef __APPLE__
#include <AvailabilityMacros.h>
#include <OpenGL/OpenGL.h>
// The 10.4 SDK's CGL takes long where 10.5+ takes GLint.
#if MAC_OS_X_VERSION_MAX_ALLOWED < 1050
typedef long GLFFCGLInt;
#else
typedef GLint GLFFCGLInt;
#endif
#endif

// Video memory of the current renderer in MB, 0 if unknown. GL 1.x has no
// query for it: CGL renderer info on macOS, NVX_gpu_memory_info /
// ATI_meminfo elsewhere.
static int _glff_video_memory_mb(const char *p_ext) {
#ifdef __APPLE__
	CGLContextObj ctx = CGLGetCurrentContext();
	GLFFCGLInt current_id = 0;
	if (ctx && CGLGetParameter(ctx, kCGLCPCurrentRendererID, &current_id) == kCGLNoError) {
		CGLRendererInfoObj info = nullptr;
		GLFFCGLInt count = 0;
		if (CGLQueryRendererInfo(0xFFFFFFFF, &info, &count) == kCGLNoError && info) {
			int mb = 0;
			for (GLFFCGLInt i = 0; i < count && mb == 0; i++) {
				GLFFCGLInt id = 0, bytes = 0;
				if (CGLDescribeRenderer(info, i, kCGLRPRendererID, &id) == kCGLNoError && (id & kCGLRendererIDMatchingMask) == (current_id & kCGLRendererIDMatchingMask)) {
					if (CGLDescribeRenderer(info, i, kCGLRPVideoMemory, &bytes) == kCGLNoError && bytes > 0) {
						mb = (int)((unsigned int)bytes >> 20);
					}
				}
			}
			CGLDestroyRendererInfo(info);
			if (mb > 0) {
				return mb;
			}
		}
	}
#endif
	if (p_ext && strstr(p_ext, "GL_NVX_gpu_memory_info")) {
		GLint kb = 0;
		glGetIntegerv(0x9047, &kb); // GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX
		if (kb > 0) {
			return kb / 1024;
		}
	}
	if (p_ext && strstr(p_ext, "GL_ATI_meminfo")) {
		GLint free_kb[4] = { 0, 0, 0, 0 };
		glGetIntegerv(0x87FC, free_kb); // TEXTURE_FREE_MEMORY_ATI (free, not total)
		if (free_kb[0] > 0) {
			return free_kb[0] / 1024;
		}
	}
	while (glGetError() != GL_NO_ERROR) {
	}
	return 0;
}

// glad loads GL 1.4/1.5 entry points only when GL_VERSION says so, and
// wasn't generated with the ARB/EXT variants. Old drivers (Radeon 9200 on
// OS X 10.4: GL 1.3) still offer VBOs, separate blending and fog
// coordinates as extensions with the same enums, so the core pointers are
// filled from the extension functions when they're missing.
#if defined(glGenBuffers) && !defined(_WIN32)
#include <dlfcn.h>
#define GLFF_ALIAS_EXTENSIONS
static void *_glff_get_proc(const char *p_name) {
#ifdef __APPLE__
	return dlsym(RTLD_DEFAULT, p_name);
#else
	typedef void *(*GetProcFunc)(const unsigned char *);
	static GetProcFunc get_proc = (GetProcFunc)dlsym(RTLD_DEFAULT, "glXGetProcAddressARB");
	void *f = get_proc ? get_proc((const unsigned char *)p_name) : nullptr;
	return f ? f : dlsym(RTLD_DEFAULT, p_name);
#endif
}
// GLFF calls glBlendEquation(GL_FUNC_ADD) to reset state everywhere; GL
// 1.2/1.3 drivers without EXT_blend_minmax/subtract have no such entry
// point at all, and FUNC_ADD is all they can do anyway.
static void _glff_blend_equation_noop(GLenum) {}
#define GLFF_ALIAS(m_core, m_ext)                                   \
	if (!glad_##m_core) {                                           \
		glad_##m_core = (decltype(glad_##m_core))_glff_get_proc(#m_ext); \
	}
#endif

static bool _glff_has_ext(const char *p_ext_list, const char *p_name) {
	if (!p_ext_list) {
		return false;
	}
	size_t len = strlen(p_name);
	const char *at = p_ext_list;
	while ((at = strstr(at, p_name)) != nullptr) {
		if ((at == p_ext_list || at[-1] == ' ') && (at[len] == ' ' || at[len] == '\0')) {
			return true;
		}
		at += len;
	}
	return false;
}

// Extension fallbacks for missing core 1.4/1.5 functions; returns whether
// VBOs, separate blending and fog coordinates are usable.
static void _glff_load_extension_aliases(const char *p_ext, int p_major, int p_minor, bool &r_vbo, bool &r_blend_separate, bool &r_fog_coord, bool &r_blend_minmax_subtract) {
	bool gl14 = p_major > 1 || (p_major == 1 && p_minor >= 4);
	bool gl15 = p_major > 1 || (p_major == 1 && p_minor >= 5);
	r_blend_minmax_subtract = gl14 || (_glff_has_ext(p_ext, "GL_EXT_blend_minmax") && _glff_has_ext(p_ext, "GL_EXT_blend_subtract"));
	r_vbo = gl15 || _glff_has_ext(p_ext, "GL_ARB_vertex_buffer_object");
	r_blend_separate = gl14 || _glff_has_ext(p_ext, "GL_EXT_blend_func_separate");
	r_fog_coord = gl14 || _glff_has_ext(p_ext, "GL_EXT_fog_coord");
#ifdef GLFF_ALIAS_EXTENSIONS
	if (r_vbo && !gl15) {
		GLFF_ALIAS(glGenBuffers, glGenBuffersARB);
		GLFF_ALIAS(glDeleteBuffers, glDeleteBuffersARB);
		GLFF_ALIAS(glBindBuffer, glBindBufferARB);
		GLFF_ALIAS(glBufferData, glBufferDataARB);
		GLFF_ALIAS(glBufferSubData, glBufferSubDataARB);
	}
	if (r_blend_separate && !gl14) {
		GLFF_ALIAS(glBlendFuncSeparate, glBlendFuncSeparateEXT);
	}
	if (r_fog_coord && !gl14) {
		GLFF_ALIAS(glFogCoordPointer, glFogCoordPointerEXT);
	}
	if (!gl14) {
		GLFF_ALIAS(glBlendEquation, glBlendEquationEXT);
		if (!glad_glBlendEquation) {
			glad_glBlendEquation = (PFNGLBLENDEQUATIONPROC)_glff_blend_equation_noop;
		}
	}
	r_vbo = r_vbo && glad_glGenBuffers && glad_glDeleteBuffers && glad_glBindBuffer && glad_glBufferData && glad_glBufferSubData;
	r_blend_separate = r_blend_separate && glad_glBlendFuncSeparate;
	r_fog_coord = r_fog_coord && glad_glFogCoordPointer;
	r_blend_minmax_subtract = r_blend_minmax_subtract && glad_glBlendEquation != (PFNGLBLENDEQUATIONPROC)_glff_blend_equation_noop;
#else
	// Linked directly (OS X SDK headers, Windows): only trust core versions,
	// except on Apple where core and extension names share one dispatch, and
	// where the GL library exports the core names for its extensions
	// (GLFF_DIRECT_EXTENSIONS: the PSP's gl_gu).
#if !defined(__APPLE__) && !defined(GLFF_DIRECT_EXTENSIONS)
	r_vbo = gl15;
	r_blend_separate = gl14;
	r_fog_coord = gl14;
	r_blend_minmax_subtract = gl14;
#endif
#endif
}

// GL_EXT_texture_filter_anisotropic tokens; not in every platform's GL
// headers (e.g. the OS X 10.5 SDK's gl.h).
#define GLFF_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#define GLFF_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
// GL_EXT_texture_compression_s3tc tokens.
#define GLFF_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#define GLFF_COMPRESSED_RGBA_S3TC_DXT3_EXT 0x83F2
#define GLFF_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3

GLuint RasterizerStorageGLFF::system_fbo = 0;
RasterizerStorageGLFF::RenderInfo RasterizerStorageGLFF::render_info;
RasterizerStorageGLFF::RenderInfo RasterizerStorageGLFF::render_info_final;
uint64_t RasterizerStorageGLFF::texture_mem_used = 0;
bool RasterizerStorageGLFF::vbo_enabled = false;
int RasterizerStorageGLFF::video_memory_mb = 0;
RasterizerStorageGLFF *RasterizerStorageGLFF::singleton = nullptr;
bool RasterizerStorageGLFF::npot_supported = false;
bool RasterizerStorageGLFF::blend_func_separate_supported = false;
bool RasterizerStorageGLFF::fog_coord_supported = false;
bool RasterizerStorageGLFF::blend_minmax_subtract_supported = false;
bool RasterizerStorageGLFF::fbo_supported = false;
bool RasterizerStorageGLFF::rebuild_copied_alpha = false;
bool RasterizerStorageGLFF::fbo_packed_depth_stencil = false;
GLuint RasterizerStorageGLFF::bound_framebuffer = 0;
GLuint RasterizerStorageGLFF::bound_array_buffer = 0;
GLuint RasterizerStorageGLFF::bound_element_buffer = 0;
uint64_t RasterizerStorageGLFF::vertex_mem_used = 0;

/* VERTEX BUFFERS */

// Uploads (or re-uploads) a surface's decoded arrays. Returns whether the
// surface has a vertex buffer to draw from.
bool RasterizerStorageGLFF::surface_ensure_vbo(Surface *p_surface) {
	if (!vbo_enabled || p_surface->vbo_disabled) {
		return false;
	}
	if (!p_surface->vbo_dirty) {
		return p_surface->vbo != 0;
	}
	p_surface->vbo_dirty = false;

	// Data that keeps changing (software skinning, an animated Sprite3D)
	// gains nothing from a buffer: use client arrays from now on.
	if (p_surface->vbo_uploads >= 3) {
		surface_free_vbo(p_surface);
		p_surface->vbo_disabled = true;
		return false;
	}
	int n = p_surface->vertices.size();
	if (n == 0) {
		return false;
	}
	p_surface->vbo_uploads++;

	// One interleaved block of UV, normal and position per vertex (those the
	// surface has), then UV2 packed: interleaved arrays are what old GPUs
	// read best, and UV/normal/position is the PSP GE's own vertex order,
	// so gl_gu draws straight from the buffer there. Colours are always
	// client arrays (tinted).
	bool has_uv = p_surface->uvs.size() == n;
	bool has_normal = p_surface->normals.size() == n;
	bool has_uv2 = p_surface->uv2.size() == n;
	uint32_t stride = (has_uv ? 8 : 0) + (has_normal ? 12 : 0) + 12;
	for (int i = 0; i < 5; i++) {
		p_surface->vbo_offset[i] = 0;
		p_surface->vbo_stride[i] = 0;
	}
	p_surface->vbo_offset[GLFF_ARRAY_NORMAL] = has_uv ? 8 : 0;
	p_surface->vbo_offset[GLFF_ARRAY_VERTEX] = stride - 12;
	p_surface->vbo_stride[GLFF_ARRAY_UV] = stride;
	p_surface->vbo_stride[GLFF_ARRAY_NORMAL] = stride;
	p_surface->vbo_stride[GLFF_ARRAY_VERTEX] = stride;
	p_surface->vbo_offset[GLFF_ARRAY_UV2] = (uint32_t)n * stride;
	uint32_t total = (uint32_t)n * stride + (has_uv2 ? (uint32_t)n * 8 : 0);

	PoolVector<uint8_t> block;
	block.resize(n * stride);
	{
		PoolVector<uint8_t>::Write w = block.write();
		PoolVector<Vector3>::Read vr = p_surface->vertices.read();
		PoolVector<Vector3>::Read nr = p_surface->normals.read();
		PoolVector<Vector2>::Read ur = p_surface->uvs.read();
		for (int i = 0; i < n; i++) {
			float *f = (float *)(w.ptr() + (size_t)i * stride);
			if (has_uv) {
				f[0] = ur[i].x;
				f[1] = ur[i].y;
				f += 2;
			}
			if (has_normal) {
				f[0] = nr[i].x;
				f[1] = nr[i].y;
				f[2] = nr[i].z;
				f += 3;
			}
			f[0] = vr[i].x;
			f[1] = vr[i].y;
			f[2] = vr[i].z;
		}
	}

	if (!p_surface->vbo) {
		glGenBuffers(1, &p_surface->vbo);
	}
	glff_bind_array_buffer(p_surface->vbo);
	glBufferData(GL_ARRAY_BUFFER, total, nullptr, GL_STATIC_DRAW);
	{
		PoolVector<uint8_t>::Read r = block.read();
		glBufferSubData(GL_ARRAY_BUFFER, 0, block.size(), r.ptr());
	}
	if (has_uv2) {
		PoolVector<Vector2>::Read r = p_surface->uv2.read();
		glBufferSubData(GL_ARRAY_BUFFER, p_surface->vbo_offset[GLFF_ARRAY_UV2], (uint32_t)n * 8, r.ptr());
	}
	glff_bind_array_buffer(0);

	uint64_t mem = total;
	if (p_surface->index_count > 0 && p_surface->index_array.size() > 0) {
		if (!p_surface->ibo) {
			glGenBuffers(1, &p_surface->ibo);
		}
		PoolVector<uint8_t>::Read r = p_surface->index_array.read();
		glff_bind_element_buffer(p_surface->ibo);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, p_surface->index_array.size(), r.ptr(), GL_STATIC_DRAW);
		glff_bind_element_buffer(0);
		mem += p_surface->index_array.size();
	}
	vertex_mem_used -= MIN(p_surface->vbo_mem, vertex_mem_used);
	vertex_mem_used += mem;
	p_surface->vbo_mem = mem;
	return true;
}

void RasterizerStorageGLFF::surface_free_vbo(Surface *p_surface) {
	if (!vbo_enabled) {
		return;
	}
	if (p_surface->vbo) {
		if (bound_array_buffer == p_surface->vbo) {
			glff_bind_array_buffer(0);
		}
		glDeleteBuffers(1, &p_surface->vbo);
		p_surface->vbo = 0;
	}
	if (p_surface->ibo) {
		if (bound_element_buffer == p_surface->ibo) {
			glff_bind_element_buffer(0);
		}
		glDeleteBuffers(1, &p_surface->ibo);
		p_surface->ibo = 0;
	}
	vertex_mem_used -= MIN(p_surface->vbo_mem, vertex_mem_used);
	p_surface->vbo_mem = 0;
}

/* TEXTURE */

// godot-ports#40: this driver (ATI/Mesa GL 1.2, no
// GL_ARB_texture_non_power_of_two) rejects glTexImage2D outright with
// GL_INVALID_VALUE for non-power-of-two sizes -- confirmed live via
// glGetError() during development (every non-POT texture upload failed,
// e.g. a 12x12 editor icon), not a spec assumption. This is the exact same
// constraint godot-ports#28/#31 already found and fixed for render targets
// and the glow-capture texture respectively; texture_allocate()/
// texture_set_data() below generalize that same fix to every ordinary
// image texture (which is most of them -- UI icons and imported game
// textures are routinely non-POT).
static uint32_t _next_pot(uint32_t p_value) {
	uint32_t p = 1;
	while (p < p_value) {
		p <<= 1;
	}
	return p;
}

RID RasterizerStorageGLFF::texture_create() {
	Texture *texture = memnew(Texture);
	ERR_FAIL_COND_V(!texture, RID());
	glGenTextures(1, &texture->tex_id);
	return texture_owner.make_rid(texture);
}

// Strict-GL-1.2 floor (proposal §2): no S3TC/DXT, no ARB_texture_compression.
// Anything that isn't already an uncompressed format Godot's Image class
// understands natively gets converted to plain RGBA8 before upload.
static void _get_gl_format(Image::Format p_format, Ref<Image> &r_image, GLenum &r_gl_format, GLenum &r_gl_internal_format, GLenum &r_gl_type) {
	switch (p_format) {
		case Image::FORMAT_L8:
			r_gl_format = GL_LUMINANCE;
			r_gl_internal_format = GL_LUMINANCE;
			r_gl_type = GL_UNSIGNED_BYTE;
			break;
		case Image::FORMAT_LA8:
			r_gl_format = GL_LUMINANCE_ALPHA;
			r_gl_internal_format = GL_LUMINANCE_ALPHA;
			r_gl_type = GL_UNSIGNED_BYTE;
			break;
		case Image::FORMAT_RGB8:
			r_gl_format = GL_RGB;
			r_gl_internal_format = GL_RGB;
			r_gl_type = GL_UNSIGNED_BYTE;
			break;
		case Image::FORMAT_RGBA8:
			r_gl_format = GL_RGBA;
			r_gl_internal_format = GL_RGBA;
			r_gl_type = GL_UNSIGNED_BYTE;
			break;
		default:
			if (r_image.is_valid()) {
				Image::Format source_format = r_image->get_format();
				if (r_image->is_compressed()) {
					r_image->decompress();
				}
				r_image->convert(Image::FORMAT_RGBA8);
				// Two-channel images are normal maps (VRAM-compressed normal
				// maps import as RGTC RG); Godot's shaders rebuild Z from X/Y,
				// the Dot3 path needs it in the texture.
				if (source_format == Image::FORMAT_RGTC_RG || source_format == Image::FORMAT_RG8) {
					PoolVector<uint8_t> data = r_image->get_data();
					{
						PoolVector<uint8_t>::Write w = data.write();
						int n = data.size() / 4;
						for (int i = 0; i < n; i++) {
							float x = w[i * 4 + 0] / 127.5f - 1.0f;
							float y = w[i * 4 + 1] / 127.5f - 1.0f;
							float z = Math::sqrt(MAX(0.0f, 1.0f - x * x - y * y));
							w[i * 4 + 2] = (uint8_t)CLAMP((z * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f);
							w[i * 4 + 3] = 255;
						}
					}
					r_image->create(r_image->get_width(), r_image->get_height(), r_image->has_mipmaps(), Image::FORMAT_RGBA8, data);
				}
			}
			r_gl_format = GL_RGBA;
			r_gl_internal_format = GL_RGBA;
			r_gl_type = GL_UNSIGNED_BYTE;
			break;
	}
}

void RasterizerStorageGLFF::texture_allocate(RID p_texture, int p_width, int p_height, int p_depth_3d, Image::Format p_format, VS::TextureType p_type, uint32_t p_flags) {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!texture);

	texture->width = p_width;
	texture->height = p_height;
	texture->depth = p_depth_3d;
	texture->format = p_format;
	texture->type = p_type;
	texture->flags = p_flags;
	texture->active = true;

	glBindTexture(GL_TEXTURE_2D, texture->tex_id);

	GLenum gl_format, gl_internal_format, gl_type;
	Ref<Image> dummy;
	_get_gl_format(p_format, dummy, gl_format, gl_internal_format, gl_type);
	texture->gl_format_cache = gl_format;
	texture->gl_internal_format_cache = gl_internal_format;
	texture->gl_type_cache = gl_type;

	// godot-ports#40: allocate the real GL storage at the next POT size
	// (see this file's _next_pot()/gl_alloc_width comment) -- the logical
	// width/height above stay the real requested size; texture_set_data()
	// fills only the top-left sub-rect via glTexSubImage2D, and every
	// sampling site must scale its UVs by (width/gl_alloc_width,
	// height/gl_alloc_height), same convention already established for
	// render targets.
	texture->gl_alloc_width = storage_size(p_width);
	texture->gl_alloc_height = storage_size(p_height);

	// Allocate storage now with no data -- texture_set_data uploads the
	// real pixels later, and decides between padded and resized storage.
	// Mip levels are generated on the CPU there (strict GL 1.2 has no
	// SGIS_generate_mipmap/glGenerateMipmap).
	// With upload on first use, storage is only created at the upload
	// (render targets are always allocated now).
	texture->gl_resized_pot = false;
	texture->gl_mipmap_levels = 1;
	texture->upload_pending = false;
	if (texture_config.upload_on_first_use && !texture->is_render_target) {
		texture->gl_storage_allocated = false;
		track_texture_mem(texture->gl_mem_size, 0);
	} else {
		glTexImage2D(GL_TEXTURE_2D, 0, gl_internal_format, texture->gl_alloc_width, texture->gl_alloc_height, 0, gl_format, gl_type, nullptr);
		texture->gl_storage_allocated = true;
		track_texture_mem(texture->gl_mem_size, estimate_gl_mem(texture->gl_alloc_width, texture->gl_alloc_height, gl_internal_format, false));
	}

	_texture_apply_params(texture);
}

// Wrap, filter and anisotropy for the currently bound texture. The mipmap
// min filter is only used once the full mip chain has been uploaded, since
// an incomplete texture samples as white.
void RasterizerStorageGLFF::_texture_apply_params(Texture *p_texture) {
	uint32_t flags = p_texture->flags;
	GLenum wrap = (flags & VS::TEXTURE_FLAG_REPEAT) ? GL_REPEAT : GL_CLAMP_TO_EDGE;
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);

	bool filter = flags & VS::TEXTURE_FLAG_FILTER;
	GLenum min_filter = filter ? GL_LINEAR : GL_NEAREST;
	if ((flags & VS::TEXTURE_FLAG_MIPMAPS) && p_texture->gl_mipmap_levels > 1) {
		if (filter) {
			min_filter = texture_config.use_fast_texture_filter ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR;
		} else {
			min_filter = texture_config.use_fast_texture_filter ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_LINEAR;
		}
	}
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min_filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter ? GL_LINEAR : GL_NEAREST);
	// Only the uploaded levels count towards completeness (GL 1.2), so a
	// chain that stops early can't turn the texture white.
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, MAX(p_texture->gl_mipmap_levels - 1, 0));

	if (texture_config.has_anisotropic) {
		float level = ((flags & VS::TEXTURE_FLAG_ANISOTROPIC_FILTER) && p_texture->gl_mipmap_levels > 1) ? texture_config.anisotropic_level : 1.0f;
		glTexParameterf(GL_TEXTURE_2D, GLFF_TEXTURE_MAX_ANISOTROPY_EXT, level);
	}
}

// First mip level of a mipmapped image within the size cap (0 if the base
// level fits). Dropping levels keeps compressed data compressed and costs
// nothing, unlike resizing.
static int _base_level_within(const Ref<Image> &p_image, int p_max_size) {
	int w = p_image->get_width();
	int h = p_image->get_height();
	int levels = p_image->get_mipmap_count() + 1;
	int base = 0;
	while (base < levels - 1 && (MAX(1, w >> base) > p_max_size || MAX(1, h >> base) > p_max_size)) {
		base++;
	}
	return base;
}

// DXT1/3/5 uploaded as they are, 4-8x smaller in video memory and on the
// bus than decompressed RGBA. Only when nothing needs the pixels: the
// image is power-of-two and, for a mipmapped texture, carries its own mip
// chain (padding, resizing and mip generation work on uncompressed data).
// Above the size cap, top mip levels are dropped. Returns false to use the
// decompressing path.
bool RasterizerStorageGLFF::_texture_upload_compressed(Texture *p_texture, const Ref<Image> &p_image, int p_level) {
	if (!texture_config.has_s3tc || p_level != 0 || p_texture->is_render_target) {
		return false;
	}
	GLenum gl_format;
	switch (p_image->get_format()) {
		case Image::FORMAT_DXT1:
			gl_format = GLFF_COMPRESSED_RGBA_S3TC_DXT1_EXT;
			break;
		case Image::FORMAT_DXT3:
			gl_format = GLFF_COMPRESSED_RGBA_S3TC_DXT3_EXT;
			break;
		case Image::FORMAT_DXT5:
			gl_format = GLFF_COMPRESSED_RGBA_S3TC_DXT5_EXT;
			break;
		default:
			return false;
	}
	int w = p_image->get_width();
	int h = p_image->get_height();
	if ((int)_next_pot(w) != w || (int)_next_pot(h) != h) {
		return false;
	}
	bool want_mipmaps = p_texture->flags & VS::TEXTURE_FLAG_MIPMAPS;
	if (want_mipmaps && !p_image->has_mipmaps()) {
		return false;
	}
	int max_size = texture_config.max_size();
	int base = want_mipmaps ? _base_level_within(p_image, max_size) : 0;
	if (MAX(1, w >> base) > max_size || MAX(1, h >> base) > max_size) {
		return false; // no smaller level to use: decompress and resize
	}
	int levels = want_mipmaps ? p_image->get_mipmap_count() + 1 - base : 1;

	glBindTexture(GL_TEXTURE_2D, p_texture->tex_id);
	for (int i = 0; i < 32 && glGetError() != GL_NO_ERROR; i++) {
	}
	PoolVector<uint8_t> data = p_image->get_data();
	PoolVector<uint8_t>::Read r = data.read();
	int uploaded = 0;
	for (int i = 0; i < levels; i++) {
		int ofs, size, mw, mh;
		p_image->get_mipmap_offset_size_and_dimensions(base + i, ofs, size, mw, mh);
		// Image reports the dimensions of levels below 4x4 clamped to the
		// DXT block size; GL needs the real ones (2x2, 1x1), or the texture
		// is incomplete and samples white. The data size is the same.
		mw = MAX(1, w >> (base + i));
		mh = MAX(1, h >> (base + i));
		glCompressedTexImage2D(GL_TEXTURE_2D, i, gl_format, mw, mh, 0, size, r.ptr() + ofs);
		uploaded += size;
	}
	if (glGetError() != GL_NO_ERROR) {
		return false; // driver refused: decompress instead (re-specifies level 0)
	}

	p_texture->cached_image = texture_config.keep_original ? p_image : Ref<Image>();
	p_texture->gl_alloc_width = MAX(1, w >> base);
	p_texture->gl_alloc_height = MAX(1, h >> base);
	// Also when the image came in already shrunk (_texture_fit_to_limit()).
	p_texture->gl_resized_pot = base > 0 || p_texture->gl_alloc_width < p_texture->width || p_texture->gl_alloc_height < p_texture->height;
	p_texture->gl_mipmap_levels = levels;
	p_texture->gl_storage_allocated = true;
	p_texture->data_size = data.size();
	track_texture_mem(p_texture->gl_mem_size, uploaded);
	_texture_apply_params(p_texture);
	return true;
}

// RGBE9995 has no Image::resize(); decode straight to RGBA8 at the target
// size (box filter), so the full-size RGBA8 copy never exists.
static Ref<Image> _rgbe_to_rgba8_resized(const Ref<Image> &p_image, int p_w, int p_h) {
	int sw = p_image->get_width();
	int sh = p_image->get_height();
	PoolVector<uint8_t> src = p_image->get_data();
	PoolVector<uint8_t> dst;
	dst.resize(p_w * p_h * 4);
	{
		PoolVector<uint8_t>::Read r = src.read();
		PoolVector<uint8_t>::Write w = dst.write();
		const uint32_t *s = (const uint32_t *)r.ptr();
		for (int y = 0; y < p_h; y++) {
			int y0 = y * sh / p_h;
			int y1 = MAX(y0 + 1, (y + 1) * sh / p_h);
			for (int x = 0; x < p_w; x++) {
				int x0 = x * sw / p_w;
				int x1 = MAX(x0 + 1, (x + 1) * sw / p_w);
				Color sum(0, 0, 0, 0);
				for (int sy = y0; sy < y1; sy++) {
					for (int sx = x0; sx < x1; sx++) {
						sum += Color::from_rgbe9995(s[sy * sw + sx]);
					}
				}
				uint32_t c = (sum / (float)((x1 - x0) * (y1 - y0))).to_rgba32();
				uint8_t *o = w.ptr() + (y * p_w + x) * 4;
				o[0] = c >> 24;
				o[1] = c >> 16;
				o[2] = c >> 8;
				o[3] = c;
			}
		}
	}
	Ref<Image> out;
	out.instance();
	out->create(p_w, p_h, false, Image::FORMAT_RGBA8, dst);
	return out;
}

// An image above the size cap, shrunk now to what _texture_upload() would
// make of it, before it is kept (upload on first use) or converted. Without
// this every pending 1024x1024 image holds 4 MB until the first frame, and
// RGBE/float images are converted to RGBA8 at full size. Mipmapped images
// start at the first level within the cap (no resampling, DXT stays
// compressed); others are resized to the capped POT size. The uploads mark
// the storage as resized (gl_resized_pot), so UVs stay logical.
// keep_original (the editor) keeps the image as it is.
Ref<Image> RasterizerStorageGLFF::_texture_fit_to_limit(const Texture *p_texture, const Ref<Image> &p_image) const {
	int w = p_image->get_width();
	int h = p_image->get_height();
	int max_size = texture_config.max_size();
	if (texture_config.keep_original || p_texture->is_render_target || (w <= max_size && h <= max_size)) {
		return p_image;
	}

	if (p_image->has_mipmaps()) {
		int base = _base_level_within(p_image, max_size);
		int bw = MAX(1, w >> base);
		int bh = MAX(1, h >> base);
		if (base > 0 && bw <= max_size && bh <= max_size) {
			int ofs, size, mw, mh;
			p_image->get_mipmap_offset_size_and_dimensions(base, ofs, size, mw, mh);
			PoolVector<uint8_t> src = p_image->get_data();
			PoolVector<uint8_t> dst;
			dst.resize(src.size() - ofs);
			{
				PoolVector<uint8_t>::Read r = src.read();
				PoolVector<uint8_t>::Write wr = dst.write();
				memcpy(wr.ptr(), r.ptr() + ofs, dst.size());
			}
			Ref<Image> out;
			out.instance();
			out->create(bw, bh, true, p_image->get_format(), dst);
			if (!out->empty()) {
				return out;
			}
		}
	}

	// POT, so the upload takes exact-size storage (never padding), both
	// sides halved together until the larger fits (a 1024x512 sky becomes
	// 512x256, not 512x512).
	int cap = (int)_next_pot(max_size);
	if (cap > max_size) {
		cap >>= 1;
	}
	int tw = (int)_next_pot(w);
	int th = (int)_next_pot(h);
	while (tw > cap || th > cap) {
		tw = MAX(1, tw >> 1);
		th = MAX(1, th >> 1);
	}
	Image::Format format = p_image->get_format();
	if (format == Image::FORMAT_RGBE9995 && !p_image->has_mipmaps()) {
		return _rgbe_to_rgba8_resized(p_image, tw, th);
	}
	bool resizable = (format >= Image::FORMAT_L8 && format <= Image::FORMAT_RGBA8) || (format >= Image::FORMAT_RF && format <= Image::FORMAT_RGBAH);
	if (!resizable) {
		return p_image; // compressed without mipmaps etc.: shrunk at upload
	}
	Ref<Image> out = p_image->duplicate(); // shares the pixels; resize() reads them
	out->clear_mipmaps();
	out->resize(tw, th, Image::INTERPOLATE_BILINEAR);
	return out;
}

// Upload on first use (see Texture::upload_pending): keep the image, upload
// at the first glff_bind_texture(). Render targets and layered/3D levels
// are uploaded at once.
// Mean colour of level 0 from at most 32x32 samples; false for compressed
// formats (no CPU decode on the oldest targets).
static bool _image_average(const Ref<Image> &p_image, Color &r_average) {
	if (p_image.is_null() || p_image->empty() || p_image->is_compressed()) {
		return false;
	}
	Ref<Image> img = p_image;
	int w = img->get_width();
	int h = img->get_height();
	int sx = MAX(1, w / 32);
	int sy = MAX(1, h / 32);
	Color sum(0, 0, 0, 0);
	int n = 0;
	img->lock();
	for (int y = sy / 2; y < h; y += sy) {
		for (int x = sx / 2; x < w; x += sx) {
			Color c = img->get_pixel(x, y);
			sum.r += c.r;
			sum.g += c.g;
			sum.b += c.b;
			sum.a += c.a;
			n++;
		}
	}
	img->unlock();
	if (n == 0) {
		return false;
	}
	r_average = Color(sum.r / n, sum.g / n, sum.b / n, sum.a / n);
	return true;
}

void RasterizerStorageGLFF::texture_set_data(RID p_texture, const Ref<Image> &p_image, int p_level) {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!texture);
	ERR_FAIL_COND(p_image.is_null());

	Ref<Image> img = p_level == 0 ? _texture_fit_to_limit(texture, p_image) : p_image;
	if (p_level == 0) {
		texture->average_valid = _image_average(img, texture->average);
	}

	if (texture_config.upload_on_first_use && p_level == 0 && !texture->is_render_target) {
		// A duplicate shares the pixel data until written.
		texture->cached_image = img == p_image ? Ref<Image>(p_image->duplicate()) : img;
		texture->upload_pending = true;
		return;
	}
	texture->upload_pending = false;
	_texture_upload(texture, img, p_level);
}

void RasterizerStorageGLFF::texture_upload_pending(Texture *p_texture) {
	p_texture->upload_pending = false;
	if (p_texture->cached_image.is_valid()) {
		// The upload keeps it only with keep_original.
		Ref<Image> img = p_texture->cached_image;
		p_texture->cached_image.unref();
		_texture_upload(p_texture, img, 0);
	}
}

Ref<Image> RasterizerStorageGLFF::_texture_read_back(Texture *p_texture, bool p_logical_size) const {
	if (!p_texture->tex_id || !p_texture->gl_storage_allocated || p_texture->width <= 0 || p_texture->height <= 0) {
		return Ref<Image>();
	}
	int aw = p_texture->gl_alloc_width;
	int ah = p_texture->gl_alloc_height;
	PoolVector<uint8_t> data;
	data.resize(aw * ah * 4);
	{
		PoolVector<uint8_t>::Write w = data.write();
		glBindTexture(GL_TEXTURE_2D, p_texture->tex_id);
		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, w.ptr());
	}
	Ref<Image> img;
	img.instance();
	img->create(aw, ah, false, Image::FORMAT_RGBA8, data);
	if (p_texture->gl_resized_pot) {
		// Resized, or top mip levels dropped: back to the logical size.
		if (p_logical_size) {
			img->resize(p_texture->width, p_texture->height, Image::INTERPOLATE_BILINEAR);
		}
	} else if (aw != (int)p_texture->width || ah != (int)p_texture->height) {
		img->crop(p_texture->width, p_texture->height); // padding
	}
	return img;
}

Ref<Image> RasterizerStorageGLFF::texture_cpu_image(Texture *p_texture, bool p_logical_size) const {
	if (p_texture->cached_image.is_valid()) {
		const Ref<Image> &kept = p_texture->cached_image;
		if (!p_logical_size || (kept->get_width() == (int)p_texture->width && kept->get_height() == (int)p_texture->height)) {
			return kept;
		}
		// Kept shrunk (_texture_fit_to_limit()): back to the logical size.
		Ref<Image> img = kept->duplicate();
		if (img->is_compressed()) {
			img->decompress();
		}
		img->clear_mipmaps();
		Image::Format format = img->get_format();
		if (!((format >= Image::FORMAT_L8 && format <= Image::FORMAT_RGBA8) || (format >= Image::FORMAT_RF && format <= Image::FORMAT_RGBAH))) {
			img->convert(Image::FORMAT_RGBA8);
		}
		img->resize(p_texture->width, p_texture->height, Image::INTERPOLATE_BILINEAR);
		return img;
	}
	if (p_texture->is_render_target) {
		return Ref<Image>();
	}
	return _texture_read_back(p_texture, p_logical_size);
}

void RasterizerStorageGLFF::_texture_upload(Texture *texture, const Ref<Image> &p_image, int p_level) {
	if (_texture_upload_compressed(texture, p_image, p_level)) {
		return;
	}

	Ref<Image> img = p_image->duplicate();

	GLenum gl_format, gl_internal_format, gl_type;
	_get_gl_format(texture->format, img, gl_format, gl_internal_format, gl_type);

	bool want_mipmaps = (texture->flags & VS::TEXTURE_FLAG_MIPMAPS) && p_level == 0;
	// 16-bit budget: mipmapped textures (3D surfaces), or with "All" every
	// colour texture. Fonts (L8/LA8) and render targets keep full precision.
	// RGBA picks its layout from the alpha: 5551 keeps 5-bit colour for
	// opaque and cut-out images, 4444 is only for blended alpha.
	if (texture_config.use_16bit && (want_mipmaps || texture_config.use_16bit_all) && !texture->is_render_target) {
		if (gl_internal_format == GL_RGBA) {
			gl_internal_format = img->detect_alpha() == Image::ALPHA_BLEND ? GL_RGBA4 : GL_RGB5_A1;
		} else if (gl_internal_format == GL_RGB) {
			gl_internal_format = GL_RGB5;
		}
	}

	glBindTexture(GL_TEXTURE_2D, texture->tex_id);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

	// With keep_original (the editor) the image stays for texture_get_data()
	// and re-uploads; otherwise those read the texture back from GL.
	texture->cached_image = texture_config.keep_original ? img : Ref<Image>();

	int img_w = img->get_width();
	int img_h = img->get_height();
	uint32_t pot_w = storage_size(img_w);
	uint32_t pot_h = storage_size(img_h);
	int max_size = texture_config.max_size();
	bool npot = (int)pot_w != img_w || (int)pot_h != img_h;

	// POT and mipmapped above the cap: drop top levels instead of resizing.
	int base = 0;
	if (!npot && want_mipmaps && img->has_mipmaps()) {
		base = _base_level_within(img, max_size);
	}
	bool too_big = MAX(1, (int)pot_w >> base) > max_size || MAX(1, (int)pot_h >> base) > max_size;
	if (too_big) {
		base = 0;
	}
	// Padding (below) only works for clamped, single-level textures:
	// repeating would show the padding and mip levels would blend it in.
	bool resize = too_big || (npot && (texture->flags & (VS::TEXTURE_FLAG_REPEAT | VS::TEXTURE_FLAG_MIPMAPS)));

	if (!resize && npot) {
		// godot-ports#40: fill the POT-allocated storage's top-left
		// sub-rect; a glTexImage2D at a non-POT size fails outright on
		// GL 1.2 drivers without GL_ARB_texture_non_power_of_two.
		if (!texture->gl_storage_allocated || pot_w > texture->gl_alloc_width || pot_h > texture->gl_alloc_height || texture->gl_resized_pot || texture->gl_mipmap_levels > 1 || texture->gl_internal_format_cache != gl_internal_format) {
			texture->gl_alloc_width = pot_w;
			texture->gl_alloc_height = pot_h;
			texture->gl_internal_format_cache = gl_internal_format;
			glTexImage2D(GL_TEXTURE_2D, p_level, gl_internal_format, texture->gl_alloc_width, texture->gl_alloc_height, 0, gl_format, gl_type, nullptr);
			texture->gl_storage_allocated = true;
		}
		PoolVector<uint8_t> data = img->get_data();
		PoolVector<uint8_t>::Read r = data.read();
		glTexSubImage2D(GL_TEXTURE_2D, p_level, 0, 0, img_w, img_h, gl_format, gl_type, r.ptr());
		texture->gl_resized_pot = false;
		texture->gl_mipmap_levels = 1;
		texture->data_size = data.size();
		track_texture_mem(texture->gl_mem_size, estimate_gl_mem(texture->gl_alloc_width, texture->gl_alloc_height, gl_internal_format, false));
		_texture_apply_params(texture);
		return;
	}

	// Exact-size storage: the image is POT already, or gets resized to it.
	Ref<Image> up = img;
	bool has_mipmaps = img->has_mipmaps();
	if (resize || (want_mipmaps && !has_mipmaps)) {
		up = img->duplicate();
		if (resize) {
			up->clear_mipmaps();
			up->resize(MIN((int)pot_w, max_size), MIN((int)pot_h, max_size), Image::INTERPOLATE_BILINEAR);
		}
		if (want_mipmaps && !up->has_mipmaps()) {
			up->generate_mipmaps();
		}
	}

	int levels = want_mipmaps ? up->get_mipmap_count() + 1 - base : 1;
	PoolVector<uint8_t> data = up->get_data();
	PoolVector<uint8_t>::Read r = data.read();
	for (int i = 0; i < levels; i++) {
		int ofs, size, w, h;
		up->get_mipmap_offset_size_and_dimensions(base + i, ofs, size, w, h);
		glTexImage2D(GL_TEXTURE_2D, p_level + i, gl_internal_format, w, h, 0, gl_format, gl_type, r.ptr() + ofs);
	}
	texture->gl_internal_format_cache = gl_internal_format;

	texture->gl_alloc_width = MAX(1, up->get_width() >> base);
	texture->gl_alloc_height = MAX(1, up->get_height() >> base);
	texture->gl_resized_pot = resize || base > 0 || texture->gl_alloc_width < texture->width || texture->gl_alloc_height < texture->height;
	texture->gl_mipmap_levels = levels;
	texture->gl_storage_allocated = true;
	texture->data_size = data.size();
	track_texture_mem(texture->gl_mem_size, estimate_gl_mem(texture->gl_alloc_width, texture->gl_alloc_height, gl_internal_format, levels > 1));
	_texture_apply_params(texture);
}

void RasterizerStorageGLFF::texture_set_data_partial(RID p_texture, const Ref<Image> &p_image, int src_x, int src_y, int src_w, int src_h, int dst_x, int dst_y, int p_dst_mip, int p_level) {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!texture);
	ERR_FAIL_COND(p_image.is_null());

	// Not uploaded yet: update the kept image only.
	if (texture->upload_pending && texture->cached_image.is_valid()) {
		Ref<Image> full = texture_cpu_image(texture)->duplicate(); // logical size
		Ref<Image> src = p_image;
		if (src->get_format() != full->get_format()) {
			src = p_image->duplicate();
			if (src->is_compressed()) {
				src->decompress();
			}
			if (full->is_compressed()) {
				full->decompress();
			}
			src->convert(full->get_format());
		}
		full->clear_mipmaps();
		full->blit_rect(src, Rect2(src_x, src_y, src_w, src_h), Point2(dst_x, dst_y));
		texture->cached_image = _texture_fit_to_limit(texture, full);
		return;
	}

	Ref<Image> img = p_image->duplicate();
	GLenum gl_format, gl_internal_format, gl_type;
	_get_gl_format(texture->format, img, gl_format, gl_internal_format, gl_type);

	// Resized or mipmapped storage doesn't map 1:1 onto the image: update
	// the whole image (kept or read back) and upload it again.
	if (texture->gl_resized_pot || texture->gl_mipmap_levels > 1) {
		Ref<Image> base = texture_cpu_image(texture);
		if (base.is_valid()) {
			Ref<Image> full = base->duplicate();
			if (full->is_compressed()) {
				full->decompress();
			}
			full->clear_mipmaps();
			Ref<Image> src = img;
			if (src->get_format() != full->get_format()) {
				if (src->is_compressed()) {
					src->decompress();
				}
				src->convert(full->get_format());
			}
			full->blit_rect(src, Rect2(src_x, src_y, src_w, src_h), Point2(dst_x, dst_y));
			texture_set_data(p_texture, full, p_level);
			return;
		}
	}

	Ref<Image> region = img->get_rect(Rect2(src_x, src_y, src_w, src_h));
	glBindTexture(GL_TEXTURE_2D, texture->tex_id);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	PoolVector<uint8_t> data = region->get_data();
	PoolVector<uint8_t>::Read r = data.read();
	glTexSubImage2D(GL_TEXTURE_2D, p_dst_mip, dst_x, dst_y, src_w, src_h, gl_format, gl_type, r.ptr());
}

Ref<Image> RasterizerStorageGLFF::texture_get_data(RID p_texture, int p_level) const {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!texture, Ref<Image>());

	// Viewport textures (e.g. get_viewport().get_texture().get_data() for
	// screenshots). Rows are returned bottom-up, as GL stores them -- same
	// as GLES2, so the usual flip_y() applies.
	if (texture->is_render_target) {
		int w = texture->width;
		int h = texture->height;
		if (w <= 0 || h <= 0) {
			return Ref<Image>();
		}
		PoolVector<uint8_t> data;
		data.resize(w * h * 4);
		glPixelStorei(GL_PACK_ALIGNMENT, 1);

		if (texture->rt_direct_to_screen) {
			// The root viewport only exists in the window. By the time a
			// script asks, the frame has been swapped, so read the front
			// buffer: the last presented frame.
			PoolVector<uint8_t>::Write w_ptr = data.write();
			glReadBuffer(GL_FRONT);
			glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, w_ptr.ptr());
			glReadBuffer(GL_BACK);
		} else {
			// Captured (padded) copy: read the whole allocation, crop.
			int aw = texture->gl_alloc_width > 0 ? texture->gl_alloc_width : w;
			int ah = texture->gl_alloc_height > 0 ? texture->gl_alloc_height : h;
			PoolVector<uint8_t> full;
			full.resize(aw * ah * 4);
			{
				PoolVector<uint8_t>::Write fw = full.write();
				glBindTexture(GL_TEXTURE_2D, texture->tex_id);
				glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, fw.ptr());
			}
			PoolVector<uint8_t>::Read fr = full.read();
			PoolVector<uint8_t>::Write w_ptr = data.write();
			for (int y = 0; y < h; y++) {
				memcpy(w_ptr.ptr() + y * w * 4, fr.ptr() + y * aw * 4, w * 4);
			}
		}

		Ref<Image> img;
		img.instance();
		img->create(w, h, false, Image::FORMAT_RGBA8, data);
		return img;
	}

	// The kept image (editor, or not uploaded yet), else a GL read-back
	// of level 0, as GLES2 does when it doesn't keep originals.
	return texture_cpu_image(texture);
}

void RasterizerStorageGLFF::texture_set_flags(RID p_texture, uint32_t p_flags) {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!texture);
	uint32_t old_flags = texture->flags;
	texture->flags = p_flags;

	// Repeat and mipmaps decide between padded and resized storage, and
	// whether mip levels exist, so re-upload when they change.
	const uint32_t layout_flags = VS::TEXTURE_FLAG_REPEAT | VS::TEXTURE_FLAG_MIPMAPS;
	if (texture->upload_pending) {
		return; // applied at the upload
	}
	if (((old_flags ^ p_flags) & layout_flags) && !texture->is_render_target) {
		Ref<Image> img = texture_cpu_image(texture);
		if (img.is_valid()) {
			texture_set_data(p_texture, img);
			return;
		}
	}

	glBindTexture(GL_TEXTURE_2D, texture->tex_id);
	_texture_apply_params(texture);
}

uint32_t RasterizerStorageGLFF::texture_get_flags(RID p_texture) const {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!texture, 0);
	return texture->flags;
}

Image::Format RasterizerStorageGLFF::texture_get_format(RID p_texture) const {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!texture, Image::FORMAT_L8);
	return texture->format;
}

VS::TextureType RasterizerStorageGLFF::texture_get_type(RID p_texture) const {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!texture, VS::TEXTURE_TYPE_2D);
	return texture->type;
}

uint32_t RasterizerStorageGLFF::texture_get_texid(RID p_texture) const {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!texture, 0);
	return texture->tex_id;
}

uint32_t RasterizerStorageGLFF::texture_get_width(RID p_texture) const {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!texture, 0);
	return texture->width;
}

uint32_t RasterizerStorageGLFF::texture_get_height(RID p_texture) const {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!texture, 0);
	return texture->height;
}

uint32_t RasterizerStorageGLFF::texture_get_depth(RID p_texture) const {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND_V(!texture, 0);
	return texture->depth;
}

void RasterizerStorageGLFF::texture_set_size_override(RID p_texture, int p_width, int p_height, int p_depth_3d) {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!texture);
	texture->width = p_width;
	texture->height = p_height;
	// Stored smaller than the new logical size (cut at export, see the
	// export_budget module): sampled as resized, UVs stay logical.
	if (texture->gl_storage_allocated && (texture->gl_alloc_width < texture->width || texture->gl_alloc_height < texture->height)) {
		texture->gl_resized_pot = true;
	}
}

void RasterizerStorageGLFF::texture_bind(RID p_texture, uint32_t p_texture_no) {
	Texture *texture = texture_owner.getornull(p_texture);
	ERR_FAIL_COND(!texture);
	glActiveTexture(GL_TEXTURE0 + p_texture_no);
	glBindTexture(GL_TEXTURE_2D, texture->tex_id);
}

/* MESH */

RID RasterizerStorageGLFF::mesh_create() {
	Mesh *mesh = memnew(Mesh);
	return mesh_owner.make_rid(mesh);
}

// Reconstructs the same per-attribute byte offsets/strides
// VisualServer::mesh_surface_make_offsets_from_format() used to pack the
// raw p_array this mesh was handed (that function is the authoritative
// wire layout, shared by every backend regardless of which compression
// flags a given surface's format uses -- it isn't GLFF-specific). Ported
// locally rather than called back into the VisualServer singleton,
// matching the existing precedent in this codebase: GLES2/GLES3's own
// mesh_add_surface() do the same local reconstruction instead of reaching
// up into servers/ from drivers/.
//
// rendering/misc/mesh_storage/split_stream defaults to (and in practice
// always is) false, so every attribute after ARRAY_INDEX shares one
// combined per-vertex stride (positions_stride + attributes_stride) --
// this only matters for the ARRAY_VERTEX/use_split_stream special case,
// kept here for correctness in case that project setting is ever flipped.
static void _mesh_surface_make_offsets(uint32_t p_format, int p_vertex_len, uint32_t *r_offsets, uint32_t *r_strides) {
	bool use_split_stream = GLOBAL_GET("rendering/misc/mesh_storage/split_stream") && !(p_format & VS::ARRAY_FLAG_USE_DYNAMIC_UPDATE);

	int attributes_base_offset = 0;
	int attributes_stride = 0;
	int positions_stride = 0;

	for (int i = 0; i < VS::ARRAY_MAX; i++) {
		r_offsets[i] = 0;

		if (!(p_format & (1 << i))) {
			continue;
		}

		int elem_size = 0;

		switch (i) {
			case VS::ARRAY_VERTEX: {
				elem_size = (p_format & VS::ARRAY_FLAG_USE_2D_VERTICES) ? 2 : 3;
				elem_size *= (p_format & VS::ARRAY_COMPRESS_VERTEX) ? sizeof(int16_t) : sizeof(float);
				if (elem_size == 6) {
					elem_size = 8;
				}
				r_offsets[i] = 0;
				positions_stride = elem_size;
				attributes_base_offset = use_split_stream ? elem_size * p_vertex_len : elem_size;
			} break;
			case VS::ARRAY_NORMAL: {
				if (p_format & VS::ARRAY_FLAG_USE_OCTAHEDRAL_COMPRESSION) {
					if ((p_format & VS::ARRAY_COMPRESS_NORMAL) && (p_format & VS::ARRAY_FORMAT_TANGENT) && (p_format & VS::ARRAY_COMPRESS_TANGENT)) {
						elem_size = sizeof(uint8_t) * 2;
					} else {
						elem_size = sizeof(uint16_t) * 2;
					}
				} else {
					elem_size = (p_format & VS::ARRAY_COMPRESS_NORMAL) ? sizeof(uint32_t) : sizeof(float) * 3;
				}
				r_offsets[i] = attributes_base_offset + attributes_stride;
				attributes_stride += elem_size;
			} break;
			case VS::ARRAY_TANGENT: {
				if (p_format & VS::ARRAY_FLAG_USE_OCTAHEDRAL_COMPRESSION) {
					if ((p_format & VS::ARRAY_COMPRESS_TANGENT) && (p_format & VS::ARRAY_FORMAT_NORMAL) && (p_format & VS::ARRAY_COMPRESS_NORMAL)) {
						elem_size = sizeof(uint8_t) * 2;
					} else {
						elem_size = sizeof(uint16_t) * 2;
					}
				} else {
					elem_size = (p_format & VS::ARRAY_COMPRESS_TANGENT) ? sizeof(uint32_t) : sizeof(float) * 4;
				}
				r_offsets[i] = attributes_base_offset + attributes_stride;
				attributes_stride += elem_size;
			} break;
			case VS::ARRAY_COLOR: {
				elem_size = (p_format & VS::ARRAY_COMPRESS_COLOR) ? sizeof(uint32_t) : sizeof(float) * 4;
				r_offsets[i] = attributes_base_offset + attributes_stride;
				attributes_stride += elem_size;
			} break;
			case VS::ARRAY_TEX_UV: {
				elem_size = (p_format & VS::ARRAY_COMPRESS_TEX_UV) ? sizeof(uint32_t) : sizeof(float) * 2;
				r_offsets[i] = attributes_base_offset + attributes_stride;
				attributes_stride += elem_size;
			} break;
			case VS::ARRAY_TEX_UV2: {
				elem_size = (p_format & VS::ARRAY_COMPRESS_TEX_UV2) ? sizeof(uint32_t) : sizeof(float) * 2;
				r_offsets[i] = attributes_base_offset + attributes_stride;
				attributes_stride += elem_size;
			} break;
			case VS::ARRAY_WEIGHTS: {
				elem_size = (p_format & VS::ARRAY_COMPRESS_WEIGHTS) ? sizeof(uint16_t) * 4 : sizeof(float) * 4;
				r_offsets[i] = attributes_base_offset + attributes_stride;
				attributes_stride += elem_size;
			} break;
			case VS::ARRAY_BONES: {
				elem_size = (p_format & VS::ARRAY_FLAG_USE_16_BIT_BONES) ? sizeof(uint16_t) * 4 : sizeof(uint32_t);
				r_offsets[i] = attributes_base_offset + attributes_stride;
				attributes_stride += elem_size;
			} break;
			case VS::ARRAY_INDEX: {
				continue; // index buffer is its own separate array, not interleaved here
			}
			default: {
			} break;
		}
	}

	if (use_split_stream) {
		r_strides[VS::ARRAY_VERTEX] = positions_stride;
		for (int i = 1; i < VS::ARRAY_MAX - 1; i++) {
			r_strides[i] = attributes_stride;
		}
	} else {
		for (int i = 0; i < VS::ARRAY_MAX - 1; i++) {
			r_strides[i] = positions_stride + attributes_stride;
		}
	}
}

// godot-ports#26 perf fix: vertex/index data (and therefore mesh
// topology) may be changing -- drop the cached shadow-volume
// edge-adjacency (see _build_shadow_volume_triangles() in
// rasterizer_scene_glff.cpp) so it gets rebuilt from the new data
// on next use instead of silently reusing stale topology.
// godot-ports#49/#50: the normal-cone clusters and ring-cull cache are
// functions of the same triangle/normal data. Also used when blend
// shapes move the vertices.
static void _surface_reset_shadow_caches(RasterizerStorageGLFF::Surface *surface) {
	surface->shadow_topology_built = false;
	surface->shadow_tri_indices.clear();
	surface->shadow_edges.clear();
	surface->shadow_tri_edges.clear();
	surface->shadow_cluster_built = false;
	surface->shadow_cluster_tri_order.clear();
	surface->shadow_ring_built = false;
	surface->shadow_ring_tri_start.clear();
	surface->shadow_ring_tri_count.clear();
	surface->shadow_ring_min_cos_from_y.clear();
	surface->shadow_ring_max_cos_from_y.clear();
	surface->shadow_ring_has_degenerate.clear();
}

void RasterizerStorageGLFF::_decode_surface_arrays(Surface *surface) {
	uint32_t p_format = surface->format;
	int p_vertex_count = surface->vertex_count;

	_surface_reset_shadow_caches(surface);

	surface->has_normals = (p_format & VS::ARRAY_FORMAT_NORMAL) != 0;
	surface->has_colors = (p_format & VS::ARRAY_FORMAT_COLOR) != 0;
	surface->colors_tint_valid = false;
	surface->vertices_grown_valid = false;
	surface->vbo_dirty = true;
	surface->has_uvs = (p_format & VS::ARRAY_FORMAT_TEX_UV) != 0;
	surface->has_uv2 = (p_format & VS::ARRAY_FORMAT_TEX_UV2) != 0;
	surface->has_tangents = (p_format & VS::ARRAY_FORMAT_TANGENT) && surface->has_normals;
	surface->dot3_light_valid = false;
	surface->dot3_light.clear();
	surface->tangents.clear();
	surface->tangent_signs.clear();
	surface->tangents_decoded = false;

	if (!(p_vertex_count > 0 && (p_format & VS::ARRAY_FORMAT_VERTEX))) {
		return;
	}

	uint32_t offsets[VS::ARRAY_MAX];
	uint32_t strides[VS::ARRAY_MAX];
	_mesh_surface_make_offsets(p_format, p_vertex_count, offsets, strides);

	PoolVector<uint8_t>::Read r = surface->array.read();
	const uint8_t *base = r.ptr();

	surface->vertices.resize(p_vertex_count);
	PoolVector<Vector3>::Write vw = surface->vertices.write();

	PoolVector<Vector3>::Write nw;
	if (surface->has_normals) {
		surface->normals.resize(p_vertex_count);
		nw = surface->normals.write();
	}
	PoolVector<uint32_t>::Write cw;
	if (surface->has_colors) {
		surface->colors.resize(p_vertex_count);
		cw = surface->colors.write();
	}
	PoolVector<Vector2>::Write uw;
	if (surface->has_uvs) {
		surface->uvs.resize(p_vertex_count);
		uw = surface->uvs.write();
	}
	PoolVector<Vector2>::Write u2w;
	if (surface->has_uv2) {
		surface->uv2.resize(p_vertex_count);
		u2w = surface->uv2.write();
	}

	bool normal_octahedral = (p_format & VS::ARRAY_FLAG_USE_OCTAHEDRAL_COMPRESSION) != 0;
	bool normal_packed_byte = normal_octahedral && (p_format & VS::ARRAY_COMPRESS_NORMAL) && (p_format & VS::ARRAY_FORMAT_TANGENT) && (p_format & VS::ARRAY_COMPRESS_TANGENT);

	for (int i = 0; i < p_vertex_count; i++) {
		const uint8_t *vptr = base + offsets[VS::ARRAY_VERTEX] + i * strides[VS::ARRAY_VERTEX];
		// 2D meshes (MeshInstance2D, CPUParticles2D) store only x and y.
		bool vertices_2d = (p_format & VS::ARRAY_FLAG_USE_2D_VERTICES) != 0;
		if (p_format & VS::ARRAY_COMPRESS_VERTEX) {
			const uint16_t *h = (const uint16_t *)vptr;
			vw[i] = Vector3(Math::half_to_float(h[0]), Math::half_to_float(h[1]), vertices_2d ? 0.0f : Math::half_to_float(h[2]));
		} else {
			const float *f = (const float *)vptr;
			vw[i] = Vector3(f[0], f[1], vertices_2d ? 0.0f : f[2]);
		}

		if (surface->has_normals) {
			const uint8_t *nptr = base + offsets[VS::ARRAY_NORMAL] + i * strides[VS::ARRAY_NORMAL];
			if (normal_octahedral) {
				Vector2 oct;
				if (normal_packed_byte) {
					const int8_t *b = (const int8_t *)nptr;
					oct = Vector2(b[0] / 127.0f, b[1] / 127.0f);
				} else {
					const int16_t *s = (const int16_t *)nptr;
					oct = Vector2(s[0] / 32767.0f, s[1] / 32767.0f);
				}
				nw[i] = VisualServer::oct_to_norm(oct);
			} else if (p_format & VS::ARRAY_COMPRESS_NORMAL) {
				const int8_t *b = (const int8_t *)nptr;
				nw[i] = Vector3(b[0] / 127.0f, b[1] / 127.0f, b[2] / 127.0f);
			} else {
				const float *f = (const float *)nptr;
				nw[i] = Vector3(f[0], f[1], f[2]);
			}
		}


		if (surface->has_colors) {
			const uint8_t *cptr = base + offsets[VS::ARRAY_COLOR] + i * strides[VS::ARRAY_COLOR];
			if (p_format & VS::ARRAY_COMPRESS_COLOR) {
				memcpy(&cw[i], cptr, 4);
			} else {
				const float *f = (const float *)cptr;
				cw[i] = glff_pack_rgba8(Color(f[0], f[1], f[2], f[3]));
			}
		}

		if (surface->has_uvs) {
			const uint8_t *uptr = base + offsets[VS::ARRAY_TEX_UV] + i * strides[VS::ARRAY_TEX_UV];
			if (p_format & VS::ARRAY_COMPRESS_TEX_UV) {
				const uint16_t *h = (const uint16_t *)uptr;
				uw[i] = Vector2(Math::half_to_float(h[0]), Math::half_to_float(h[1]));
			} else {
				const float *f = (const float *)uptr;
				uw[i] = Vector2(f[0], f[1]);
			}
		}

		if (surface->has_uv2) {
			const uint8_t *u2ptr = base + offsets[VS::ARRAY_TEX_UV2] + i * strides[VS::ARRAY_TEX_UV2];
			if (p_format & VS::ARRAY_COMPRESS_TEX_UV2) {
				const uint16_t *h = (const uint16_t *)u2ptr;
				u2w[i] = Vector2(Math::half_to_float(h[0]), Math::half_to_float(h[1]));
			} else {
				const float *f = (const float *)u2ptr;
				u2w[i] = Vector2(f[0], f[1]);
			}
		}
	}
}

void RasterizerStorageGLFF::mesh_add_surface(RID p_mesh, uint32_t p_format, VS::PrimitiveType p_primitive, const PoolVector<uint8_t> &p_array, int p_vertex_count, const PoolVector<uint8_t> &p_index_array, int p_index_count, const AABB &p_aabb, const Vector<PoolVector<uint8_t>> &p_blend_shapes, const Vector<AABB> &p_bone_aabbs) {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!mesh);

	Surface *surface = memnew(Surface);
	surface->format = p_format;
	surface->primitive = p_primitive;
	surface->array = p_array;
	surface->vertex_count = p_vertex_count;
	surface->index_array = p_index_array;
	surface->index_count = p_index_count;
	surface->aabb = p_aabb;
	surface->blend_shapes = p_blend_shapes;
	surface->bone_aabbs = p_bone_aabbs;

	_decode_surface_arrays(surface);
	_decode_blend_shapes(surface);

	mesh->surfaces.push_back(surface);
	if (surface->blend_vertices.size()) {
		_mesh_queue_blend_update(mesh);
	}
	mesh->instance_change_notify(true, true);
}

Vector<RasterizerStorageGLFF::TextureMemory> RasterizerStorageGLFF::get_texture_list(int p_max) const {
	struct BytesCompare {
		bool operator()(const TextureMemory &a, const TextureMemory &b) const { return a.bytes > b.bytes; }
	};
	Vector<TextureMemory> list;
	List<RID> owned;
	texture_owner.get_owned_list(&owned);
	for (List<RID>::Element *E = owned.front(); E; E = E->next()) {
		const Texture *t = texture_owner.getornull(E->get());
		if (!t || !t->gl_mem_size) {
			continue;
		}
		TextureMemory m;
		m.path = t->path;
		m.width = t->width;
		m.height = t->height;
		m.alloc_width = t->gl_alloc_width;
		m.alloc_height = t->gl_alloc_height;
		m.bytes = t->gl_mem_size;
		m.render_target = t->is_render_target;
		list.push_back(m);
	}
	list.sort_custom<BytesCompare>();
	if (p_max > 0 && list.size() > p_max) {
		list.resize(p_max);
	}
	return list;
}

RasterizerStorageGLFF::MeshMemory RasterizerStorageGLFF::get_mesh_memory() const {
	MeshMemory m;
	List<RID> owned;
	mesh_owner.get_owned_list(&owned);
	for (List<RID>::Element *E = owned.front(); E; E = E->next()) {
		const Mesh *mesh = mesh_owner.getornull(E->get());
		if (!mesh) {
			continue;
		}
		m.meshes++;
		for (int i = 0; i < mesh->surfaces.size(); i++) {
			const Surface *s = mesh->surfaces[i];
			m.surfaces++;
			m.vertices += s->vertex_count;
			m.raw += s->array.size() + s->index_array.size();
			m.decoded += (uint64_t)(s->vertices.size() + s->normals.size() + s->tangents.size() + s->dot3_light.size()) * sizeof(Vector3);
			m.decoded += (uint64_t)(s->uvs.size() + s->uv2.size()) * sizeof(Vector2);
			m.decoded += (uint64_t)(s->colors.size() + s->colors_tinted.size() + s->tangent_signs.size()) * 4;
			m.decoded += (uint64_t)s->vertices_grown.size() * sizeof(Vector3);
			for (int j = 0; j < s->blend_shapes.size(); j++) {
				m.blend += s->blend_shapes[j].size();
			}
			for (int j = 0; j < s->blend_vertices.size(); j++) {
				m.blend += (uint64_t)s->blend_vertices[j].size() * sizeof(Vector3);
			}
			for (int j = 0; j < s->blend_normals.size(); j++) {
				m.blend += (uint64_t)s->blend_normals[j].size() * sizeof(Vector3);
			}
			m.blend += (uint64_t)(s->blend_base_vertices.size() + s->blend_base_normals.size()) * sizeof(Vector3);
			m.vbo += s->vbo_mem;
		}
	}
	return m;
}

bool RasterizerStorageGLFF::surface_ensure_tangents(Surface *surface) {
	if (!surface->has_tangents) {
		return false;
	}
	if (surface->tangents_decoded) {
		return true;
	}
	surface->tangents_decoded = true;
	uint32_t p_format = surface->format;
	int count = surface->vertex_count;
	if (count <= 0 || surface->normals.size() != count) {
		surface->has_tangents = false;
		return false;
	}
	uint32_t offsets[VS::ARRAY_MAX];
	uint32_t strides[VS::ARRAY_MAX];
	_mesh_surface_make_offsets(p_format, count, offsets, strides);
	bool normal_packed_byte = (p_format & VS::ARRAY_FLAG_USE_OCTAHEDRAL_COMPRESSION) && (p_format & VS::ARRAY_COMPRESS_NORMAL) && (p_format & VS::ARRAY_FORMAT_TANGENT) && (p_format & VS::ARRAY_COMPRESS_TANGENT);
	PoolVector<uint8_t>::Read r = surface->array.read();
	const uint8_t *base = r.ptr();
	surface->tangents.resize(count);
	surface->tangent_signs.resize(count);
	for (int i = 0; i < count; i++) {
		const uint8_t *tptr = base + offsets[VS::ARRAY_TANGENT] + i * strides[VS::ARRAY_TANGENT];
		Vector3 t;
		float sign = 1.0f;
		if (p_format & VS::ARRAY_FLAG_USE_OCTAHEDRAL_COMPRESSION) {
			Vector2 oct;
			if ((p_format & VS::ARRAY_COMPRESS_TANGENT) && normal_packed_byte) {
				const int8_t *b = (const int8_t *)tptr;
				oct = Vector2(b[0] / 127.0f, b[1] / 127.0f);
			} else {
				const int16_t *s16 = (const int16_t *)tptr;
				oct = Vector2(s16[0] / 32767.0f, s16[1] / 32767.0f);
			}
			t = VisualServer::oct_to_tangent(oct, &sign);
		} else if (p_format & VS::ARRAY_COMPRESS_TANGENT) {
			const int8_t *b = (const int8_t *)tptr;
			t = Vector3(b[0] / 127.0f, b[1] / 127.0f, b[2] / 127.0f);
			sign = b[3] < 0 ? -1.0f : 1.0f;
		} else {
			const float *f = (const float *)tptr;
			t = Vector3(f[0], f[1], f[2]);
			sign = f[3] < 0 ? -1.0f : 1.0f;
		}
		surface->tangents.write[i] = t;
		surface->tangent_signs.write[i] = sign;
	}
	return true;
}

// Blend shapes. Each shape is a full vertex array with the surface's
// format and layout; positions and normals are blended (GLES2 also blends
// tangents; here the bitangent follows the blended normal). Weights live on the Mesh, so all instances of one mesh
// share them, as in GLES2.
void RasterizerStorageGLFF::_decode_blend_shapes(Surface *surface) {
	surface->blend_vertices.clear();
	surface->blend_normals.clear();
	surface->blend_applied = false;

	uint32_t p_format = surface->format;
	int count = surface->vertex_count;
	if (!surface->blend_shapes.size() || count <= 0 || !(p_format & VS::ARRAY_FORMAT_VERTEX)) {
		return;
	}

	uint32_t offsets[VS::ARRAY_MAX];
	uint32_t strides[VS::ARRAY_MAX];
	_mesh_surface_make_offsets(p_format, count, offsets, strides);

	bool vertices_2d = (p_format & VS::ARRAY_FLAG_USE_2D_VERTICES) != 0;
	bool octahedral = (p_format & VS::ARRAY_FLAG_USE_OCTAHEDRAL_COMPRESSION) != 0;
	bool packed_byte = octahedral && (p_format & VS::ARRAY_COMPRESS_NORMAL) && (p_format & VS::ARRAY_FORMAT_TANGENT) && (p_format & VS::ARRAY_COMPRESS_TANGENT);

	for (int si = 0; si < surface->blend_shapes.size(); si++) {
		const PoolVector<uint8_t> &data = surface->blend_shapes[si];
		ERR_CONTINUE(data.size() < surface->array.size());
		PoolVector<uint8_t>::Read r = data.read();
		const uint8_t *base = r.ptr();

		Vector<Vector3> v, n;
		v.resize(count);
		if (surface->has_normals) {
			n.resize(count);
		}

		for (int i = 0; i < count; i++) {
			const uint8_t *vptr = base + offsets[VS::ARRAY_VERTEX] + i * strides[VS::ARRAY_VERTEX];
			if (p_format & VS::ARRAY_COMPRESS_VERTEX) {
				const uint16_t *h = (const uint16_t *)vptr;
				v.write[i] = Vector3(Math::half_to_float(h[0]), Math::half_to_float(h[1]), vertices_2d ? 0.0f : Math::half_to_float(h[2]));
			} else {
				const float *f = (const float *)vptr;
				v.write[i] = Vector3(f[0], f[1], vertices_2d ? 0.0f : f[2]);
			}

			if (surface->has_normals) {
				const uint8_t *nptr = base + offsets[VS::ARRAY_NORMAL] + i * strides[VS::ARRAY_NORMAL];
				if (octahedral) {
					Vector2 oct;
					if (packed_byte) {
						const int8_t *b = (const int8_t *)nptr;
						oct = Vector2(b[0] / 127.0f, b[1] / 127.0f);
					} else {
						const int16_t *s16 = (const int16_t *)nptr;
						oct = Vector2(s16[0] / 32767.0f, s16[1] / 32767.0f);
					}
					n.write[i] = VisualServer::oct_to_norm(oct);
				} else if (p_format & VS::ARRAY_COMPRESS_NORMAL) {
					const int8_t *b = (const int8_t *)nptr;
					n.write[i] = Vector3(b[0] / 127.0f, b[1] / 127.0f, b[2] / 127.0f);
				} else {
					const float *f = (const float *)nptr;
					n.write[i] = Vector3(f[0], f[1], f[2]);
				}
			}

		}

		surface->blend_vertices.push_back(v);
		surface->blend_normals.push_back(n);
	}

	_surface_store_blend_base(surface);
}

// Keep the unblended decoded arrays; the decoded arrays themselves are
// overwritten with the blend.
void RasterizerStorageGLFF::_surface_store_blend_base(Surface *surface) {
	surface->blend_applied = false;
	if (!surface->blend_vertices.size()) {
		surface->blend_base_vertices = PoolVector<Vector3>();
		surface->blend_base_normals = PoolVector<Vector3>();
		return;
	}
	surface->blend_base_vertices = surface->vertices;
	surface->blend_base_normals = surface->normals;
}

void RasterizerStorageGLFF::_mesh_queue_blend_update(Mesh *p_mesh) {
	if (!p_mesh->blend_update_item.in_list()) {
		blend_update_list.add(&p_mesh->blend_update_item);
	}
}

void RasterizerStorageGLFF::_mesh_apply_blend_shapes(Mesh *p_mesh) {
	int weight_count = p_mesh->blend_shape_values.size();
	PoolVector<float>::Read wr = p_mesh->blend_shape_values.read();

	bool any = false;
	float base_weight = 1.0f;
	for (int i = 0; i < weight_count; i++) {
		if (!Math::is_zero_approx(wr[i])) {
			any = true;
		}
		if (p_mesh->blend_shape_mode == VS::BLEND_SHAPE_MODE_NORMALIZED) {
			base_weight -= wr[i];
		}
	}

	for (int si = 0; si < p_mesh->surfaces.size(); si++) {
		Surface *s = p_mesh->surfaces[si];
		int count = s->blend_base_vertices.size();
		if (!s->blend_vertices.size() || count != s->vertex_count) {
			continue;
		}
		if (!any && !s->blend_applied) {
			continue; // already showing the base
		}

		{
			PoolVector<Vector3>::Write vw = s->vertices.write();
			PoolVector<Vector3>::Read vb = s->blend_base_vertices.read();
			PoolVector<Vector3>::Write nw;
			PoolVector<Vector3>::Read nb;
			if (s->has_normals) {
				nw = s->normals.write();
				nb = s->blend_base_normals.read();
			}
			int shapes = MIN(weight_count, s->blend_vertices.size());

			if (!any) {
				for (int i = 0; i < count; i++) {
					vw[i] = vb[i];
				}
				if (s->has_normals) {
					for (int i = 0; i < count; i++) {
						nw[i] = nb[i];
					}
				}
			} else {
				for (int i = 0; i < count; i++) {
					vw[i] = vb[i] * base_weight;
				}
				for (int k = 0; k < shapes; k++) {
					float w = wr[k];
					if (Math::is_zero_approx(w)) {
						continue;
					}
					const Vector3 *sv = s->blend_vertices[k].ptr();
					for (int i = 0; i < count; i++) {
						vw[i] += sv[i] * w;
					}
				}

				if (s->has_normals) {
					for (int i = 0; i < count; i++) {
						nw[i] = nb[i] * base_weight;
					}
					for (int k = 0; k < shapes; k++) {
						float w = wr[k];
						if (Math::is_zero_approx(w) || s->blend_normals[k].size() != count) {
							continue;
						}
						const Vector3 *sn = s->blend_normals[k].ptr();
						for (int i = 0; i < count; i++) {
							nw[i] += sn[i] * w;
						}
					}
					for (int i = 0; i < count; i++) {
						nw[i].normalize();
					}
				}
			}
		}

		s->blend_applied = any;
		// Everything derived from the decoded positions/normals.
		s->vbo_dirty = true;
		s->colors_tint_valid = false;
		s->vertices_grown_valid = false;
		s->dot3_light_valid = false;
		_surface_reset_shadow_caches(s);
	}
}

void RasterizerStorageGLFF::update_dirty_resources() {
	while (blend_update_list.first()) {
		Mesh *mesh = blend_update_list.first()->self();
		blend_update_list.remove(blend_update_list.first());
		_mesh_apply_blend_shapes(mesh);
	}
}

void RasterizerStorageGLFF::mesh_set_blend_shape_count(RID p_mesh, int p_amount) {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!mesh);
	mesh->blend_shape_count = p_amount;
}

int RasterizerStorageGLFF::mesh_get_blend_shape_count(RID p_mesh) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, 0);
	return mesh->blend_shape_count;
}

void RasterizerStorageGLFF::mesh_set_blend_shape_mode(RID p_mesh, VS::BlendShapeMode p_mode) {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!mesh);
	mesh->blend_shape_mode = p_mode;
	_mesh_queue_blend_update(mesh);
}

VS::BlendShapeMode RasterizerStorageGLFF::mesh_get_blend_shape_mode(RID p_mesh) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, VS::BLEND_SHAPE_MODE_NORMALIZED);
	return mesh->blend_shape_mode;
}

void RasterizerStorageGLFF::mesh_set_blend_shape_values(RID p_mesh, PoolVector<float> p_values) {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!mesh);
	mesh->blend_shape_values = p_values;
	_mesh_queue_blend_update(mesh);
}

PoolVector<float> RasterizerStorageGLFF::mesh_get_blend_shape_values(RID p_mesh) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, PoolVector<float>());
	return mesh->blend_shape_values;
}

void RasterizerStorageGLFF::mesh_surface_update_region(RID p_mesh, int p_surface, int p_offset, const PoolVector<uint8_t> &p_data) {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!mesh);
	ERR_FAIL_INDEX(p_surface, mesh->surfaces.size());
	Surface *s = mesh->surfaces[p_surface];
	{
		PoolVector<uint8_t>::Write w = s->array.write();
		PoolVector<uint8_t>::Read r = p_data.read();
		ERR_FAIL_COND(p_offset + p_data.size() > s->array.size());
		memcpy(w.ptr() + p_offset, r.ptr(), p_data.size());
	}
	// godot-ports#22: re-derive the plain CPU-side vertices/normals/colors/
	// uvs render_scene() reads, since this call (used every frame by the
	// engine's software_skinning_fallback mechanism) only ever patched the
	// raw surface->array bytes above -- without this, a software-skinned
	// mesh would render its correct initial bind pose but never visibly
	// deform for any later bone pose, a real bug found live (confirmed via
	// a straight-vs-bent screenshot comparison showing zero difference).
	_decode_surface_arrays(s);
	if (s->blend_vertices.size()) {
		_surface_store_blend_base(s);
		_mesh_queue_blend_update(mesh);
	}
}

void RasterizerStorageGLFF::mesh_surface_set_material(RID p_mesh, int p_surface, RID p_material) {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!mesh);
	ERR_FAIL_INDEX(p_surface, mesh->surfaces.size());
	mesh->surfaces[p_surface]->material = p_material;
	mesh->instance_change_notify(false, true);
}

RID RasterizerStorageGLFF::mesh_surface_get_material(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, RID());
	ERR_FAIL_INDEX_V(p_surface, mesh->surfaces.size(), RID());
	return mesh->surfaces[p_surface]->material;
}

int RasterizerStorageGLFF::mesh_surface_get_array_len(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, 0);
	ERR_FAIL_INDEX_V(p_surface, mesh->surfaces.size(), 0);
	return mesh->surfaces[p_surface]->vertex_count;
}

int RasterizerStorageGLFF::mesh_surface_get_array_index_len(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, 0);
	ERR_FAIL_INDEX_V(p_surface, mesh->surfaces.size(), 0);
	return mesh->surfaces[p_surface]->index_count;
}

PoolVector<uint8_t> RasterizerStorageGLFF::mesh_surface_get_array(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, PoolVector<uint8_t>());
	ERR_FAIL_INDEX_V(p_surface, mesh->surfaces.size(), PoolVector<uint8_t>());
	return mesh->surfaces[p_surface]->array;
}

PoolVector<uint8_t> RasterizerStorageGLFF::mesh_surface_get_index_array(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, PoolVector<uint8_t>());
	ERR_FAIL_INDEX_V(p_surface, mesh->surfaces.size(), PoolVector<uint8_t>());
	return mesh->surfaces[p_surface]->index_array;
}

uint32_t RasterizerStorageGLFF::mesh_surface_get_format(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, 0);
	ERR_FAIL_INDEX_V(p_surface, mesh->surfaces.size(), 0);
	return mesh->surfaces[p_surface]->format;
}

VS::PrimitiveType RasterizerStorageGLFF::mesh_surface_get_primitive_type(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, VS::PRIMITIVE_TRIANGLES);
	ERR_FAIL_INDEX_V(p_surface, mesh->surfaces.size(), VS::PRIMITIVE_TRIANGLES);
	return mesh->surfaces[p_surface]->primitive;
}

AABB RasterizerStorageGLFF::mesh_surface_get_aabb(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, AABB());
	ERR_FAIL_INDEX_V(p_surface, mesh->surfaces.size(), AABB());
	return mesh->surfaces[p_surface]->aabb;
}

Vector<PoolVector<uint8_t>> RasterizerStorageGLFF::mesh_surface_get_blend_shapes(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, Vector<PoolVector<uint8_t>>());
	ERR_FAIL_INDEX_V(p_surface, mesh->surfaces.size(), Vector<PoolVector<uint8_t>>());
	return mesh->surfaces[p_surface]->blend_shapes;
}

Vector<AABB> RasterizerStorageGLFF::mesh_surface_get_skeleton_aabb(RID p_mesh, int p_surface) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, Vector<AABB>());
	ERR_FAIL_INDEX_V(p_surface, mesh->surfaces.size(), Vector<AABB>());
	return mesh->surfaces[p_surface]->bone_aabbs;
}

void RasterizerStorageGLFF::mesh_remove_surface(RID p_mesh, int p_index) {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!mesh);
	ERR_FAIL_INDEX(p_index, mesh->surfaces.size());
	surface_free_vbo(mesh->surfaces[p_index]);
	memdelete(mesh->surfaces[p_index]);
	mesh->surfaces.remove(p_index);
	mesh->instance_change_notify(true, true);
}

int RasterizerStorageGLFF::mesh_get_surface_count(RID p_mesh) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, 0);
	return mesh->surfaces.size();
}

void RasterizerStorageGLFF::mesh_set_custom_aabb(RID p_mesh, const AABB &p_aabb) {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!mesh);
	mesh->custom_aabb = p_aabb;
	mesh->custom_aabb_valid = p_aabb != AABB();
	mesh->instance_change_notify(true, false);
}

AABB RasterizerStorageGLFF::mesh_get_custom_aabb(RID p_mesh) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, AABB());
	return mesh->custom_aabb;
}

AABB RasterizerStorageGLFF::mesh_get_aabb(RID p_mesh, RID p_skeleton) const {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND_V(!mesh, AABB());

	if (mesh->custom_aabb_valid) {
		return mesh->custom_aabb;
	}

	AABB aabb;
	for (int i = 0; i < mesh->surfaces.size(); i++) {
		if (i == 0) {
			aabb = mesh->surfaces[i]->aabb;
		} else {
			aabb.merge_with(mesh->surfaces[i]->aabb);
		}
	}
	return aabb;
}

void RasterizerStorageGLFF::mesh_clear(RID p_mesh) {
	Mesh *mesh = mesh_owner.getornull(p_mesh);
	ERR_FAIL_COND(!mesh);
	for (int i = 0; i < mesh->surfaces.size(); i++) {
		surface_free_vbo(mesh->surfaces[i]);
		memdelete(mesh->surfaces[i]);
	}
	mesh->surfaces.clear();
	mesh->instance_change_notify(true, true);
}

void RasterizerStorageGLFF::_multimesh_invalidate_canvas_items(MultiMesh *mm) {
	for (uint32_t i = 0; i < mm->linked_canvas_items.size(); i++) {
		VSG::canvas->_canvas_item_invalidate_local_bound(mm->linked_canvas_items[i]);
	}
}

/* IMMEDIATE */

RID RasterizerStorageGLFF::immediate_create() {
	return immediate_owner.make_rid(memnew(Immediate));
}

void RasterizerStorageGLFF::immediate_begin(RID p_immediate, VS::PrimitiveType p_primitive, RID p_texture) {
	Immediate *im = immediate_owner.getornull(p_immediate);
	ERR_FAIL_COND(!im);
	ERR_FAIL_COND(im->building);

	Immediate::Chunk ic;
	ic.texture = p_texture;
	ic.primitive = p_primitive;
	im->chunks.push_back(ic);
	im->mask = 0;
	im->building = true;
}

void RasterizerStorageGLFF::immediate_vertex(RID p_immediate, const Vector3 &p_vertex) {
	Immediate *im = immediate_owner.getornull(p_immediate);
	ERR_FAIL_COND(!im);
	ERR_FAIL_COND(!im->building);

	Immediate::Chunk *c = &im->chunks.back()->get();
	if (c->vertices.empty() && im->chunks.size() == 1) {
		im->aabb.position = p_vertex;
		im->aabb.size = Vector3();
	} else {
		im->aabb.expand_to(p_vertex);
	}

	if (im->mask & VS::ARRAY_FORMAT_NORMAL) {
		c->normals.push_back(chunk_normal);
	}
	if (im->mask & VS::ARRAY_FORMAT_COLOR) {
		c->colors.push_back(chunk_color);
	}
	if (im->mask & VS::ARRAY_FORMAT_TEX_UV) {
		c->uvs.push_back(chunk_uv);
	}
	im->mask |= VS::ARRAY_FORMAT_VERTEX;
	c->vertices.push_back(p_vertex);
}

void RasterizerStorageGLFF::immediate_normal(RID p_immediate, const Vector3 &p_normal) {
	Immediate *im = immediate_owner.getornull(p_immediate);
	ERR_FAIL_COND(!im);
	ERR_FAIL_COND(!im->building);
	im->mask |= VS::ARRAY_FORMAT_NORMAL;
	chunk_normal = p_normal;
}

void RasterizerStorageGLFF::immediate_tangent(RID p_immediate, const Plane &p_tangent) {
	// No normal mapping in GLFF.
}

void RasterizerStorageGLFF::immediate_color(RID p_immediate, const Color &p_color) {
	Immediate *im = immediate_owner.getornull(p_immediate);
	ERR_FAIL_COND(!im);
	ERR_FAIL_COND(!im->building);
	im->mask |= VS::ARRAY_FORMAT_COLOR;
	chunk_color = p_color;
}

void RasterizerStorageGLFF::immediate_uv(RID p_immediate, const Vector2 &tex_uv) {
	Immediate *im = immediate_owner.getornull(p_immediate);
	ERR_FAIL_COND(!im);
	ERR_FAIL_COND(!im->building);
	im->mask |= VS::ARRAY_FORMAT_TEX_UV;
	chunk_uv = tex_uv;
}

void RasterizerStorageGLFF::immediate_uv2(RID p_immediate, const Vector2 &tex_uv) {
	// UV2 is only used for lightmaps, which ImmediateGeometry can't have.
}

void RasterizerStorageGLFF::immediate_end(RID p_immediate) {
	Immediate *im = immediate_owner.getornull(p_immediate);
	ERR_FAIL_COND(!im);
	ERR_FAIL_COND(!im->building);
	im->building = false;
	im->instance_change_notify(true, false);
}

void RasterizerStorageGLFF::immediate_clear(RID p_immediate) {
	Immediate *im = immediate_owner.getornull(p_immediate);
	ERR_FAIL_COND(!im);
	ERR_FAIL_COND(im->building);
	im->chunks.clear();
	im->instance_change_notify(true, false);
}

void RasterizerStorageGLFF::immediate_set_material(RID p_immediate, RID p_material) {
	Immediate *im = immediate_owner.getornull(p_immediate);
	ERR_FAIL_COND(!im);
	im->material = p_material;
	im->instance_change_notify(false, true);
}

RID RasterizerStorageGLFF::immediate_get_material(RID p_immediate) const {
	const Immediate *im = immediate_owner.getornull(p_immediate);
	ERR_FAIL_COND_V(!im, RID());
	return im->material;
}

AABB RasterizerStorageGLFF::immediate_get_aabb(RID p_immediate) const {
	const Immediate *im = immediate_owner.getornull(p_immediate);
	ERR_FAIL_COND_V(!im, AABB());
	return im->aabb;
}

/* GENERIC */


VS::InstanceType RasterizerStorageGLFF::get_base_type(RID p_rid) const {
	if (mesh_owner.owns(p_rid)) {
		return VS::INSTANCE_MESH;
	} else if (multimesh_owner.owns(p_rid)) {
		return VS::INSTANCE_MULTIMESH;
	} else if (immediate_owner.owns(p_rid)) {
		return VS::INSTANCE_IMMEDIATE;
	} else if (light_owner.owns(p_rid)) {
		return VS::INSTANCE_LIGHT;
	} else if (reflection_probe_owner.owns(p_rid)) {
		return VS::INSTANCE_REFLECTION_PROBE;
	} else if (gi_probe_owner.owns(p_rid)) {
		return VS::INSTANCE_GI_PROBE;
	} else if (lightmap_capture_data_owner.owns(p_rid)) {
		return VS::INSTANCE_LIGHTMAP_CAPTURE;
	} else if (particles_owner.owns(p_rid)) {
		return VS::INSTANCE_PARTICLES;
	} else {
		return VS::INSTANCE_NONE;
	}
}

bool RasterizerStorageGLFF::free(RID p_rid) {
	if (texture_owner.owns(p_rid)) {
		Texture *t = texture_owner.getornull(p_rid);
		track_texture_mem(t->gl_mem_size, 0);
		glDeleteTextures(1, &t->tex_id);
		texture_owner.free(p_rid);
		memdelete(t);
		return true;
	} else if (mesh_owner.owns(p_rid)) {
		mesh_clear(p_rid);
		Mesh *m = mesh_owner.getornull(p_rid);
		m->instance_remove_deps();
		mesh_owner.free(p_rid);
		memdelete(m);
		return true;
	} else if (material_owner.owns(p_rid)) {
		Material *m = material_owner.getornull(p_rid);
		material_owner.free(p_rid);
		memdelete(m);
		return true;
	} else if (multimesh_owner.owns(p_rid)) {
		MultiMesh *mm = multimesh_owner.getornull(p_rid);
		mm->instance_remove_deps();
		multimesh_owner.free(p_rid);
		memdelete(mm);
		return true;
	} else if (immediate_owner.owns(p_rid)) {
		Immediate *im = immediate_owner.getornull(p_rid);
		im->instance_remove_deps();
		immediate_owner.free(p_rid);
		memdelete(im);
		return true;
	} else if (skeleton_owner.owns(p_rid)) {
		Skeleton *s = skeleton_owner.getornull(p_rid);
		skeleton_owner.free(p_rid);
		memdelete(s);
		return true;
	} else if (light_owner.owns(p_rid)) {
		Light *l = light_owner.getornull(p_rid);
		light_owner.free(p_rid);
		memdelete(l);
		return true;
	} else if (reflection_probe_owner.owns(p_rid)) {
		ReflectionProbe *r = reflection_probe_owner.getornull(p_rid);
		r->instance_remove_deps();
		reflection_probe_owner.free(p_rid);
		memdelete(r);
		return true;
	} else if (gi_probe_owner.owns(p_rid)) {
		GIProbe *g = gi_probe_owner.getornull(p_rid);
		gi_probe_owner.free(p_rid);
		memdelete(g);
		return true;
	} else if (lightmap_capture_data_owner.owns(p_rid)) {
		LightmapCapture *l = lightmap_capture_data_owner.getornull(p_rid);
		lightmap_capture_data_owner.free(p_rid);
		memdelete(l);
		return true;
	} else if (particles_owner.owns(p_rid)) {
		Particles *p = particles_owner.getornull(p_rid);
		particles_owner.free(p_rid);
		memdelete(p);
		return true;
	} else if (render_target_owner.owns(p_rid)) {
		RenderTarget *rt = render_target_owner.getornull(p_rid);
		_render_target_free_fbo(rt);
		if (rt->texture.is_valid()) {
			free(rt->texture);
		}
		render_target_owner.free(p_rid);
		memdelete(rt);
		return true;
	} else if (shader_owner.owns(p_rid)) {
		Shader *sh = shader_owner.getornull(p_rid);
		shader_owner.free(p_rid);
		memdelete(sh);
		return true;
	} else if (sky_owner.owns(p_rid)) {
		Sky *sky = sky_owner.getornull(p_rid);
		if (sky->reflection_cube) {
			glDeleteTextures(1, &sky->reflection_cube);
			track_texture_mem(sky->reflection_cube_mem, 0);
		}
		if (sky->reflection_sphere) {
			glDeleteTextures(1, &sky->reflection_sphere);
			track_texture_mem(sky->reflection_sphere_mem, 0);
		}
		sky_owner.free(p_rid);
		memdelete(sky);
		return true;
	} else if (canvas_light_shadow_owner.owns(p_rid)) {
		CanvasLightShadow *c = canvas_light_shadow_owner.getornull(p_rid);
		canvas_light_shadow_owner.free(p_rid);
		memdelete(c);
		return true;
	} else if (canvas_occluder_owner.owns(p_rid)) {
		CanvasOccluder *c = canvas_occluder_owner.getornull(p_rid);
		canvas_occluder_owner.free(p_rid);
		memdelete(c);
		return true;
	}
	return false;
}

String RasterizerStorageGLFF::get_video_adapter_name() const {
	return (const char *)glGetString(GL_RENDERER);
}

String RasterizerStorageGLFF::get_video_adapter_vendor() const {
	return (const char *)glGetString(GL_VENDOR);
}

void RasterizerStorageGLFF::initialize() {
	print_verbose("Using GLFF (OpenGL 1.2 fixed-function) video driver");

	GLint max_size = 0;
	glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_size);
	if (max_size >= 64) {
		texture_config.max_texture_size = max_size;
	}
	texture_config.use_fast_texture_filter = GLOBAL_GET("rendering/quality/filters/use_nearest_mipmap_filter");

	// Texture budget. Upload on first use keeps never-sampled textures
	// (normal maps etc.) out of video memory; the size cap and 16-bit
	// formats are for cards with little memory (Rage 128, GMA).
	// Automatic: off at 8 MB of video memory or less. Those are the
	// machines short of RAM too (PSP), where every pending image would stay
	// decoded until the first frame; uploading at once converts it to its
	// 16-bit storage and frees it. Old bool values read as Off/On.
	int upload_setting = GLOBAL_DEF("rendering/quality/gl_fixed_function/upload_textures_on_first_use", 2);
	ProjectSettings::get_singleton()->set_custom_property_info("rendering/quality/gl_fixed_function/upload_textures_on_first_use", PropertyInfo(Variant::INT, "rendering/quality/gl_fixed_function/upload_textures_on_first_use", PROPERTY_HINT_ENUM, "Off,On,Automatic"));
	// Automatic (the defaults): picked from the video memory where it can
	// be read, else from the target GPU tier.
	int size_setting = GLOBAL_DEF("rendering/quality/gl_fixed_function/max_texture_size", -1);
	ProjectSettings::get_singleton()->set_custom_property_info("rendering/quality/gl_fixed_function/max_texture_size", PropertyInfo(Variant::INT, "rendering/quality/gl_fixed_function/max_texture_size", PROPERTY_HINT_ENUM, "Automatic:-1,GPU Limit:0,256:256,512:512,1024:1024,2048:2048"));
	int bit16_setting = GLOBAL_DEF("rendering/quality/gl_fixed_function/16_bit_textures", 2);
	ProjectSettings::get_singleton()->set_custom_property_info("rendering/quality/gl_fixed_function/16_bit_textures", PropertyInfo(Variant::INT, "rendering/quality/gl_fixed_function/16_bit_textures", PROPERTY_HINT_ENUM, "Off,3D Only,Automatic,All"));
	{
		int vram_mb = _glff_video_memory_mb((const char *)glGetString(GL_EXTENSIONS));
		video_memory_mb = vram_mb;
		int tier = GLOBAL_GET("rendering/quality/gl_fixed_function/target_gpu");
		int auto_size = 0;
		bool auto_16bit = false;
		bool auto_16bit_all = false;
		if (vram_mb > 0) {
			if (vram_mb <= 8) {
				auto_size = 512;
				auto_16bit = true;
				auto_16bit_all = true;
			} else if (vram_mb <= 32) {
				auto_size = 512;
				auto_16bit = true;
			} else if (vram_mb <= 64) {
				auto_size = 1024;
				auto_16bit = true;
			} else if (vram_mb <= 128) {
				auto_size = 1024;
			}
		} else if (tier <= 0) {
			auto_size = 256;
			auto_16bit = true;
		} else if (tier == 1) {
			auto_size = 512;
			auto_16bit = true;
		}
		texture_config.upload_on_first_use = upload_setting == 2 ? !(vram_mb > 0 && vram_mb <= 8) : upload_setting != 0;
		texture_config.size_limit = size_setting < 0 ? auto_size : size_setting;
		texture_config.use_16bit = bit16_setting == 2 ? auto_16bit : bit16_setting != 0;
		texture_config.use_16bit_all = texture_config.use_16bit && (bit16_setting == 2 ? auto_16bit_all : bit16_setting == 3);
		print_verbose(vformat("GLFF: video memory %s, texture size limit %s%s, 16-bit textures %s%s.", vram_mb > 0 ? itos(vram_mb) + " MB" : String("unknown"), texture_config.size_limit > 0 ? itos(texture_config.size_limit) : String("GPU limit"), size_setting < 0 ? " (automatic)" : "", texture_config.use_16bit_all ? "on (all)" : (texture_config.use_16bit ? "on (3D)" : "off"), bit16_setting == 2 ? " (automatic)" : ""));
		print_verbose(vformat("GLFF: textures upload %s%s.", texture_config.upload_on_first_use ? "on first use" : "at load", upload_setting == 2 ? " (automatic)" : ""));
	}

	// Vertex buffers need GL 1.5 or ARB_vertex_buffer_object. The setting
	// is there to compare against client arrays on real hardware.
	bool use_vbo = GLOBAL_DEF("rendering/quality/gl_fixed_function/use_vertex_buffers", true);
	int gl_major = 0, gl_minor = 0;
	const char *gl_version = (const char *)glGetString(GL_VERSION);
	if (gl_version) {
		sscanf(gl_version, "%d.%d", &gl_major, &gl_minor);
	}
	bool has_vbo = false;
	_glff_load_extension_aliases((const char *)glGetString(GL_EXTENSIONS), gl_major, gl_minor, has_vbo, blend_func_separate_supported, fog_coord_supported, blend_minmax_subtract_supported);
	vbo_enabled = use_vbo && has_vbo;
	if (vbo_enabled) {
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
	}
	bound_array_buffer = 0;
	bound_element_buffer = 0;
	print_verbose(vformat("GLFF: GL %d.%d, vertex buffers %s.", gl_major, gl_minor, vbo_enabled ? "on" : "off"));

	const char *ext = (const char *)glGetString(GL_EXTENSIONS);

	// Viewports render into framebuffer objects where they exist.
	fbo_supported = GLOBAL_DEF("rendering/quality/gl_fixed_function/use_framebuffer_objects", true) && _glff_has_ext(ext, "GL_EXT_framebuffer_object");
#ifdef glGenFramebuffersEXT
	fbo_supported = fbo_supported && glad_glGenFramebuffersEXT && glad_glBindFramebufferEXT && glad_glFramebufferTexture2DEXT && glad_glGenRenderbuffersEXT && glad_glRenderbufferStorageEXT && glad_glFramebufferRenderbufferEXT && glad_glCheckFramebufferStatusEXT;
#endif
	fbo_packed_depth_stencil = _glff_has_ext(ext, "GL_EXT_packed_depth_stencil");
	bound_framebuffer = 0;
	{
		GLint alpha_bits = 0;
		glGetIntegerv(GL_ALPHA_BITS, &alpha_bits);
		rebuild_copied_alpha = !fbo_supported && alpha_bits == 0;
	}
	print_verbose(vformat("GLFF: Viewports %s.", fbo_supported ? (fbo_packed_depth_stencil ? "in framebuffer objects (depth + stencil)" : "in framebuffer objects (depth only)") : "copied from the window"));

	texture_config.has_anisotropic = ext && strstr(ext, "GL_EXT_texture_filter_anisotropic") != nullptr;
	if (texture_config.has_anisotropic) {
		GLfloat max_aniso = 1.0f;
		glGetFloatv(GLFF_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &max_aniso);
		int level = GLOBAL_GET("rendering/quality/filters/anisotropic_filter_level");
		texture_config.anisotropic_level = MIN((float)MAX(level, 1), max_aniso);
	}
	npot_supported = GLOBAL_DEF("rendering/quality/gl_fixed_function/use_npot_textures", true) && ext && strstr(ext, "GL_ARB_texture_non_power_of_two") != nullptr;
	print_verbose(vformat("GLFF: non-power-of-two textures %s.", npot_supported ? "native" : "padded or resized"));
	texture_config.has_s3tc = ext && strstr(ext, "GL_EXT_texture_compression_s3tc") != nullptr && (gl_major > 1 || (gl_major == 1 && gl_minor >= 3));
	print_verbose(vformat("GLFF: S3TC %s.", texture_config.has_s3tc ? "uploaded compressed" : "decompressed on the CPU"));
	print_verbose(vformat("GLFF: max texture size %d, anisotropic filtering %s.", texture_config.max_texture_size, texture_config.has_anisotropic ? rtos(texture_config.anisotropic_level) + "x" : String("unavailable")));
}

/* FRAMEBUFFER OBJECTS */

#define GLFF_DEPTH24_STENCIL8 0x88F0
#define GLFF_DEPTH_COMPONENT24 0x81A6

// A viewport copied out of the window takes the window's alpha as its
// texture alpha, which can't be trusted here (GL_ALPHA_BITS == 0): on the
// PSP GE alpha is the stencil buffer, written only by clears and stencil
// ops, and every 3D pass clears stencil to 0. Rebuild it right before the
// copy with an alpha-only pass: 1 everywhere for an opaque target; for a
// transparent one, 1 where geometry wrote depth (a quad just inside the far
// plane, passing GREATER) and the clear's 0 elsewhere. 2D drawn into a
// transparent viewport writes no depth and stays transparent. The next
// target's canvas_begin()/render_scene() set their own state.
void RasterizerStorageGLFF::_render_target_rebuild_alpha(RenderTarget *p_rt) {
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_TEXTURE_2D);
	glDisable(GL_LIGHTING);
	glDisable(GL_FOG);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_CULL_FACE);
	glDisable(GL_STENCIL_TEST);
	glMatrixMode(GL_PROJECTION);
	glPushMatrix();
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glPushMatrix();
	glLoadIdentity();

	float z = 0.0f;
	if (p_rt->transparent) {
		glEnable(GL_DEPTH_TEST);
		glDepthFunc(GL_GREATER);
		z = 0.9998f; // window depth 0.9999: background (1.0) fails
	} else {
		glDisable(GL_DEPTH_TEST);
	}
	glDepthMask(GL_FALSE);
	glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
	glColor4f(1, 1, 1, 1);
	glTranslatef(0, 0, z); // identity projection: z is the NDC depth
	glBegin(GL_QUADS);
	glVertex2f(-1, -1);
	glVertex2f(1, -1);
	glVertex2f(1, 1);
	glVertex2f(-1, 1);
	glEnd();

	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glDepthMask(GL_TRUE);
	glDepthFunc(GL_LEQUAL);
	glDisable(GL_DEPTH_TEST);
	glMatrixMode(GL_PROJECTION);
	glPopMatrix();
	glMatrixMode(GL_MODELVIEW);
	glPopMatrix();
}

void RasterizerStorageGLFF::bind_framebuffer(GLuint p_fbo) {
	if (fbo_supported && bound_framebuffer != p_fbo) {
		glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, p_fbo);
		bound_framebuffer = p_fbo;
	}
}

void RasterizerStorageGLFF::_render_target_free_fbo(RenderTarget *p_rt) {
	if (p_rt->fbo) {
		if (bound_framebuffer == p_rt->fbo) {
			bind_framebuffer(0);
		}
		glDeleteFramebuffersEXT(1, &p_rt->fbo);
		p_rt->fbo = 0;
	}
	if (p_rt->depth_rb) {
		glDeleteRenderbuffersEXT(1, &p_rt->depth_rb);
		p_rt->depth_rb = 0;
	}
	p_rt->fbo_stencil = false;
}

// (Re)creates the target's FBO for its current size: colour = the target
// texture (its whole padded allocation), depth (+ stencil when packed
// depth-stencil exists) = one renderbuffer of the same size. Falls back
// to the window-corner copy when the driver rejects it.
void RasterizerStorageGLFF::_render_target_update_fbo(RenderTarget *p_rt) {
	_render_target_free_fbo(p_rt);
	if (!fbo_supported || p_rt->direct_to_screen || p_rt->width <= 0 || p_rt->height <= 0) {
		return;
	}
	Texture *tex = texture_owner.getornull(p_rt->texture);
	if (!tex || !tex->tex_id || !tex->gl_storage_allocated) {
		return;
	}
	int aw = tex->gl_alloc_width;
	int ah = tex->gl_alloc_height;
	GLuint prev = bound_framebuffer;

	glGenFramebuffersEXT(1, &p_rt->fbo);
	bind_framebuffer(p_rt->fbo);
	glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, tex->tex_id, 0);
	glGenRenderbuffersEXT(1, &p_rt->depth_rb);
	glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, p_rt->depth_rb);

	GLenum status = 0;
	if (fbo_packed_depth_stencil) {
		glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GLFF_DEPTH24_STENCIL8, aw, ah);
		glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_DEPTH_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, p_rt->depth_rb);
		glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_STENCIL_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, p_rt->depth_rb);
		status = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
		p_rt->fbo_stencil = status == GL_FRAMEBUFFER_COMPLETE_EXT;
		if (!p_rt->fbo_stencil) {
			glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_STENCIL_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, 0);
		}
	}
	if (status != GL_FRAMEBUFFER_COMPLETE_EXT) {
		glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GLFF_DEPTH_COMPONENT24, aw, ah);
		glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_DEPTH_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, p_rt->depth_rb);
		status = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
	}
	glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, 0);
	bind_framebuffer(prev);
	if (status != GL_FRAMEBUFFER_COMPLETE_EXT) {
		print_verbose(vformat("GLFF: framebuffer object for a %dx%d Viewport incomplete (0x%x), using window copies.", p_rt->width, p_rt->height, (int)status));
		_render_target_free_fbo(p_rt);
	}
}

void RasterizerStorageGLFF::finalize() {
}

RasterizerStorageGLFF::RasterizerStorageGLFF() {
	singleton = this;
	canvas = nullptr;
	scene = nullptr;
}

RasterizerStorageGLFF::~RasterizerStorageGLFF() {
}

// GLFF never compiles shader bodies, but ShaderMaterial still needs the
// uniform list (Shader::get_param_list -> remap_param), or every
// get/set("shader_param/...") silently fails. Parse with the engine's own
// ShaderLanguage, same entry point as ShaderCompilerGLES2::compile(); a
// shader that fails to parse simply exposes no params.
void RasterizerStorageGLFF::_shader_parse_uniforms(Shader *p_shader) {
	p_shader->uniforms.clear();
	if (p_shader->code.empty() || !ShaderTypes::get_singleton()) {
		return;
	}

	String mode_string = ShaderLanguage::get_shader_type(p_shader->code);
	VS::ShaderMode mode;
	if (mode_string == "canvas_item") {
		mode = VS::SHADER_CANVAS_ITEM;
	} else if (mode_string == "particles") {
		mode = VS::SHADER_PARTICLES;
	} else if (mode_string == "spatial") {
		mode = VS::SHADER_SPATIAL;
	} else {
		return;
	}

	ShaderLanguage parser;
	Error err = parser.compile(p_shader->code, ShaderTypes::get_singleton()->get_functions(mode), ShaderTypes::get_singleton()->get_modes(mode), ShaderTypes::get_singleton()->get_types());
	if (err != OK) {
		return;
	}

	ShaderLanguage::ShaderNode *node = parser.get_shader();
	for (OrderedHashMap<StringName, ShaderLanguage::ShaderNode::Uniform>::Element E = node->uniforms.front(); E; E = E.next()) {
		p_shader->uniforms[E.key()] = E.value();
	}
}

// Ported from RasterizerStorageGLES2::shader_get_param_list().
void RasterizerStorageGLFF::shader_get_param_list(RID p_shader, List<PropertyInfo> *p_param_list) const {
	const Shader *s = shader_owner.getornull(p_shader);
	ERR_FAIL_COND(!s);

	Map<int, StringName> order;

	for (const Map<StringName, ShaderLanguage::ShaderNode::Uniform>::Element *E = s->uniforms.front(); E; E = E->next()) {
		if (E->get().texture_order >= 0) {
			order[E->get().texture_order + 100000] = E->key();
		} else {
			order[E->get().order] = E->key();
		}
	}

	for (Map<int, StringName>::Element *E = order.front(); E; E = E->next()) {
		PropertyInfo pi;
		const ShaderLanguage::ShaderNode::Uniform &u = s->uniforms.find(E->get())->get();

		pi.name = E->get();

		switch (u.type) {
			case ShaderLanguage::TYPE_STRUCT: {
				pi.type = Variant::ARRAY;
			} break;
			case ShaderLanguage::TYPE_VOID: {
				pi.type = Variant::NIL;
			} break;

			case ShaderLanguage::TYPE_BOOL: {
				pi.type = Variant::BOOL;
			} break;

			// bool vectors
			case ShaderLanguage::TYPE_BVEC2: {
				pi.type = Variant::INT;
				pi.hint = PROPERTY_HINT_FLAGS;
				pi.hint_string = "x,y";
			} break;
			case ShaderLanguage::TYPE_BVEC3: {
				pi.type = Variant::INT;
				pi.hint = PROPERTY_HINT_FLAGS;
				pi.hint_string = "x,y,z";
			} break;
			case ShaderLanguage::TYPE_BVEC4: {
				pi.type = Variant::INT;
				pi.hint = PROPERTY_HINT_FLAGS;
				pi.hint_string = "x,y,z,w";
			} break;

				// int stuff
			case ShaderLanguage::TYPE_UINT:
			case ShaderLanguage::TYPE_INT: {
				pi.type = Variant::INT;

				if (u.hint == ShaderLanguage::ShaderNode::Uniform::HINT_RANGE) {
					pi.hint = PROPERTY_HINT_RANGE;
					pi.hint_string = rtos(u.hint_range[0]) + "," + rtos(u.hint_range[1]) + "," + rtos(u.hint_range[2]);
				}
			} break;

			case ShaderLanguage::TYPE_IVEC2:
			case ShaderLanguage::TYPE_UVEC2:
			case ShaderLanguage::TYPE_IVEC3:
			case ShaderLanguage::TYPE_UVEC3:
			case ShaderLanguage::TYPE_IVEC4:
			case ShaderLanguage::TYPE_UVEC4: {
				pi.type = Variant::POOL_INT_ARRAY;
			} break;

			case ShaderLanguage::TYPE_FLOAT: {
				pi.type = Variant::REAL;
				if (u.hint == ShaderLanguage::ShaderNode::Uniform::HINT_RANGE) {
					pi.hint = PROPERTY_HINT_RANGE;
					pi.hint_string = rtos(u.hint_range[0]) + "," + rtos(u.hint_range[1]) + "," + rtos(u.hint_range[2]);
				}
			} break;

			case ShaderLanguage::TYPE_VEC2: {
				pi.type = Variant::VECTOR2;
			} break;
			case ShaderLanguage::TYPE_VEC3: {
				pi.type = Variant::VECTOR3;
			} break;

			case ShaderLanguage::TYPE_VEC4: {
				if (u.hint == ShaderLanguage::ShaderNode::Uniform::HINT_COLOR) {
					pi.type = Variant::COLOR;
				} else {
					pi.type = Variant::PLANE;
				}
			} break;

			case ShaderLanguage::TYPE_MAT2: {
				pi.type = Variant::TRANSFORM2D;
			} break;

			case ShaderLanguage::TYPE_MAT3: {
				pi.type = Variant::BASIS;
			} break;

			case ShaderLanguage::TYPE_MAT4: {
				pi.type = Variant::TRANSFORM;
			} break;

			case ShaderLanguage::TYPE_SAMPLER2D:
			case ShaderLanguage::TYPE_SAMPLEREXT:
			case ShaderLanguage::TYPE_ISAMPLER2D:
			case ShaderLanguage::TYPE_USAMPLER2D: {
				pi.type = Variant::OBJECT;
				pi.hint = PROPERTY_HINT_RESOURCE_TYPE;
				pi.hint_string = "Texture";
			} break;

			case ShaderLanguage::TYPE_SAMPLERCUBE: {
				pi.type = Variant::OBJECT;
				pi.hint = PROPERTY_HINT_RESOURCE_TYPE;
				pi.hint_string = "CubeMap";
			} break;

			case ShaderLanguage::TYPE_SAMPLER2DARRAY:
			case ShaderLanguage::TYPE_ISAMPLER2DARRAY:
			case ShaderLanguage::TYPE_USAMPLER2DARRAY:
			case ShaderLanguage::TYPE_SAMPLER3D:
			case ShaderLanguage::TYPE_ISAMPLER3D:
			case ShaderLanguage::TYPE_USAMPLER3D: {
				// Not implemented in GLES2
			} break;

			default: {
			}
		}

		p_param_list->push_back(pi);
	}
}
