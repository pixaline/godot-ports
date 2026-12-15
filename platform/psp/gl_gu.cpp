/**************************************************************************/
/*  gl_gu.cpp                                                             */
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


// OpenGL 1.2 fixed-function subset on sceGu, for GLFF. See gl_gu.h.
//
// How GL maps onto the GE here:
// - One display list per frame (GU_DIRECT, so the GE starts on it while the
//   CPU is still adding to it). gl_gu_swap_buffers() ends it. When the list
//   runs out of room mid-frame it is finished, waited for and restarted;
//   GE state survives that.
// - Framebuffer: 480x272 RGBA8888, double buffered, 16-bit depth. The GE
//   keeps stencil in the framebuffer's alpha bits.
// - Depth: DepthRange(65535, 0), so larger is nearer and every GL depth
//   function is inverted (GL_LESS -> GU_GREATER).
// - Matrices: GL's MODELVIEW goes to GU_MODEL, GU_VIEW stays identity, so the
//   GE's "world" space is GL eye space. Light positions are transformed by
//   the modelview when glLightfv() is called, as in GL.
// - Vertex arrays are converted at draw time into the GE's interleaved
//   format (float UV, 8888 colour, float normal, float position) inside the
//   display list. Colour is always emitted (glColor4f becomes per-vertex).
// - Textures live in main RAM, power-of-two, max 512. RGB/RGBA/L/LA/A
//   become RGBA8888; GL_RGB5 -> 5650 and GL_RGBA4 -> 4444 (GLFF's 16-bit
//   texture option). Texture unit 0 only.
// - glCopyTexSubImage2D copies the framebuffer with a GE transfer. GE rows
//   run top-down, GL's bottom-up; the texture remembers that and draws with
//   a flipped texture matrix.
// - Texture matrix and texgen (object/eye linear; sphere/reflection map
//   approximated from the eye-space normal) use GU_TEXTURE_MATRIX.
// - Lights 0-3 only (the GE has four); 4-7 are ignored.
// - Not available (not advertised): multitexture, combiners, cube maps,
//   S3TC upload, FBO, VBO, fog coordinates, separate blending.

#include "gl_gu.h"

#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>
#include <pspkernel.h>

#include <malloc.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

/* Constants */

enum {
	SCR_W = 480,
	SCR_H = 272,
	BUF_W = 512,
	FB_SIZE = BUF_W * SCR_H * 4,
	// Three colour buffers (triple buffering) and a 16-bit depth buffer:
	// 3 x 557 KB + 278 KB of the 2 MB. Textures live in main RAM.
	VRAM_FB0 = 0,
	VRAM_FB1 = FB_SIZE,
	VRAM_FB2 = FB_SIZE * 2,
	VRAM_ZB = FB_SIZE * 3,
	MAX_TEX_SIZE = 512,
	MAX_TEX_LEVELS = 8,
	GE_LIGHTS = 4,
	GL_LIGHT_COUNT = 8,
	MODELVIEW_STACK = 32,
	PROJECTION_STACK = 4,
	TEXTURE_STACK = 4,
	MAX_VERTS_PER_DRAW = 65535,
};

#define VRAM_BASE 0x04000000u
#define UNCACHED 0x40000000u

/* Matrices (column-major, as GL) */

struct Mat4 {
	float m[16];
};

void mat_identity(Mat4 &r) {
	memset(r.m, 0, sizeof(r.m));
	r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
}

bool mat_is_identity(const Mat4 &a) {
	for (int i = 0; i < 16; i++) {
		float e = (i % 5 == 0) ? 1.0f : 0.0f;
		if (a.m[i] != e) {
			return false;
		}
	}
	return true;
}

// r = a * b
void mat_mul(Mat4 &r, const Mat4 &a, const Mat4 &b) {
	Mat4 t;
	for (int c = 0; c < 4; c++) {
		for (int rr = 0; rr < 4; rr++) {
			t.m[c * 4 + rr] = a.m[0 * 4 + rr] * b.m[c * 4 + 0] + a.m[1 * 4 + rr] * b.m[c * 4 + 1] + a.m[2 * 4 + rr] * b.m[c * 4 + 2] + a.m[3 * 4 + rr] * b.m[c * 4 + 3];
		}
	}
	r = t;
}

void mat_transform4(const Mat4 &a, const float *v, float *r) {
	float t[4];
	for (int i = 0; i < 4; i++) {
		t[i] = a.m[i] * v[0] + a.m[4 + i] * v[1] + a.m[8 + i] * v[2] + a.m[12 + i] * v[3];
	}
	memcpy(r, t, sizeof(t));
}

void mat_transform3_dir(const Mat4 &a, const float *v, float *r) {
	float t[3];
	for (int i = 0; i < 3; i++) {
		t[i] = a.m[i] * v[0] + a.m[4 + i] * v[1] + a.m[8 + i] * v[2];
	}
	memcpy(r, t, sizeof(t));
}

bool mat_inverse(Mat4 &r, const Mat4 &a) {
	const float *m = a.m;
	float inv[16];
	inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
	inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
	inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
	inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
	inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
	inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
	inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
	inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
	inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
	inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
	inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
	inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
	inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
	inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
	inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
	inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
	float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
	if (det == 0.0f) {
		return false;
	}
	det = 1.0f / det;
	for (int i = 0; i < 16; i++) {
		r.m[i] = inv[i] * det;
	}
	return true;
}

void to_gu_matrix(ScePspFMatrix4 &r, const Mat4 &a) {
	memcpy(&r, a.m, sizeof(a.m));
}

/* Colours */

unsigned int clamp_byte(float v) {
	int i = (int)(v * 255.0f + 0.5f);
	return i < 0 ? 0 : (i > 255 ? 255 : (unsigned int)i);
}

// GE colours are 0xAABBGGRR (bytes R, G, B, A in memory, like GL RGBA8).
unsigned int pack_color(const float *c) {
	return clamp_byte(c[0]) | (clamp_byte(c[1]) << 8) | (clamp_byte(c[2]) << 16) | (clamp_byte(c[3]) << 24);
}

/* Textures */

struct Texture {
	bool allocated = false; // name handed out by glGenTextures
	int psm = GU_PSM_8888;
	int bpp = 4;
	int width = 0; // level 0
	int height = 0;
	void *level_data[MAX_TEX_LEVELS] = {};
	int level_w[MAX_TEX_LEVELS] = {};
	int level_h[MAX_TEX_LEVELS] = {};
	int level_stride[MAX_TEX_LEVELS] = {}; // in pixels (GE "buffer width")
	GLenum min_filter = GL_NEAREST_MIPMAP_LINEAR;
	GLenum mag_filter = GL_LINEAR;
	GLenum wrap_s = GL_REPEAT;
	GLenum wrap_t = GL_REPEAT;
	int max_level = 1000;
	// Filled by a framebuffer copy: GE rows are top-down. v_ge = flip_v - v_gl.
	bool flipped = false;
	float flip_v = 1.0f;
	unsigned int used_serial = 0; // display list serial it was last drawn in
};

struct ClientArray {
	bool enabled = false;
	GLint size = 4;
	GLenum type = GL_FLOAT;
	GLsizei stride = 0;
	const unsigned char *ptr = nullptr;
	// Set while a buffer was bound: an offset into it, resolved to ptr at
	// each draw (resolve_arrays()).
	GLuint buffer = 0;
	uintptr_t offset = 0;
};

struct Light {
	bool enabled = false;
	float ambient[4] = { 0, 0, 0, 1 };
	float diffuse[4] = { 0, 0, 0, 1 };
	float specular[4] = { 0, 0, 0, 1 };
	float position[4] = { 0, 0, 1, 0 }; // eye space
	float spot_direction[3] = { 0, 0, -1 }; // eye space
	float spot_exponent = 0;
	float spot_cutoff = 180;
	float attenuation[3] = { 1, 0, 0 };
};

struct TexGen {
	bool enabled = false;
	GLenum mode = GL_EYE_LINEAR;
	float object_plane[4] = { 0, 0, 0, 0 };
	float eye_plane[4] = { 0, 0, 0, 0 }; // already multiplied by the inverse modelview
};

struct State {
	GLenum error = GL_NO_ERROR;

	// Buffer object bindings
	GLuint array_buffer = 0;
	GLuint element_buffer = 0;

	// Matrices
	GLenum matrix_mode = GL_MODELVIEW;
	Mat4 modelview[MODELVIEW_STACK];
	int modelview_depth = 0;
	Mat4 projection[PROJECTION_STACK];
	int projection_depth = 0;
	Mat4 texture[TEXTURE_STACK];
	int texture_depth = 0;
	bool matrices_dirty = true;

	// Stencil as GL set it, and the colour mask (see apply_alpha_write()).
	bool stencil_test = false;
	int stencil_func = GU_ALWAYS;
	int stencil_ref = 0;
	int stencil_mask = 0xff;
	int stencil_ops[3] = { GU_KEEP, GU_KEEP, GU_KEEP };
	bool mask_rgb = true; // any of R, G, B written
	bool mask_alpha = true;
	bool alpha_write = false; // GE stencil currently writes GL alpha

	// Current vertex attributes
	float color[4] = { 1, 1, 1, 1 };
	float normal[3] = { 0, 0, 1 };
	float texcoord[2] = { 0, 0 };

	// Arrays
	ClientArray vertex_array;
	ClientArray color_array;
	ClientArray normal_array;
	ClientArray texcoord_array;
	int client_active_unit = 0;
	int active_unit = 0;

	// Texturing (unit 0)
	bool texture_2d = false;
	GLuint bound_texture = 0;
	GLenum tex_env_mode = GL_MODULATE;
	float tex_env_color[4] = { 0, 0, 0, 0 };
	float lod_bias = 0;
	TexGen texgen[4]; // S, T, R, Q
	bool texture_dirty = true;
	GLuint applied_texture = 0xffffffff;

	// Lighting
	bool lighting = false;
	Light lights[GL_LIGHT_COUNT];
	float light_model_ambient[4] = { 0.2f, 0.2f, 0.2f, 1.0f };
	float mat_ambient[4] = { 0.2f, 0.2f, 0.2f, 1.0f };
	float mat_diffuse[4] = { 0.8f, 0.8f, 0.8f, 1.0f };
	float mat_specular[4] = { 0, 0, 0, 1 };
	float mat_emission[4] = { 0, 0, 0, 1 };
	float mat_shininess = 0;
	bool color_material = false;
	GLenum color_material_mode = GL_AMBIENT_AND_DIFFUSE;
	bool lighting_dirty = true;

	// Fog
	GLenum fog_mode = GL_EXP;
	float fog_start = 0;
	float fog_end = 1;
	float fog_density = 1;
	float fog_color[4] = { 0, 0, 0, 0 };

	// Raster state
	GLint viewport[4] = { 0, 0, SCR_W, SCR_H };
	GLint scissor[4] = { 0, 0, SCR_W, SCR_H };
	GLenum depth_func = GL_LESS;
	bool blend = false;
	GLenum blend_src = GL_ONE;
	GLenum blend_dst = GL_ZERO;
	GLenum blend_equation = GL_FUNC_ADD;
	bool cull = false;
	GLenum cull_mode = GL_BACK;
	GLenum front_face = GL_CCW;
	bool polygon_offset_fill = false;
	float polygon_offset_factor = 0;
	float polygon_offset_units = 0;
	float clear_color[4] = { 0, 0, 0, 0 };
	GLint unpack_alignment = 4;
	GLint pack_alignment = 4;
	GLenum read_buffer = GL_BACK;

	// Immediate mode
	bool in_begin = false;
	GLenum begin_mode = GL_TRIANGLES;
};

State st;

Texture *textures = nullptr;
int texture_capacity = 0;

void *display_list = nullptr;
unsigned int display_list_size = 0;
unsigned int list_serial = 1;
GLGUFrameStats frame_stats; // the frame being built
GLGUFrameStats last_frame_stats; // the frame last swapped
unsigned int frame_first_draw_us = 0; // 0: no draw yet this frame
unsigned int draw_buffer_vram = VRAM_FB0;
unsigned int disp_buffer_vram = VRAM_FB1;
// Triple buffering: a finished frame is queued for the next vblank
// (pending) and the next one is drawn into the third buffer, so a frame
// that misses a vblank doesn't wait for the following one.
const unsigned int NO_BUFFER = 0xFFFFFFFFu;
unsigned int pending_buffer_vram = NO_BUFFER;
unsigned int pending_vcount = 0; // vblank count when it was queued
bool gu_ready = false;

const char *gl_vendor = "Sony / Godot";
const char *gl_renderer = "PSP Graphics Engine (sceGu)";
// 1.3 for glCompressedTexImage2D (GLFF wants it with S3TC); nothing else
// in GLFF keys off 1.3.
const char *gl_version = "1.3 sceGu";
// Deliberately short: GLFF enables each feature from this list.
// NVX_gpu_memory_info reports the 2 MB of VRAM, which puts GLFF's automatic
// texture budget at 512 px and 16-bit for everything.
const char *gl_extensions = "GL_ARB_texture_compression GL_ARB_vertex_buffer_object GL_EXT_texture_compression_s3tc GL_EXT_texture_edge_clamp GL_SGIS_texture_edge_clamp GL_NVX_gpu_memory_info";

void set_error(GLenum p_error) {
	if (st.error == GL_NO_ERROR) {
		st.error = p_error;
	}
}

/* Display list */

void list_restart() {
	frame_stats.list_bytes += sceGuCheckList();
	frame_stats.list_restarts++;
	sceGuFinish();
	sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	list_serial++;
	sceGuStart(GU_DIRECT, display_list);
}

// Display list memory for this draw (uncached, so no cache writeback).
// Restarts the list if it is full; nullptr if p_size can never fit.
void *list_alloc(int p_size) {
	const int headroom = 4096; // commands that follow this allocation
	if (p_size + headroom > (int)display_list_size) {
		return nullptr;
	}
	if (sceGuCheckList() + p_size + headroom > (int)display_list_size) {
		list_restart();
	}
	return sceGuGetMemory(p_size);
}

// Before the CPU changes a texture the GE may still read in this list.
void texture_wait_idle(Texture &p_tex) {
	if (p_tex.used_serial == list_serial) {
		list_restart();
	}
}

/* Texture storage */

Texture *texture_get(GLuint p_name) {
	if (p_name == 0 || (int)p_name >= texture_capacity) {
		return nullptr;
	}
	return &textures[p_name];
}

Texture *bound_texture() {
	return texture_get(st.bound_texture);
}

void texture_ensure_capacity(int p_count) {
	if (p_count <= texture_capacity) {
		return;
	}
	int new_capacity = texture_capacity ? texture_capacity : 64;
	while (new_capacity < p_count) {
		new_capacity *= 2;
	}
	Texture *n = new Texture[new_capacity];
	for (int i = 0; i < texture_capacity; i++) {
		n[i] = textures[i];
	}
	delete[] textures;
	textures = n;
	texture_capacity = new_capacity;
}

void texture_free_level(Texture &p_tex, int p_level) {
	if (p_tex.level_data[p_level]) {
		free(p_tex.level_data[p_level]);
		p_tex.level_data[p_level] = nullptr;
	}
	p_tex.level_w[p_level] = p_tex.level_h[p_level] = p_tex.level_stride[p_level] = 0;
}

void texture_free_all(Texture &p_tex) {
	for (int i = 0; i < MAX_TEX_LEVELS; i++) {
		texture_free_level(p_tex, i);
	}
	p_tex.width = p_tex.height = 0;
	p_tex.flipped = false;
}

bool psm_is_dxt(int p_psm) {
	return p_psm == GU_PSM_DXT1 || p_psm == GU_PSM_DXT3 || p_psm == GU_PSM_DXT5;
}

// Bytes per pixel; 0 for DXT (see dxt_level_size()).
int psm_bpp(int p_psm) {
	if (psm_is_dxt(p_psm)) {
		return 0;
	}
	return p_psm == GU_PSM_8888 ? 4 : 2;
}

int psm_for_internal_format(GLint p_internal_format) {
	switch (p_internal_format) {
		case GL_RGBA4:
			return GU_PSM_4444;
		case GL_RGB5:
			return GU_PSM_5650;
		case GL_RGB5_A1:
			return GU_PSM_5551;
		default:
			return GU_PSM_8888;
	}
}

int psm_for_compressed_format(GLenum p_format) {
	switch (p_format) {
		case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
		case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
			return GU_PSM_DXT1;
		case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
			return GU_PSM_DXT3;
		case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
			return GU_PSM_DXT5;
		default:
			return -1;
	}
}

int dxt_block_bytes(int p_psm) {
	return p_psm == GU_PSM_DXT1 ? 8 : 16;
}

// DXT levels: rows of 4x4 blocks, the buffer width (stride) in pixels is
// the width rounded up to a whole block.
size_t dxt_level_size(int p_psm, int p_w, int p_h) {
	return (size_t)((p_w + 3) / 4) * ((p_h + 3) / 4) * dxt_block_bytes(p_psm);
}

bool is_pot(int p_v) {
	return p_v > 0 && (p_v & (p_v - 1)) == 0;
}

// Row stride in pixels: at least 16 bytes, a multiple of 16 bytes.
int stride_for(int p_w, int p_bpp) {
	int min_px = 16 / p_bpp;
	int s = p_w < min_px ? min_px : p_w;
	return (s + min_px - 1) / min_px * min_px;
}

// (Re)allocates one level. Changing level 0's format or size drops the rest.
bool texture_alloc_level(Texture &p_tex, int p_level, int p_w, int p_h, int p_psm) {
	if (p_level < 0 || p_level >= MAX_TEX_LEVELS || p_w <= 0 || p_h <= 0) {
		set_error(GL_INVALID_VALUE);
		return false;
	}
	if (p_w > MAX_TEX_SIZE || p_h > MAX_TEX_SIZE) {
		set_error(GL_INVALID_VALUE);
		return false;
	}
	texture_wait_idle(p_tex);
	if (p_level == 0 && (p_tex.psm != p_psm || p_tex.width != p_w || p_tex.height != p_h)) {
		texture_free_all(p_tex);
	}
	if (p_level == 0) {
		p_tex.psm = p_psm;
		p_tex.bpp = psm_bpp(p_psm);
		p_tex.width = p_w;
		p_tex.height = p_h;
		p_tex.flipped = false;
	} else if (p_psm != p_tex.psm) {
		set_error(GL_INVALID_OPERATION); // mip levels must share level 0's format
		return false;
	}
	bool dxt = psm_is_dxt(p_tex.psm);
	int stride = dxt ? (p_w + 3) / 4 * 4 : stride_for(p_w, p_tex.bpp);
	if (p_tex.level_data[p_level] && p_tex.level_w[p_level] == p_w && p_tex.level_h[p_level] == p_h) {
		return true;
	}
	texture_free_level(p_tex, p_level);
	size_t size = dxt ? dxt_level_size(p_tex.psm, p_w, p_h) : (size_t)stride * p_h * p_tex.bpp;
	p_tex.level_data[p_level] = memalign(16, size);
	if (!p_tex.level_data[p_level]) {
		set_error(GL_OUT_OF_MEMORY);
		return false;
	}
	memset(p_tex.level_data[p_level], 0, size);
	p_tex.level_w[p_level] = p_w;
	p_tex.level_h[p_level] = p_h;
	p_tex.level_stride[p_level] = stride;
	return true;
}

// One RGBA8 pixel from GL client data.
bool read_source_pixel(const unsigned char *p_src, GLenum p_format, unsigned char *r_rgba) {
	switch (p_format) {
		case GL_RGBA:
			r_rgba[0] = p_src[0];
			r_rgba[1] = p_src[1];
			r_rgba[2] = p_src[2];
			r_rgba[3] = p_src[3];
			return true;
		case GL_RGB:
			r_rgba[0] = p_src[0];
			r_rgba[1] = p_src[1];
			r_rgba[2] = p_src[2];
			r_rgba[3] = 255;
			return true;
		case GL_LUMINANCE:
			r_rgba[0] = r_rgba[1] = r_rgba[2] = p_src[0];
			r_rgba[3] = 255;
			return true;
		case GL_LUMINANCE_ALPHA:
			r_rgba[0] = r_rgba[1] = r_rgba[2] = p_src[0];
			r_rgba[3] = p_src[1];
			return true;
		case GL_ALPHA:
			r_rgba[0] = r_rgba[1] = r_rgba[2] = 255;
			r_rgba[3] = p_src[0];
			return true;
		default:
			return false;
	}
}

int format_components(GLenum p_format) {
	switch (p_format) {
		case GL_RGBA:
			return 4;
		case GL_RGB:
			return 3;
		case GL_LUMINANCE_ALPHA:
			return 2;
		case GL_LUMINANCE:
		case GL_ALPHA:
			return 1;
		default:
			return 0;
	}
}

void write_texel(void *p_dst, int p_psm, const unsigned char *p_rgba) {
	switch (p_psm) {
		case GU_PSM_8888:
			memcpy(p_dst, p_rgba, 4);
			break;
		case GU_PSM_5650: {
			uint16_t v = (p_rgba[0] >> 3) | ((p_rgba[1] >> 2) << 5) | ((p_rgba[2] >> 3) << 11);
			memcpy(p_dst, &v, 2);
		} break;
		case GU_PSM_4444: {
			uint16_t v = (p_rgba[0] >> 4) | ((p_rgba[1] >> 4) << 4) | ((p_rgba[2] >> 4) << 8) | ((p_rgba[3] >> 4) << 12);
			memcpy(p_dst, &v, 2);
		} break;
		case GU_PSM_5551: {
			uint16_t v = (p_rgba[0] >> 3) | ((p_rgba[1] >> 3) << 5) | ((p_rgba[2] >> 3) << 10) | ((p_rgba[3] >> 7) << 15);
			memcpy(p_dst, &v, 2);
		} break;
	}
}

void read_texel(const void *p_src, int p_psm, unsigned char *r_rgba) {
	switch (p_psm) {
		case GU_PSM_8888:
			memcpy(r_rgba, p_src, 4);
			break;
		case GU_PSM_5650: {
			uint16_t v;
			memcpy(&v, p_src, 2);
			r_rgba[0] = (v & 0x1f) << 3;
			r_rgba[1] = ((v >> 5) & 0x3f) << 2;
			r_rgba[2] = ((v >> 11) & 0x1f) << 3;
			r_rgba[3] = 255;
		} break;
		case GU_PSM_4444: {
			uint16_t v;
			memcpy(&v, p_src, 2);
			r_rgba[0] = (v & 0xf) * 17;
			r_rgba[1] = ((v >> 4) & 0xf) * 17;
			r_rgba[2] = ((v >> 8) & 0xf) * 17;
			r_rgba[3] = ((v >> 12) & 0xf) * 17;
		} break;
		case GU_PSM_5551: {
			uint16_t v;
			memcpy(&v, p_src, 2);
			r_rgba[0] = (v & 0x1f) << 3;
			r_rgba[1] = ((v >> 5) & 0x1f) << 3;
			r_rgba[2] = ((v >> 10) & 0x1f) << 3;
			r_rgba[3] = (v >> 15) ? 255 : 0;
		} break;
	}
}

// Converts GL client pixels into a level at (x, y).
void texture_upload(Texture &p_tex, int p_level, int p_x, int p_y, int p_w, int p_h, GLenum p_format, GLenum p_type, const void *p_pixels) {
	if (!p_pixels) {
		return;
	}
	if (p_type != GL_UNSIGNED_BYTE) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (psm_is_dxt(p_tex.psm)) {
		set_error(GL_INVALID_OPERATION); // no sub-images into compressed levels
		return;
	}
	int comps = format_components(p_format);
	if (!comps) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	int lw = p_tex.level_w[p_level];
	int lh = p_tex.level_h[p_level];
	if (p_x < 0 || p_y < 0 || p_x + p_w > lw || p_y + p_h > lh) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	int align = st.unpack_alignment > 0 ? st.unpack_alignment : 1;
	int src_pitch = (p_w * comps + align - 1) / align * align;
	unsigned char *dst_base = (unsigned char *)p_tex.level_data[p_level];
	int stride_bytes = p_tex.level_stride[p_level] * p_tex.bpp;
	const unsigned char *src_rows = (const unsigned char *)p_pixels;

	for (int row = 0; row < p_h; row++) {
		const unsigned char *src = src_rows + (size_t)row * src_pitch;
		unsigned char *dst = dst_base + (size_t)(p_y + row) * stride_bytes + (size_t)p_x * p_tex.bpp;
		if (p_format == GL_RGBA && p_tex.psm == GU_PSM_8888) {
			memcpy(dst, src, (size_t)p_w * 4);
			continue;
		}
		unsigned char rgba[4];
		for (int col = 0; col < p_w; col++) {
			read_source_pixel(src + col * comps, p_format, rgba);
			write_texel(dst + col * p_tex.bpp, p_tex.psm, rgba);
		}
	}

	unsigned char *first = dst_base + (size_t)p_y * stride_bytes;
	sceKernelDcacheWritebackRange(first, (size_t)p_h * stride_bytes);
}

// Box-filters level n into n + 1 down to 1x1 (RGBA8888 and 16-bit).
void texture_generate_mipmaps(Texture &p_tex) {
	if (!p_tex.level_data[0] || psm_is_dxt(p_tex.psm)) {
		return;
	}
	texture_wait_idle(p_tex);
	for (int level = 1; level < MAX_TEX_LEVELS; level++) {
		int pw = p_tex.level_w[level - 1];
		int ph = p_tex.level_h[level - 1];
		if (pw <= 1 && ph <= 1) {
			break;
		}
		int w = pw > 1 ? pw / 2 : 1;
		int h = ph > 1 ? ph / 2 : 1;
		if (!texture_alloc_level(p_tex, level, w, h, p_tex.psm)) {
			return;
		}
		const unsigned char *src = (const unsigned char *)p_tex.level_data[level - 1];
		unsigned char *dst = (unsigned char *)p_tex.level_data[level];
		int src_stride = p_tex.level_stride[level - 1] * p_tex.bpp;
		int dst_stride = p_tex.level_stride[level] * p_tex.bpp;
		for (int y = 0; y < h; y++) {
			for (int x = 0; x < w; x++) {
				int sum[4] = { 0, 0, 0, 0 };
				int n = 0;
				for (int dy = 0; dy < 2; dy++) {
					for (int dx = 0; dx < 2; dx++) {
						int sx = x * 2 + dx;
						int sy = y * 2 + dy;
						if (sx >= pw || sy >= ph) {
							continue;
						}
						unsigned char t[4];
						read_texel(src + (size_t)sy * src_stride + (size_t)sx * p_tex.bpp, p_tex.psm, t);
						for (int c = 0; c < 4; c++) {
							sum[c] += t[c];
						}
						n++;
					}
				}
				unsigned char out[4];
				for (int c = 0; c < 4; c++) {
					out[c] = (unsigned char)(sum[c] / (n ? n : 1));
				}
				write_texel(dst + (size_t)y * dst_stride + (size_t)x * p_tex.bpp, p_tex.psm, out);
			}
		}
		sceKernelDcacheWritebackRange(dst, (size_t)h * dst_stride);
	}
}

/* GL -> GU enums */

int gu_compare_func(GLenum p_func) {
	switch (p_func) {
		case GL_NEVER:
			return GU_NEVER;
		case GL_LESS:
			return GU_LESS;
		case GL_EQUAL:
			return GU_EQUAL;
		case GL_LEQUAL:
			return GU_LEQUAL;
		case GL_GREATER:
			return GU_GREATER;
		case GL_NOTEQUAL:
			return GU_NOTEQUAL;
		case GL_GEQUAL:
			return GU_GEQUAL;
		default:
			return GU_ALWAYS;
	}
}

// Depth runs backwards (DepthRange(65535, 0)), so the comparison flips.
int gu_depth_func(GLenum p_func) {
	switch (p_func) {
		case GL_LESS:
			return GU_GREATER;
		case GL_LEQUAL:
			return GU_GEQUAL;
		case GL_GREATER:
			return GU_LESS;
		case GL_GEQUAL:
			return GU_LEQUAL;
		default:
			return gu_compare_func(p_func);
	}
}

int gu_stencil_op(GLenum p_op) {
	switch (p_op) {
		case GL_ZERO:
			return GU_ZERO;
		case GL_REPLACE:
			return GU_REPLACE;
		case GL_INCR:
			return GU_INCR;
		case GL_DECR:
			return GU_DECR;
		case GL_INVERT:
			return GU_INVERT;
		default:
			return GU_KEEP;
	}
}

// For the source factor, the GE's "other colour" is the destination colour,
// and for the destination factor it's the source colour. ONE/ZERO use GU_FIX.
int gu_blend_factor(GLenum p_factor, bool p_is_src, unsigned int &r_fix) {
	r_fix = 0;
	switch (p_factor) {
		case GL_ZERO:
			r_fix = 0x000000;
			return GU_FIX;
		case GL_ONE:
			r_fix = 0xffffff;
			return GU_FIX;
		case GL_SRC_ALPHA:
			return GU_SRC_ALPHA;
		case GL_ONE_MINUS_SRC_ALPHA:
			return GU_ONE_MINUS_SRC_ALPHA;
		case GL_DST_ALPHA:
			return GU_DST_ALPHA;
		case GL_ONE_MINUS_DST_ALPHA:
			return GU_ONE_MINUS_DST_ALPHA;
		case GL_DST_COLOR:
			if (p_is_src) {
				return GU_OTHER_COLOR;
			}
			break;
		case GL_ONE_MINUS_DST_COLOR:
			if (p_is_src) {
				return GU_ONE_MINUS_OTHER_COLOR;
			}
			break;
		case GL_SRC_COLOR:
			if (!p_is_src) {
				return GU_OTHER_COLOR;
			}
			break;
		case GL_ONE_MINUS_SRC_COLOR:
			if (!p_is_src) {
				return GU_ONE_MINUS_OTHER_COLOR;
			}
			break;
		default:
			break;
	}
	// Not expressible on the GE (e.g. src * src colour): fall back to ONE.
	r_fix = 0xffffff;
	return GU_FIX;
}

int gu_blend_op(GLenum p_equation) {
	switch (p_equation) {
		case GL_FUNC_SUBTRACT:
			return GU_SUBTRACT;
		case GL_FUNC_REVERSE_SUBTRACT:
			return GU_REVERSE_SUBTRACT;
		case GL_MIN:
			return GU_MIN;
		case GL_MAX:
			return GU_MAX;
		default:
			return GU_ADD;
	}
}

int gu_filter(GLenum p_filter) {
	switch (p_filter) {
		case GL_NEAREST:
			return GU_NEAREST;
		case GL_LINEAR:
			return GU_LINEAR;
		case GL_NEAREST_MIPMAP_NEAREST:
			return GU_NEAREST_MIPMAP_NEAREST;
		case GL_LINEAR_MIPMAP_NEAREST:
			return GU_LINEAR_MIPMAP_NEAREST;
		case GL_NEAREST_MIPMAP_LINEAR:
			return GU_NEAREST_MIPMAP_LINEAR;
		case GL_LINEAR_MIPMAP_LINEAR:
			return GU_LINEAR_MIPMAP_LINEAR;
		default:
			return GU_LINEAR;
	}
}

bool filter_uses_mipmaps(GLenum p_filter) {
	return p_filter != GL_NEAREST && p_filter != GL_LINEAR;
}

int gu_wrap(GLenum p_wrap) {
	return p_wrap == GL_REPEAT ? GU_REPEAT : GU_CLAMP;
}

int gu_tex_func(GLenum p_mode) {
	switch (p_mode) {
		case GL_REPLACE:
			return GU_TFX_REPLACE;
		case GL_DECAL:
			return GU_TFX_DECAL;
		case GL_BLEND:
			return GU_TFX_BLEND;
		case GL_ADD:
			return GU_TFX_ADD;
		default:
			return GU_TFX_MODULATE; // GL_MODULATE, and GL_COMBINE (not advertised)
	}
}

/* State application */

void apply_cull() {
	if (!st.cull || st.cull_mode == GL_FRONT_AND_BACK) {
		sceGuDisable(GU_CULL_FACE);
		return;
	}
	// GL's winding maps straight onto the GE: the Y flip into GE screen space
	// happens together with the viewport mapping, so the screen-space winding
	// the GE tests is GL's. (Mapping CCW to GU_CW culled every front face:
	// meshes drew inside out and single-sided ones, like floors, vanished.)
	bool front_ccw = st.front_face == GL_CCW;
	if (st.cull_mode == GL_FRONT) {
		front_ccw = !front_ccw; // the GE only culls back faces
	}
	sceGuFrontFace(front_ccw ? GU_CCW : GU_CW);
	sceGuEnable(GU_CULL_FACE);
}

void apply_blend() {
	unsigned int fix_src, fix_dst;
	int src = gu_blend_factor(st.blend_src, true, fix_src);
	int dst = gu_blend_factor(st.blend_dst, false, fix_dst);
	sceGuBlendFunc(gu_blend_op(st.blend_equation), src, dst, fix_src, fix_dst);
}

void apply_depth_offset() {
	int offset = 0;
	if (st.polygon_offset_fill) {
		// GL pushes positive offsets away from the viewer; here away is smaller.
		offset = -(int)lrintf(st.polygon_offset_units + st.polygon_offset_factor);
	}
	sceGuDepthOffset((unsigned int)offset);
	sceGuDepthRange(65535, 0);
}

void apply_viewport() {
	int x = st.viewport[0];
	int y = st.viewport[1];
	int w = st.viewport[2];
	int h = st.viewport[3];
	// GL's origin is bottom-left, the GE's top-left. sceGuOffset() is
	// (2048 - SCR_W / 2, 2048 - SCR_H / 2).
	int cx = 2048 - SCR_W / 2 + x + w / 2;
	int cy = 2048 - SCR_H / 2 + (SCR_H - y - h) + h / 2;
	sceGuViewport(cx, cy, w, h);
}

void apply_scissor() {
	int x = st.scissor[0];
	int y = SCR_H - st.scissor[1] - st.scissor[3];
	int w = st.scissor[2];
	int h = st.scissor[3];
	if (x < 0) {
		w += x;
		x = 0;
	}
	if (y < 0) {
		h += y;
		y = 0;
	}
	if (x + w > SCR_W) {
		w = SCR_W - x;
	}
	if (y + h > SCR_H) {
		h = SCR_H - y;
	}
	if (w < 1 || h < 1) {
		// GL draws nothing; the GE can't express an empty region.
		x = y = 0;
		w = h = 1;
	}
	sceGuScissor(x, y, w, h);
}

void apply_fog_params() {
	float start = st.fog_start;
	float end = st.fog_end;
	if (st.fog_mode != GL_LINEAR) {
		// The GE only does linear fog; approximate EXP/EXP2 by where they
		// reach ~95%.
		start = 0;
		end = st.fog_density > 0 ? 3.0f / st.fog_density : 1.0f;
	}
	if (end <= start) {
		end = start + 0.0001f;
	}
	sceGuFog(start, end, pack_color(st.fog_color) & 0x00ffffff);
}

void apply_matrices() {
	if (!st.matrices_dirty) {
		return;
	}
	ScePspFMatrix4 m;
	to_gu_matrix(m, st.projection[st.projection_depth]);
	sceGuSetMatrix(GU_PROJECTION, &m);
	to_gu_matrix(m, st.modelview[st.modelview_depth]);
	sceGuSetMatrix(GU_MODEL, &m);
	st.matrices_dirty = false;
	st.texture_dirty = true; // eye-linear texgen depends on the modelview
}

void apply_lighting() {
	if (!st.lighting_dirty) {
		return;
	}
	st.lighting_dirty = false;

	sceGuAmbient(pack_color(st.light_model_ambient));

	// Lit alpha comes from the material ambient alpha on the GE, from the
	// diffuse alpha in GL.
	unsigned int ambient = pack_color(st.mat_ambient) & 0x00ffffff;
	unsigned int diffuse_alpha = clamp_byte(st.mat_diffuse[3]) << 24;
	sceGuModelColor(pack_color(st.mat_emission) & 0x00ffffff, ambient, pack_color(st.mat_diffuse) & 0x00ffffff, pack_color(st.mat_specular) & 0x00ffffff);
	sceGuMaterial(GU_AMBIENT, ambient | diffuse_alpha);
	sceGuSpecular(st.mat_shininess);

	int components = 0;
	if (st.color_material) {
		switch (st.color_material_mode) {
			case GL_AMBIENT:
				components = GU_AMBIENT;
				break;
			case GL_DIFFUSE:
				components = GU_DIFFUSE;
				break;
			case GL_SPECULAR:
				components = GU_SPECULAR;
				break;
			case GL_AMBIENT_AND_DIFFUSE:
				components = GU_AMBIENT | GU_DIFFUSE;
				break;
			default:
				break;
		}
	}
	sceGuColorMaterial(components);

	for (int i = 0; i < GE_LIGHTS; i++) {
		const Light &l = st.lights[i];
		if (!l.enabled) {
			sceGuDisable(GU_LIGHT0 + i);
			continue;
		}
		bool has_specular = l.specular[0] > 0 || l.specular[1] > 0 || l.specular[2] > 0;
		int type;
		ScePspFVector3 pos;
		if (l.position[3] == 0.0f) {
			type = GU_DIRECTIONAL;
			pos.x = l.position[0];
			pos.y = l.position[1];
			pos.z = l.position[2];
		} else {
			type = l.spot_cutoff < 180.0f ? GU_SPOTLIGHT : GU_POINTLIGHT;
			pos.x = l.position[0] / l.position[3];
			pos.y = l.position[1] / l.position[3];
			pos.z = l.position[2] / l.position[3];
		}
		sceGuLight(i, type, has_specular ? GU_DIFFUSE_AND_SPECULAR : GU_AMBIENT_AND_DIFFUSE, &pos);
		sceGuLightColor(i, GU_AMBIENT, pack_color(l.ambient));
		sceGuLightColor(i, GU_DIFFUSE, pack_color(l.diffuse));
		sceGuLightColor(i, GU_SPECULAR, pack_color(l.specular));
		if (type != GU_DIRECTIONAL) {
			sceGuLightAtt(i, l.attenuation[0], l.attenuation[1], l.attenuation[2]);
		}
		if (type == GU_SPOTLIGHT) {
			ScePspFVector3 dir = { l.spot_direction[0], l.spot_direction[1], l.spot_direction[2] };
			sceGuLightSpot(i, &dir, l.spot_exponent, cosf(l.spot_cutoff * (float)M_PI / 180.0f));
		}
		sceGuEnable(GU_LIGHT0 + i);
	}
}

// Builds the texture matrix (s, t, q rows) and picks its input; false when
// plain UVs suffice.
bool build_texture_matrix(const Texture *p_tex, Mat4 &r_matrix, int &r_source) {
	Mat4 gen;
	mat_identity(gen);
	r_source = GU_UV;
	bool generated = false;

	const TexGen &gs = st.texgen[0];
	const TexGen &gt = st.texgen[1];
	if (gs.enabled || gt.enabled) {
		GLenum mode = gs.enabled ? gs.mode : gt.mode;
		const Mat4 &mv = st.modelview[st.modelview_depth];
		memset(gen.m, 0, sizeof(gen.m));
		gen.m[15] = 1.0f; // q = 1
		if (mode == GL_OBJECT_LINEAR || mode == GL_EYE_LINEAR) {
			r_source = GU_POSITION;
			for (int row = 0; row < 2; row++) {
				const TexGen &g = st.texgen[row];
				float plane[4];
				if (!g.enabled) {
					// Coordinate not generated: GL uses the current texcoord.
					plane[0] = plane[1] = plane[2] = 0;
					plane[3] = st.texcoord[row];
				} else if (g.mode == GL_EYE_LINEAR) {
					// Eye-space plane against eye position = (plane * MV) against object position.
					for (int c = 0; c < 4; c++) {
						plane[c] = g.eye_plane[0] * mv.m[c * 4 + 0] + g.eye_plane[1] * mv.m[c * 4 + 1] + g.eye_plane[2] * mv.m[c * 4 + 2] + g.eye_plane[3] * mv.m[c * 4 + 3];
					}
				} else {
					memcpy(plane, g.object_plane, sizeof(plane));
				}
				for (int c = 0; c < 4; c++) {
					gen.m[c * 4 + row] = plane[c];
				}
			}
		} else {
			// GL_SPHERE_MAP / GL_REFLECTION_MAP: approximated from the eye-space
			// normal, s = 0.5 + 0.5 * n.x, t = 0.5 + 0.5 * n.y.
			r_source = GU_NORMALIZED_NORMAL;
			for (int c = 0; c < 3; c++) {
				gen.m[c * 4 + 0] = 0.5f * mv.m[c * 4 + 0];
				gen.m[c * 4 + 1] = 0.5f * mv.m[c * 4 + 1];
			}
			gen.m[12] = 0.5f;
			gen.m[13] = 0.5f;
		}
		generated = true;
	}

	Mat4 m;
	mat_mul(m, st.texture[st.texture_depth], gen);

	if (p_tex && p_tex->flipped) {
		Mat4 flip;
		mat_identity(flip);
		flip.m[5] = -1.0f;
		flip.m[13] = p_tex->flip_v;
		mat_mul(m, flip, m);
	}

	r_matrix = m;
	return generated || !mat_is_identity(m);
}

void apply_texturing(bool p_use_texture, Texture *p_tex) {
	if (!p_use_texture) {
		sceGuDisable(GU_TEXTURE_2D);
		return;
	}
	sceGuEnable(GU_TEXTURE_2D);
	p_tex->used_serial = list_serial;

	if (st.texture_dirty || st.applied_texture != st.bound_texture) {
		int levels = 1;
		if (filter_uses_mipmaps(p_tex->min_filter)) {
			while (levels < MAX_TEX_LEVELS && levels <= p_tex->max_level && p_tex->level_data[levels]) {
				levels++;
			}
		}
		sceGuTexMode(p_tex->psm, levels - 1, 0, 0);
		for (int i = 0; i < levels; i++) {
			sceGuTexImage(i, p_tex->level_w[i], p_tex->level_h[i], p_tex->level_stride[i], p_tex->level_data[i]);
		}
		GLenum min_filter = p_tex->min_filter;
		if (levels == 1 && filter_uses_mipmaps(min_filter)) {
			// Incomplete mip chain: use level 0 like GL_LINEAR would.
			min_filter = (min_filter == GL_NEAREST_MIPMAP_NEAREST || min_filter == GL_NEAREST_MIPMAP_LINEAR) ? GL_NEAREST : GL_LINEAR;
		}
		sceGuTexFilter(gu_filter(min_filter), gu_filter(p_tex->mag_filter));
		sceGuTexWrap(gu_wrap(p_tex->wrap_s), gu_wrap(p_tex->wrap_t));
		sceGuTexFunc(gu_tex_func(st.tex_env_mode), GU_TCC_RGBA);
		sceGuTexEnvColor(pack_color(st.tex_env_color));
		sceGuTexLevelMode(GU_TEXTURE_AUTO, st.lod_bias);
		sceGuTexFlush();

		Mat4 tm;
		int source;
		if (build_texture_matrix(p_tex, tm, source)) {
			ScePspFMatrix4 gm;
			// The GE uses the s, t and q rows (q divides); GL's r row is dropped.
			Mat4 packed;
			for (int c = 0; c < 4; c++) {
				packed.m[c * 4 + 0] = tm.m[c * 4 + 0];
				packed.m[c * 4 + 1] = tm.m[c * 4 + 1];
				packed.m[c * 4 + 2] = tm.m[c * 4 + 3];
				packed.m[c * 4 + 3] = 0.0f;
			}
			if (source == GU_UV) {
				// GE input is (u, v, 1) plus translation; GL's is (s, t, 0, 1).
				packed.m[8] = packed.m[9] = packed.m[10] = 0.0f;
			}
			to_gu_matrix(gm, packed);
			sceGuSetMatrix(GU_TEXTURE, &gm);
			sceGuTexMapMode(GU_TEXTURE_MATRIX, 0, 0);
			sceGuTexProjMapMode(source);
		} else {
			sceGuTexMapMode(GU_TEXTURE_COORDS, 0, 0);
			sceGuTexScale(1.0f, 1.0f);
			sceGuTexOffset(0.0f, 0.0f);
		}

		st.applied_texture = st.bound_texture;
		st.texture_dirty = false;
	}
}

/* Buffer objects */

// GL buffer objects (ARB_vertex_buffer_object): their contents in RAM,
// written back from the data cache so the GE can read indices straight from
// them, plus GE-format copies of vertex arrays drawn from them (GeCopy),
// converted once instead of into the display list on every draw. A copy has
// no colour component; the draw's constant colour goes in as the material
// colour (apply_constant_color()).
struct GeCopy {
	unsigned char *data = nullptr;
	int count = 0; // vertices converted
	int stride = 0;
	int vtype = 0;
	unsigned int used_serial = 0; // display list serial it was last drawn in
	// The arrays it was converted from.
	bool tex = false;
	bool normal = false;
	uintptr_t v_offset = 0;
	uintptr_t n_offset = 0;
	uintptr_t t_offset = 0;
	GLsizei v_stride = 0;
	GLsizei n_stride = 0;
	GLsizei t_stride = 0;
	GLint v_size = 0;
	GLint t_size = 0;
};

enum {
	GE_COPIES = 2, // per buffer: e.g. lit and unlit layouts of one mesh
};

struct Buffer {
	bool used = false;
	unsigned char *data = nullptr;
	int size = 0;
	unsigned int used_serial = 0; // list serial the GE last read indices from it in
	GeCopy copies[GE_COPIES];
	int next_copy = 0;
};

Buffer *buffers = nullptr;
int buffer_capacity = 0;
unsigned int buffer_bytes = 0; // GL contents
unsigned int copy_bytes = 0; // GE copies

Buffer *buffer_get(GLuint p_name) {
	if (p_name == 0 || (int)p_name >= buffer_capacity || !buffers[p_name].used) {
		return nullptr;
	}
	return &buffers[p_name];
}

GLuint *buffer_binding(GLenum p_target) {
	if (p_target == GL_ARRAY_BUFFER) {
		return &st.array_buffer;
	}
	if (p_target == GL_ELEMENT_ARRAY_BUFFER) {
		return &st.element_buffer;
	}
	return nullptr;
}

// Before the CPU frees or changes memory the GE may still read in this list.
void buffer_wait_idle(unsigned int p_serial) {
	if (p_serial == list_serial) {
		list_restart();
	}
}

void copy_free(GeCopy &p_copy) {
	if (p_copy.data) {
		buffer_wait_idle(p_copy.used_serial);
		free(p_copy.data);
		copy_bytes -= (unsigned int)(p_copy.count * p_copy.stride);
	}
	p_copy = GeCopy();
}

void buffer_free_contents(Buffer &p_buf) {
	for (int i = 0; i < GE_COPIES; i++) {
		copy_free(p_buf.copies[i]);
	}
	if (p_buf.data) {
		buffer_wait_idle(p_buf.used_serial);
		free(p_buf.data);
		buffer_bytes -= (unsigned int)p_buf.size;
		p_buf.data = nullptr;
		p_buf.size = 0;
	}
}

unsigned int cache_lines(unsigned int p_size) {
	return (p_size + 63) & ~63u;
}

/* Vertex conversion */

const unsigned char *array_element(const ClientArray &p_array, int p_index, int p_elem_size) {
	int stride = p_array.stride ? p_array.stride : p_elem_size;
	return p_array.ptr + (size_t)p_index * stride;
}

int type_size(GLenum p_type) {
	switch (p_type) {
		case GL_FLOAT:
			return 4;
		case GL_UNSIGNED_BYTE:
		case GL_BYTE:
			return 1;
		case GL_SHORT:
		case GL_UNSIGNED_SHORT:
			return 2;
		case GL_INT:
		case GL_UNSIGNED_INT:
			return 4;
		default:
			return 4;
	}
}

float read_component(const unsigned char *p_src, GLenum p_type, int p_i) {
	switch (p_type) {
		case GL_FLOAT: {
			float f;
			memcpy(&f, p_src + p_i * 4, 4);
			return f;
		}
		case GL_UNSIGNED_BYTE:
			return p_src[p_i] / 255.0f;
		case GL_SHORT: {
			int16_t s;
			memcpy(&s, p_src + p_i * 2, 2);
			return s;
		}
		default:
			return 0.0f;
	}
}

struct Layout {
	bool tex = false;
	bool normal = false;
	int stride = 0; // bytes
	int vtype = 0;
};

Layout make_layout(bool p_texture, bool p_normal) {
	Layout l;
	l.tex = p_texture;
	l.normal = p_normal;
	l.stride = (p_texture ? 8 : 0) + 4 + (p_normal ? 12 : 0) + 12;
	l.vtype = GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D;
	if (p_texture) {
		l.vtype |= GU_TEXTURE_32BITF;
	}
	if (p_normal) {
		l.vtype |= GU_NORMAL_32BITF;
	}
	return l;
}

// Writes vertex p_index of the enabled arrays in GE order: uv, colour, normal, position.
void emit_vertex(unsigned char *p_dst, const Layout &p_layout, int p_index, unsigned int p_current_color) {
	float *f = (float *)p_dst;
	if (p_layout.tex) {
		const ClientArray &a = st.texcoord_array;
		if (a.enabled && a.ptr) {
			const unsigned char *src = array_element(a, p_index, a.size * type_size(a.type));
			f[0] = read_component(src, a.type, 0);
			f[1] = a.size > 1 ? read_component(src, a.type, 1) : 0.0f;
		} else {
			f[0] = st.texcoord[0];
			f[1] = st.texcoord[1];
		}
		f += 2;
	}

	unsigned int color = p_current_color;
	const ClientArray &ca = st.color_array;
	if (ca.enabled && ca.ptr) {
		const unsigned char *src = array_element(ca, p_index, ca.size * type_size(ca.type));
		if (ca.type == GL_UNSIGNED_BYTE) {
			color = src[0] | (src[1] << 8) | (src[2] << 16) | ((ca.size > 3 ? src[3] : 255u) << 24);
		} else {
			float c[4] = { 1, 1, 1, 1 };
			for (int i = 0; i < ca.size && i < 4; i++) {
				c[i] = read_component(src, ca.type, i);
			}
			color = pack_color(c);
		}
	}
	memcpy(f, &color, 4);
	f += 1;

	if (p_layout.normal) {
		const ClientArray &a = st.normal_array;
		if (a.enabled && a.ptr) {
			const unsigned char *src = array_element(a, p_index, 3 * type_size(a.type));
			f[0] = read_component(src, a.type, 0);
			f[1] = read_component(src, a.type, 1);
			f[2] = read_component(src, a.type, 2);
		} else {
			f[0] = st.normal[0];
			f[1] = st.normal[1];
			f[2] = st.normal[2];
		}
		f += 3;
	}

	const ClientArray &va = st.vertex_array;
	const unsigned char *src = array_element(va, p_index, va.size * type_size(va.type));
	f[0] = read_component(src, va.type, 0);
	f[1] = va.size > 1 ? read_component(src, va.type, 1) : 0.0f;
	f[2] = va.size > 2 ? read_component(src, va.type, 2) : 0.0f;
	if (va.size > 3) {
		float w = read_component(src, va.type, 3);
		if (w != 0.0f && w != 1.0f) {
			f[0] /= w;
			f[1] /= w;
			f[2] /= w;
		}
	}
}

bool is_polygon_mode(GLenum p_mode) {
	return p_mode == GL_TRIANGLES || p_mode == GL_TRIANGLE_STRIP || p_mode == GL_TRIANGLE_FAN || p_mode == GL_QUADS || p_mode == GL_QUAD_STRIP || p_mode == GL_POLYGON;
}

// Primitive the GE draws for p_mode; QUADS and LINE_LOOP need generated indices.
int gu_primitive(GLenum p_mode) {
	switch (p_mode) {
		case GL_POINTS:
			return GU_POINTS;
		case GL_LINES:
			return GU_LINES;
		case GL_LINE_STRIP:
		case GL_LINE_LOOP:
			return GU_LINE_STRIP;
		case GL_TRIANGLE_STRIP:
		case GL_QUAD_STRIP:
			return GU_TRIANGLE_STRIP;
		case GL_TRIANGLE_FAN:
		case GL_POLYGON:
			return GU_TRIANGLE_FAN;
		case GL_TRIANGLES:
		case GL_QUADS:
		default:
			return GU_TRIANGLES;
	}
}

// Applies all state for a draw. False: nothing should be drawn.
// GL alpha writes. The GE keeps framebuffer alpha as the stencil value and
// only clears and stencil ops write it. An alpha-only colour mask, with GL's
// own stencil test off, is how GLFF writes alpha (rebuilding a viewport's
// alpha before it is copied out): done as a stencil REPLACE with the current
// colour's alpha, so it must be constant over the draw. Called per draw.
void apply_alpha_write() {
	bool want = st.mask_alpha && !st.mask_rgb && !st.stencil_test;
	if (want) {
		sceGuEnable(GU_STENCIL_TEST);
		sceGuStencilFunc(GU_ALWAYS, clamp_byte(st.color[3]), 0xff);
		sceGuStencilOp(GU_KEEP, GU_KEEP, GU_REPLACE);
		st.alpha_write = true;
	} else if (st.alpha_write) {
		st.stencil_test ? sceGuEnable(GU_STENCIL_TEST) : sceGuDisable(GU_STENCIL_TEST);
		sceGuStencilFunc(st.stencil_func, st.stencil_ref, st.stencil_mask);
		sceGuStencilOp(st.stencil_ops[0], st.stencil_ops[1], st.stencil_ops[2]);
		st.alpha_write = false;
	}
}

bool prepare_draw(GLenum p_mode, Layout &r_layout, unsigned int &r_color) {
	if (!gu_ready || !st.vertex_array.enabled || !st.vertex_array.ptr) {
		return false;
	}
	if (st.cull && st.cull_mode == GL_FRONT_AND_BACK && is_polygon_mode(p_mode)) {
		return false;
	}

	apply_matrices();
	apply_alpha_write();
	if (st.lighting) {
		apply_lighting();
	}

	Texture *tex = st.texture_2d ? bound_texture() : nullptr;
	bool use_texture = tex && tex->level_data[0];
	apply_texturing(use_texture, tex);

	bool texgen_normal = use_texture && ((st.texgen[0].enabled && (st.texgen[0].mode == GL_SPHERE_MAP || st.texgen[0].mode == GL_REFLECTION_MAP)) || (st.texgen[1].enabled && (st.texgen[1].mode == GL_SPHERE_MAP || st.texgen[1].mode == GL_REFLECTION_MAP)));
	r_layout = make_layout(use_texture, st.lighting || texgen_normal);
	r_color = pack_color(st.color);
	return true;
}

// Draws vertices [p_first, p_first + p_count) with optional 16-bit indices
// (already relative to p_first).
void submit(GLenum p_mode, const Layout &p_layout, unsigned int p_color, int p_first, int p_count, const uint16_t *p_indices, int p_index_count) {
	// One allocation: a list restart between two would leave the first in
	// the old, finished list.
	int vbytes = p_layout.stride * p_count; // multiple of 4
	int ibytes = p_indices ? (p_index_count * 2 + 3) / 4 * 4 : 0;
	unsigned char *verts = (unsigned char *)list_alloc(vbytes + ibytes);
	if (!verts) {
		set_error(GL_OUT_OF_MEMORY);
		return;
	}
	unsigned int c0 = sceKernelGetSystemTimeLow();
	if (!frame_first_draw_us) {
		frame_first_draw_us = c0 | 1;
	}
	for (int i = 0; i < p_count; i++) {
		emit_vertex(verts + (size_t)i * p_layout.stride, p_layout, p_first + i, p_color);
	}
	frame_stats.convert_us += sceKernelGetSystemTimeLow() - c0;
	if (p_indices) {
		uint16_t *idx = (uint16_t *)(verts + vbytes);
		memcpy(idx, p_indices, (size_t)p_index_count * 2);
		sceGuDrawArray(gu_primitive(p_mode), p_layout.vtype | GU_INDEX_16BIT, p_index_count, idx, verts);
	} else {
		sceGuDrawArray(gu_primitive(p_mode), p_layout.vtype, p_count, nullptr, verts);
	}
	frame_stats.draws++;
	frame_stats.vertices += p_count;
}

// Index lists for primitives the GE lacks, over vertices 0..p_count-1.
uint16_t *index_scratch = nullptr;
int index_scratch_size = 0;

uint16_t *scratch_indices(int p_count) {
	if (p_count > index_scratch_size) {
		free(index_scratch);
		index_scratch = (uint16_t *)malloc((size_t)p_count * 2);
		index_scratch_size = index_scratch ? p_count : 0;
	}
	return index_scratch;
}

// Rewrites p_count source indices (QUADS / LINE_LOOP) into GE triangles /
// strip indices. Returns the new count.
int expand_indices(GLenum p_mode, const uint16_t *p_src, int p_count, uint16_t *r_dst) {
	int n = 0;
	if (p_mode == GL_QUADS) {
		for (int q = 0; q + 3 < p_count; q += 4) {
			r_dst[n++] = p_src[q + 0];
			r_dst[n++] = p_src[q + 1];
			r_dst[n++] = p_src[q + 2];
			r_dst[n++] = p_src[q + 0];
			r_dst[n++] = p_src[q + 2];
			r_dst[n++] = p_src[q + 3];
		}
	} else if (p_mode == GL_LINE_LOOP) {
		for (int i = 0; i < p_count; i++) {
			r_dst[n++] = p_src[i];
		}
		if (p_count > 1) {
			r_dst[n++] = p_src[0];
		}
	} else {
		memcpy(r_dst, p_src, (size_t)p_count * 2);
		n = p_count;
	}
	return n;
}

int expanded_count(GLenum p_mode, int p_count) {
	if (p_mode == GL_QUADS) {
		return p_count / 4 * 6;
	}
	if (p_mode == GL_LINE_LOOP) {
		return p_count + 1;
	}
	return p_count;
}

// Arrays set while a buffer was bound point into it; their addresses are
// worked out at each draw, since glBufferData may have moved the contents.
void resolve_array(ClientArray &p_array) {
	if (!p_array.buffer) {
		return;
	}
	Buffer *b = buffer_get(p_array.buffer);
	p_array.ptr = (b && b->data && (int)p_array.offset < b->size) ? b->data + p_array.offset : nullptr;
}

void resolve_arrays() {
	resolve_array(st.vertex_array);
	resolve_array(st.normal_array);
	resolve_array(st.color_array);
	resolve_array(st.texcoord_array);
}

// Vertices array p_array can supply from its buffer.
int array_capacity(const Buffer &p_buf, const ClientArray &p_array, int p_elem_size) {
	int stride = p_array.stride ? p_array.stride : p_elem_size;
	if ((p_array.offset & 3) || (stride & 3) || (int)p_array.offset + p_elem_size > p_buf.size) {
		return 0;
	}
	return (p_buf.size - (int)p_array.offset - p_elem_size) / stride + 1;
}

// A GE-format copy of the bound buffer's arrays with at least p_needed
// vertices for a draw with p_layout; nullptr when the draw doesn't qualify
// (a colour array, arrays outside the buffer, non-float data).
GeCopy *ge_copy_for(const Layout &p_layout, int p_needed) {
	const ClientArray &va = st.vertex_array;
	const ClientArray &na = st.normal_array;
	const ClientArray &ta = st.texcoord_array;
	if (!va.buffer || st.color_array.enabled || va.type != GL_FLOAT || va.size < 2 || va.size > 3) {
		return nullptr;
	}
	if (p_layout.normal && !(na.enabled && na.buffer == va.buffer && na.type == GL_FLOAT)) {
		return nullptr;
	}
	if (p_layout.tex && !(ta.enabled && ta.buffer == va.buffer && ta.type == GL_FLOAT && ta.size >= 1 && ta.size <= 4)) {
		return nullptr;
	}
	// Colourless vertices take the colour material from the material ambient
	// colour, so only ambient-and-diffuse can be matched (see below).
	if (st.lighting && st.color_material && st.color_material_mode != GL_AMBIENT_AND_DIFFUSE) {
		return nullptr;
	}
	Buffer *b = buffer_get(va.buffer);
	if (!b || !b->data || p_needed <= 0 || p_needed > MAX_VERTS_PER_DRAW) {
		return nullptr;
	}
	int capacity = array_capacity(*b, va, va.size * 4);
	if (p_layout.normal) {
		int n = array_capacity(*b, na, 12);
		capacity = n < capacity ? n : capacity;
	}
	if (p_layout.tex) {
		int n = array_capacity(*b, ta, ta.size * 4);
		capacity = n < capacity ? n : capacity;
	}
	if (p_needed > capacity) {
		return nullptr;
	}

	GeCopy *c = nullptr;
	for (int i = 0; i < GE_COPIES && !c; i++) {
		GeCopy &k = b->copies[i];
		if (k.data && k.tex == p_layout.tex && k.normal == p_layout.normal && k.v_offset == va.offset && k.v_stride == va.stride && k.v_size == va.size &&
				(!k.normal || (k.n_offset == na.offset && k.n_stride == na.stride)) &&
				(!k.tex || (k.t_offset == ta.offset && k.t_stride == ta.stride && k.t_size == ta.size))) {
			c = &k;
		}
	}
	if (c && c->count >= p_needed) {
		return c;
	}
	if (!c) {
		c = &b->copies[b->next_copy];
		b->next_copy = (b->next_copy + 1) % GE_COPIES;
	}
	copy_free(*c);

	int stride = (p_layout.tex ? 8 : 0) + (p_layout.normal ? 12 : 0) + 12;
	unsigned int bytes = cache_lines((unsigned int)(stride * p_needed));
	unsigned char *data = (unsigned char *)memalign(64, bytes);
	if (!data) {
		return nullptr;
	}
	unsigned int c0 = sceKernelGetSystemTimeLow();
	for (int i = 0; i < p_needed; i++) {
		float *f = (float *)(data + (size_t)i * stride);
		if (p_layout.tex) {
			const float *s = (const float *)array_element(ta, i, ta.size * 4);
			f[0] = s[0];
			f[1] = ta.size > 1 ? s[1] : 0.0f;
			f += 2;
		}
		if (p_layout.normal) {
			const float *s = (const float *)array_element(na, i, 12);
			f[0] = s[0];
			f[1] = s[1];
			f[2] = s[2];
			f += 3;
		}
		const float *s = (const float *)array_element(va, i, va.size * 4);
		f[0] = s[0];
		f[1] = s[1];
		f[2] = va.size > 2 ? s[2] : 0.0f;
	}
	sceKernelDcacheWritebackRange(data, bytes);
	frame_stats.convert_us += sceKernelGetSystemTimeLow() - c0;
	frame_stats.vertices += p_needed;

	c->data = data;
	c->count = p_needed;
	c->stride = stride;
	c->vtype = GU_VERTEX_32BITF | GU_TRANSFORM_3D | (p_layout.tex ? GU_TEXTURE_32BITF : 0) | (p_layout.normal ? GU_NORMAL_32BITF : 0);
	c->tex = p_layout.tex;
	c->normal = p_layout.normal;
	c->v_offset = va.offset;
	c->v_stride = va.stride;
	c->v_size = va.size;
	c->n_offset = na.offset;
	c->n_stride = na.stride;
	c->t_offset = ta.offset;
	c->t_stride = ta.stride;
	c->t_size = ta.size;
	copy_bytes += (unsigned int)(stride * p_needed);
	return c;
}

// Where a draw's vertices come from on the GE: a buffer's contents directly
// or a GE copy of them.
struct GeSource {
	const unsigned char *data = nullptr; // vertex 0
	int stride = 0;
	int vtype = 0;
	unsigned int *used_serial = nullptr; // marked when the GE reads it
};

// Buffers interleaved in the GE's own order (UV, normal, position as
// floats; GLFF lays out its vertex buffers that way) are drawn straight from
// their contents, without a copy. The bytes before the position in each
// vertex say which of UV (8) and normal (12) it holds; the arrays the draw
// reads must be those.
bool direct_source(const Layout &p_layout, int p_needed, GeSource &r_source) {
	const ClientArray &va = st.vertex_array;
	const ClientArray &na = st.normal_array;
	const ClientArray &ta = st.texcoord_array;
	if (!va.buffer || st.color_array.enabled || va.type != GL_FLOAT || va.size != 3 || va.stride < 12 || p_needed <= 0) {
		return false;
	}
	if (st.lighting && st.color_material && st.color_material_mode != GL_AMBIENT_AND_DIFFUSE) {
		return false; // see ge_copy_for()
	}
	int stride = va.stride;
	int lead = stride - 12;
	bool has_tex = lead == 8 || lead == 20;
	bool has_normal = lead == 12 || lead == 20;
	if ((lead != 0 && !has_tex && !has_normal) || va.offset < (uintptr_t)lead) {
		return false;
	}
	uintptr_t base = va.offset - lead;
	if ((base & 3) || (stride & 3)) {
		return false;
	}
	if (p_layout.tex && !(has_tex && ta.enabled && ta.buffer == va.buffer && ta.type == GL_FLOAT && ta.size == 2 && ta.stride == stride && ta.offset == base)) {
		return false;
	}
	if (p_layout.normal && !(has_normal && na.enabled && na.buffer == va.buffer && na.type == GL_FLOAT && na.stride == stride && na.offset == base + (has_tex ? 8 : 0))) {
		return false;
	}
	Buffer *b = buffer_get(va.buffer);
	if (!b || !b->data || base + (uintptr_t)stride * (uintptr_t)p_needed > (uintptr_t)b->size) {
		return false;
	}
	r_source.data = b->data + base;
	r_source.stride = stride;
	r_source.vtype = GU_VERTEX_32BITF | GU_TRANSFORM_3D | (has_tex ? GU_TEXTURE_32BITF : 0) | (has_normal ? GU_NORMAL_32BITF : 0);
	r_source.used_serial = &b->used_serial;
	return true;
}

bool ge_source_for(const Layout &p_layout, int p_needed, GeSource &r_source) {
	if (direct_source(p_layout, p_needed, r_source)) {
		return true;
	}
	GeCopy *c = ge_copy_for(p_layout, p_needed);
	if (!c) {
		return false;
	}
	r_source.data = c->data;
	r_source.stride = c->stride;
	r_source.vtype = c->vtype;
	r_source.used_serial = &c->used_serial;
	return true;
}

// A vertex without a colour gets the material ambient colour, unlit or as
// the colour material's source when lit: set it to the draw's colour where
// GL would use the current colour.
void apply_constant_color(unsigned int p_color) {
	if (!st.lighting || st.color_material) {
		sceGuMaterial(GU_AMBIENT, p_color);
	}
}

void draw_from_source(GLenum p_mode, const GeSource &p_source, unsigned int p_color, int p_index_type, int p_count, const void *p_indices, int p_first) {
	unsigned int c0 = sceKernelGetSystemTimeLow();
	if (!frame_first_draw_us) {
		frame_first_draw_us = c0 | 1;
	}
	apply_constant_color(p_color);
	*p_source.used_serial = list_serial;
	sceGuDrawArray(gu_primitive(p_mode), p_source.vtype | p_index_type, p_count, p_indices, p_source.data + (size_t)p_first * p_source.stride);
	frame_stats.draws++;
	frame_stats.cached_draws++;
}

bool draw_cached_arrays(GLenum p_mode, const Layout &p_layout, unsigned int p_color, int p_first, int p_count) {
	if (p_mode == GL_QUADS || p_mode == GL_LINE_LOOP || p_count > MAX_VERTS_PER_DRAW) {
		return false;
	}
	GeSource source;
	if (!ge_source_for(p_layout, p_first + p_count, source)) {
		return false;
	}
	draw_from_source(p_mode, source, p_color, 0, p_count, nullptr, p_first);
	return true;
}

// p_hi: the largest index. Indices in a buffer go to the GE as they are;
// others are copied into the display list as 16-bit.
bool draw_cached_elements(GLenum p_mode, const Layout &p_layout, unsigned int p_color, int p_count, GLenum p_type, const void *p_indices, unsigned int p_hi) {
	if (p_mode == GL_QUADS || p_mode == GL_LINE_LOOP || p_count > MAX_VERTS_PER_DRAW || p_hi >= MAX_VERTS_PER_DRAW) {
		return false;
	}
	GeSource source;
	if (!ge_source_for(p_layout, (int)p_hi + 1, source)) {
		return false;
	}
	Buffer *eb = buffer_get(st.element_buffer);
	if (eb && p_type == GL_UNSIGNED_SHORT && !((uintptr_t)p_indices & 1)) {
		eb->used_serial = list_serial;
		draw_from_source(p_mode, source, p_color, GU_INDEX_16BIT, p_count, p_indices, 0);
		return true;
	}
	if (eb && p_type == GL_UNSIGNED_BYTE) {
		eb->used_serial = list_serial;
		draw_from_source(p_mode, source, p_color, GU_INDEX_8BIT, p_count, p_indices, 0);
		return true;
	}
	uint16_t *idx = (uint16_t *)list_alloc((p_count * 2 + 3) & ~3);
	if (!idx) {
		return false;
	}
	for (int i = 0; i < p_count; i++) {
		idx[i] = (uint16_t)(p_type == GL_UNSIGNED_SHORT ? ((const uint16_t *)p_indices)[i] : (p_type == GL_UNSIGNED_INT ? ((const uint32_t *)p_indices)[i] : ((const uint8_t *)p_indices)[i]));
	}
	draw_from_source(p_mode, source, p_color, GU_INDEX_16BIT, p_count, idx, 0);
	return true;
}

void draw_arrays_internal(GLenum p_mode, int p_first, int p_count) {
	if (p_count <= 0) {
		return;
	}
	resolve_arrays();
	Layout layout;
	unsigned int color;
	if (!prepare_draw(p_mode, layout, color)) {
		return;
	}
	if (draw_cached_arrays(p_mode, layout, color, p_first, p_count)) {
		return;
	}

	if (p_mode == GL_QUADS || p_mode == GL_LINE_LOOP) {
		if (p_count > MAX_VERTS_PER_DRAW) {
			set_error(GL_INVALID_VALUE);
			return;
		}
		uint16_t *seq = scratch_indices(p_count + expanded_count(p_mode, p_count));
		if (!seq) {
			set_error(GL_OUT_OF_MEMORY);
			return;
		}
		for (int i = 0; i < p_count; i++) {
			seq[i] = (uint16_t)i;
		}
		uint16_t *out = seq + p_count;
		int n = expand_indices(p_mode, seq, p_count, out);
		submit(p_mode, layout, color, p_first, p_count, out, n);
		return;
	}

	// Long lists split cleanly; strips and fans can't.
	int chunk = MAX_VERTS_PER_DRAW;
	if (p_mode == GL_TRIANGLES) {
		chunk = MAX_VERTS_PER_DRAW / 3 * 3;
	} else if (p_mode == GL_LINES) {
		chunk = MAX_VERTS_PER_DRAW / 2 * 2;
	} else if (p_mode != GL_POINTS && p_count > MAX_VERTS_PER_DRAW) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	for (int done = 0; done < p_count; done += chunk) {
		int n = p_count - done < chunk ? p_count - done : chunk;
		submit(p_mode, layout, color, p_first + done, n, nullptr, 0);
	}
}

void draw_elements_internal(GLenum p_mode, int p_count, GLenum p_type, const void *p_indices) {
	if (st.element_buffer) {
		// An offset into the bound element buffer.
		Buffer *eb = buffer_get(st.element_buffer);
		if (!eb || !eb->data || (uintptr_t)p_indices >= (uintptr_t)eb->size) {
			set_error(GL_INVALID_OPERATION);
			return;
		}
		p_indices = eb->data + (uintptr_t)p_indices;
	}
	if (p_count <= 0 || !p_indices) {
		return;
	}
	resolve_arrays();
	if (p_type != GL_UNSIGNED_SHORT && p_type != GL_UNSIGNED_INT && p_type != GL_UNSIGNED_BYTE) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	Layout layout;
	unsigned int color;
	if (!prepare_draw(p_mode, layout, color)) {
		return;
	}

	unsigned int lo = 0xffffffffu;
	unsigned int hi = 0;
	for (int i = 0; i < p_count; i++) {
		unsigned int v = p_type == GL_UNSIGNED_SHORT ? ((const uint16_t *)p_indices)[i] : (p_type == GL_UNSIGNED_INT ? ((const uint32_t *)p_indices)[i] : ((const uint8_t *)p_indices)[i]);
		lo = v < lo ? v : lo;
		hi = v > hi ? v : hi;
	}
	unsigned int range = hi - lo + 1;

	if (draw_cached_elements(p_mode, layout, color, p_count, p_type, p_indices, hi)) {
		return;
	}

	if (range <= MAX_VERTS_PER_DRAW && p_count <= MAX_VERTS_PER_DRAW) {
		int total = expanded_count(p_mode, p_count);
		uint16_t *rebased = scratch_indices(p_count + total);
		if (!rebased) {
			set_error(GL_OUT_OF_MEMORY);
			return;
		}
		for (int i = 0; i < p_count; i++) {
			unsigned int v = p_type == GL_UNSIGNED_SHORT ? ((const uint16_t *)p_indices)[i] : (p_type == GL_UNSIGNED_INT ? ((const uint32_t *)p_indices)[i] : ((const uint8_t *)p_indices)[i]);
			rebased[i] = (uint16_t)(v - lo);
		}
		uint16_t *out = rebased + p_count;
		int n = expand_indices(p_mode, rebased, p_count, out);
		submit(p_mode, layout, color, (int)lo, (int)range, out, n);
		return;
	}

	// Too big for 16-bit indices: only plain triangle lists, de-indexed in chunks.
	if (p_mode != GL_TRIANGLES) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	const int chunk = MAX_VERTS_PER_DRAW / 3 * 3;
	for (int done = 0; done < p_count; done += chunk) {
		int n = p_count - done < chunk ? p_count - done : chunk;
		unsigned char *verts = (unsigned char *)list_alloc(layout.stride * n);
		if (!verts) {
			set_error(GL_OUT_OF_MEMORY);
			return;
		}
		unsigned int c0 = sceKernelGetSystemTimeLow();
		if (!frame_first_draw_us) {
			frame_first_draw_us = c0 | 1;
		}
		for (int i = 0; i < n; i++) {
			int k = done + i;
			unsigned int v = p_type == GL_UNSIGNED_SHORT ? ((const uint16_t *)p_indices)[k] : (p_type == GL_UNSIGNED_INT ? ((const uint32_t *)p_indices)[k] : ((const uint8_t *)p_indices)[k]);
			emit_vertex(verts + (size_t)i * layout.stride, layout, (int)v, color);
		}
		frame_stats.convert_us += sceKernelGetSystemTimeLow() - c0;
		sceGuDrawArray(GU_TRIANGLES, layout.vtype, n, nullptr, verts);
		frame_stats.draws++;
		frame_stats.vertices += n;
	}
}

/* Immediate mode (glBegin/glEnd) */

struct ImmVertex {
	float pos[3];
	float uv[2];
	float normal[3];
	unsigned char color[4];
};

ImmVertex *imm = nullptr;
int imm_count = 0;
int imm_capacity = 0;

void imm_push(float p_x, float p_y, float p_z) {
	if (imm_count == imm_capacity) {
		int n = imm_capacity ? imm_capacity * 2 : 64;
		ImmVertex *nv = (ImmVertex *)realloc(imm, sizeof(ImmVertex) * n);
		if (!nv) {
			set_error(GL_OUT_OF_MEMORY);
			return;
		}
		imm = nv;
		imm_capacity = n;
	}
	ImmVertex &v = imm[imm_count++];
	v.pos[0] = p_x;
	v.pos[1] = p_y;
	v.pos[2] = p_z;
	v.uv[0] = st.texcoord[0];
	v.uv[1] = st.texcoord[1];
	memcpy(v.normal, st.normal, sizeof(v.normal));
	unsigned int c = pack_color(st.color);
	memcpy(v.color, &c, 4);
}

/* Matrix stack access */

Mat4 &current_matrix() {
	switch (st.matrix_mode) {
		case GL_PROJECTION:
			return st.projection[st.projection_depth];
		case GL_TEXTURE:
			return st.texture[st.texture_depth];
		default:
			return st.modelview[st.modelview_depth];
	}
}

void matrix_changed() {
	if (st.matrix_mode == GL_TEXTURE) {
		st.texture_dirty = true;
	} else {
		st.matrices_dirty = true;
	}
}

void reset_state() {
	st = State();
	for (int i = 0; i < MODELVIEW_STACK; i++) {
		mat_identity(st.modelview[i]);
	}
	for (int i = 0; i < PROJECTION_STACK; i++) {
		mat_identity(st.projection[i]);
	}
	for (int i = 0; i < TEXTURE_STACK; i++) {
		mat_identity(st.texture[i]);
	}
	// GL defaults: light 0 is white, the others black.
	for (int c = 0; c < 3; c++) {
		st.lights[0].diffuse[c] = 1.0f;
		st.lights[0].specular[c] = 1.0f;
	}
}

} // namespace

extern "C" {

/* PSP side */

void gl_gu_init(unsigned int p_list_size) {
	reset_state();
	display_list_size = p_list_size;
	display_list = memalign(64, p_list_size);

	sceGuInit();
	sceGuStart(GU_DIRECT, display_list);
	sceGuDrawBuffer(GU_PSM_8888, (void *)VRAM_FB0, BUF_W);
	sceGuDispBuffer(SCR_W, SCR_H, (void *)VRAM_FB1, BUF_W);
	sceGuDepthBuffer((void *)VRAM_ZB, BUF_W);
	sceGuOffset(2048 - SCR_W / 2, 2048 - SCR_H / 2);
	sceGuViewport(2048, 2048, SCR_W, SCR_H);
	sceGuDepthRange(65535, 0);
	sceGuDepthOffset(0);
	sceGuScissor(0, 0, SCR_W, SCR_H);
	sceGuDisable(GU_SCISSOR_TEST);
	sceGuEnable(GU_CLIP_PLANES);
	sceGuShadeModel(GU_SMOOTH);

	// GL defaults.
	sceGuDisable(GU_DEPTH_TEST);
	sceGuDepthFunc(gu_depth_func(GL_LESS));
	sceGuDepthMask(0);
	sceGuDisable(GU_ALPHA_TEST);
	sceGuAlphaFunc(GU_ALWAYS, 0, 0xff);
	sceGuDisable(GU_BLEND);
	apply_blend();
	sceGuDisable(GU_CULL_FACE);
	sceGuFrontFace(GU_CW);
	sceGuDisable(GU_STENCIL_TEST);
	sceGuStencilFunc(GU_ALWAYS, 0, 0xff);
	sceGuStencilOp(GU_KEEP, GU_KEEP, GU_KEEP);
	sceGuDisable(GU_FOG);
	sceGuDisable(GU_LIGHTING);
	for (int i = 0; i < GE_LIGHTS; i++) {
		sceGuDisable(GU_LIGHT0 + i);
	}
	sceGuLightMode(GU_SINGLE_COLOR);
	sceGuDisable(GU_TEXTURE_2D);
	sceGuTexMapMode(GU_TEXTURE_COORDS, 0, 0);
	sceGuTexScale(1.0f, 1.0f);
	sceGuTexOffset(0.0f, 0.0f);
	sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
	sceGuPixelMask(0);
	sceGuDisable(GU_DITHER);

	ScePspFMatrix4 identity;
	Mat4 id;
	mat_identity(id);
	to_gu_matrix(identity, id);
	sceGuSetMatrix(GU_PROJECTION, &identity);
	sceGuSetMatrix(GU_VIEW, &identity);
	sceGuSetMatrix(GU_MODEL, &identity);
	sceGuSetMatrix(GU_TEXTURE, &identity);

	sceGuClearColor(0xff000000);
	sceGuClearDepth(0);
	sceGuClearStencil(0);
	sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT | GU_STENCIL_BUFFER_BIT);

	sceGuFinish();
	sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	sceDisplayWaitVblankStart();
	sceGuDisplay(GU_TRUE);

	draw_buffer_vram = VRAM_FB0;
	disp_buffer_vram = VRAM_FB1;
	pending_buffer_vram = NO_BUFFER;
	gu_ready = true;
	sceGuStart(GU_DIRECT, display_list);
}

void gl_gu_swap_buffers(int p_vsync) {
	if (!gu_ready) {
		return;
	}
	frame_stats.list_bytes += sceGuCheckList();
	sceGuFinish();
	unsigned int t0 = sceKernelGetSystemTimeLow();
	frame_stats.render_us = frame_first_draw_us ? t0 - frame_first_draw_us : 0;
	frame_first_draw_us = 0;
	sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	unsigned int t1 = sceKernelGetSystemTimeLow();

	// The queued frame is on screen once a vblank has passed since.
	if (pending_buffer_vram != NO_BUFFER && sceDisplayGetVcount() != pending_vcount) {
		disp_buffer_vram = pending_buffer_vram;
		pending_buffer_vram = NO_BUFFER;
	}
	// With vsync, don't run ahead of the display: if the last frame hasn't
	// been shown yet, wait for it (a frame faster than a vblank interval).
	if (p_vsync && pending_buffer_vram != NO_BUFFER) {
		sceDisplayWaitVblankStart();
		disp_buffer_vram = pending_buffer_vram;
		pending_buffer_vram = NO_BUFFER;
	}
	frame_stats.ge_wait_us = t1 - t0;
	frame_stats.vblank_wait_us = sceKernelGetSystemTimeLow() - t1;
	last_frame_stats = frame_stats;
	memset(&frame_stats, 0, sizeof(frame_stats));

	// Queue this frame for the next vblank. A queued frame not shown yet
	// (vsync off) is replaced and its buffer becomes free.
	unsigned int v0 = sceDisplayGetVcount();
	sceDisplaySetFrameBuf((void *)(VRAM_BASE + draw_buffer_vram), BUF_W, PSP_DISPLAY_PIXEL_FORMAT_8888, PSP_DISPLAY_SETBUF_NEXTFRAME);
	pending_buffer_vram = draw_buffer_vram;
	pending_vcount = sceDisplayGetVcount();
	if (pending_vcount != v0) {
		// A vblank around the call: which buffer it latched is unknown.
		// After the next one, this frame is on screen for certain.
		sceDisplayWaitVblankStart();
		disp_buffer_vram = pending_buffer_vram;
		pending_buffer_vram = NO_BUFFER;
	}

	// Draw next into the buffer neither shown nor queued.
	const unsigned int buffers[3] = { VRAM_FB0, VRAM_FB1, VRAM_FB2 };
	for (int i = 0; i < 3; i++) {
		if (buffers[i] != disp_buffer_vram && buffers[i] != pending_buffer_vram && buffers[i] != draw_buffer_vram) {
			draw_buffer_vram = buffers[i];
			break;
		}
	}
	list_serial++;
	sceGuStart(GU_DIRECT, display_list);
	// sceGuDrawBuffer (not ...List) updates libgu's state, which sceGuStart()
	// sends again on every list restart.
	sceGuDrawBuffer(GU_PSM_8888, (void *)draw_buffer_vram, BUF_W);
}

void gl_gu_get_frame_stats(GLGUFrameStats *r_stats) {
	*r_stats = last_frame_stats;
}

void gl_gu_shutdown(void) {
	if (!gu_ready) {
		return;
	}
	sceGuFinish();
	sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
	sceGuTerm();
	gu_ready = false;
	for (int i = 0; i < texture_capacity; i++) {
		texture_free_all(textures[i]);
	}
	delete[] textures;
	textures = nullptr;
	texture_capacity = 0;
	for (int i = 0; i < buffer_capacity; i++) {
		buffer_free_contents(buffers[i]);
	}
	delete[] buffers;
	buffers = nullptr;
	buffer_capacity = 0;
	free(display_list);
	display_list = nullptr;
	free(index_scratch);
	index_scratch = nullptr;
	index_scratch_size = 0;
	free(imm);
	imm = nullptr;
	imm_capacity = imm_count = 0;
}

/* Context */

const GLubyte *glGetString(GLenum name) {
	switch (name) {
		case GL_VENDOR:
			return (const GLubyte *)gl_vendor;
		case GL_RENDERER:
			return (const GLubyte *)gl_renderer;
		case GL_VERSION:
			return (const GLubyte *)gl_version;
		case GL_EXTENSIONS:
			return (const GLubyte *)gl_extensions;
		default:
			set_error(GL_INVALID_ENUM);
			return nullptr;
	}
}

GLenum glGetError(void) {
	GLenum e = st.error;
	st.error = GL_NO_ERROR;
	return e;
}

void glGetIntegerv(GLenum pname, GLint *data) {
	if (!data) {
		return;
	}
	switch (pname) {
		case GL_VIEWPORT:
			memcpy(data, st.viewport, sizeof(st.viewport));
			break;
		case GL_MAX_TEXTURE_SIZE:
			data[0] = MAX_TEX_SIZE;
			break;
		case GL_MAX_TEXTURE_UNITS:
			data[0] = 1;
			break;
		case GL_MAX_LIGHTS:
			data[0] = GE_LIGHTS;
			break;
		case GL_STENCIL_BITS:
			data[0] = 8;
			break;
		case GL_ALPHA_BITS:
			// Alpha is the stencil buffer: clears and stencil ops write it,
			// draws don't. 0 tells GLFF not to trust it (it rebuilds a
			// viewport's alpha before copying it, see apply_alpha_write()).
			data[0] = 0;
			break;
		case GL_DEPTH_BITS:
			data[0] = 16;
			break;
		case 0x9047: // GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX, in KB
			data[0] = 2048;
			break;
		default:
			// Unknown or vendor queries (memory info...): leave untouched.
			set_error(GL_INVALID_ENUM);
			break;
	}
}

void glGetFloatv(GLenum pname, GLfloat *data) {
	if (!data) {
		return;
	}
	switch (pname) {
		case GL_MODELVIEW_MATRIX:
			memcpy(data, st.modelview[st.modelview_depth].m, 16 * sizeof(float));
			break;
		case GL_PROJECTION_MATRIX:
			memcpy(data, st.projection[st.projection_depth].m, 16 * sizeof(float));
			break;
		case GL_TEXTURE_MATRIX:
			memcpy(data, st.texture[st.texture_depth].m, 16 * sizeof(float));
			break;
		default:
			set_error(GL_INVALID_ENUM);
			break;
	}
}

void glHint(GLenum target, GLenum mode) {
}

void glFinish(void) {
	if (gu_ready) {
		list_restart();
	}
}

void glPixelStorei(GLenum pname, GLint param) {
	if (pname == GL_UNPACK_ALIGNMENT) {
		st.unpack_alignment = param;
	} else if (pname == GL_PACK_ALIGNMENT) {
		st.pack_alignment = param;
	}
}

/* State */

static void set_cap(GLenum cap, bool p_on) {
	switch (cap) {
		case GL_DEPTH_TEST:
			p_on ? sceGuEnable(GU_DEPTH_TEST) : sceGuDisable(GU_DEPTH_TEST);
			break;
		case GL_ALPHA_TEST:
			p_on ? sceGuEnable(GU_ALPHA_TEST) : sceGuDisable(GU_ALPHA_TEST);
			break;
		case GL_BLEND:
			st.blend = p_on;
			p_on ? sceGuEnable(GU_BLEND) : sceGuDisable(GU_BLEND);
			break;
		case GL_CULL_FACE:
			st.cull = p_on;
			apply_cull();
			break;
		case GL_SCISSOR_TEST:
			p_on ? sceGuEnable(GU_SCISSOR_TEST) : sceGuDisable(GU_SCISSOR_TEST);
			break;
		case GL_STENCIL_TEST:
			if (st.alpha_write) { // back to GL's stencil; re-applied per draw
				sceGuStencilFunc(st.stencil_func, st.stencil_ref, st.stencil_mask);
				sceGuStencilOp(st.stencil_ops[0], st.stencil_ops[1], st.stencil_ops[2]);
				st.alpha_write = false;
			}
			st.stencil_test = p_on;
			p_on ? sceGuEnable(GU_STENCIL_TEST) : sceGuDisable(GU_STENCIL_TEST);
			break;
		case GL_FOG:
			if (p_on) {
				apply_fog_params();
				sceGuEnable(GU_FOG);
			} else {
				sceGuDisable(GU_FOG);
			}
			break;
		case GL_LIGHTING:
			st.lighting = p_on;
			st.lighting_dirty = true;
			p_on ? sceGuEnable(GU_LIGHTING) : sceGuDisable(GU_LIGHTING);
			break;
		case GL_COLOR_MATERIAL:
			st.color_material = p_on;
			st.lighting_dirty = true;
			break;
		case GL_TEXTURE_2D:
			if (st.active_unit == 0) {
				st.texture_2d = p_on;
			}
			break;
		case GL_TEXTURE_GEN_S:
		case GL_TEXTURE_GEN_T:
		case GL_TEXTURE_GEN_R:
		case GL_TEXTURE_GEN_Q:
			if (st.active_unit == 0) {
				st.texgen[cap - GL_TEXTURE_GEN_S].enabled = p_on;
				st.texture_dirty = true;
			}
			break;
		case GL_POLYGON_OFFSET_FILL:
			st.polygon_offset_fill = p_on;
			apply_depth_offset();
			break;
		case GL_NORMALIZE:
		case GL_TEXTURE_CUBE_MAP:
		case GL_DITHER:
			break; // the GE normalizes for lighting; no cube maps
		default:
			if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + GL_LIGHT_COUNT) {
				st.lights[cap - GL_LIGHT0].enabled = p_on;
				st.lighting_dirty = true;
			}
			break;
	}
}

void glEnable(GLenum cap) {
	set_cap(cap, true);
}

void glDisable(GLenum cap) {
	set_cap(cap, false);
}

static ClientArray *client_array(GLenum p_array) {
	switch (p_array) {
		case GL_VERTEX_ARRAY:
			return &st.vertex_array;
		case GL_COLOR_ARRAY:
			return &st.color_array;
		case GL_NORMAL_ARRAY:
			return &st.normal_array;
		case GL_TEXTURE_COORD_ARRAY:
			return st.client_active_unit == 0 ? &st.texcoord_array : nullptr;
		default:
			return nullptr;
	}
}

void glEnableClientState(GLenum array) {
	ClientArray *a = client_array(array);
	if (a) {
		a->enabled = true;
	}
}

void glDisableClientState(GLenum array) {
	ClientArray *a = client_array(array);
	if (a) {
		a->enabled = false;
	}
}

void glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
	st.viewport[0] = x;
	st.viewport[1] = y;
	st.viewport[2] = width;
	st.viewport[3] = height;
	apply_viewport();
}

void glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
	st.scissor[0] = x;
	st.scissor[1] = y;
	st.scissor[2] = width;
	st.scissor[3] = height;
	apply_scissor();
}

void glClear(GLbitfield mask) {
	if (!gu_ready) {
		return;
	}
	int flags = 0;
	if (mask & GL_COLOR_BUFFER_BIT) {
		flags |= GU_COLOR_BUFFER_BIT;
		sceGuClearColor(pack_color(st.clear_color));
	}
	if (mask & GL_DEPTH_BUFFER_BIT) {
		flags |= GU_DEPTH_BUFFER_BIT;
		sceGuClearDepth(0); // GL's 1.0 (far)
	}
	if (mask & GL_STENCIL_BUFFER_BIT) {
		flags |= GU_STENCIL_BUFFER_BIT;
		sceGuClearStencil(0);
	} else if (mask & GL_COLOR_BUFFER_BIT) {
		// Alpha and stencil share the same bits; a colour clear sets alpha.
		flags |= GU_STENCIL_BUFFER_BIT;
		sceGuClearStencil(clamp_byte(st.clear_color[3]));
	}
	sceGuClear(flags);
}

void glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha) {
	st.clear_color[0] = red;
	st.clear_color[1] = green;
	st.clear_color[2] = blue;
	st.clear_color[3] = alpha;
}

void glColorMask(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha) {
	// Set bits are protected.
	unsigned int mask = (red ? 0 : 0x000000ffu) | (green ? 0 : 0x0000ff00u) | (blue ? 0 : 0x00ff0000u) | (alpha ? 0 : 0xff000000u);
	sceGuPixelMask(mask);
	st.mask_rgb = red || green || blue;
	st.mask_alpha = alpha;
}


void glDepthMask(GLboolean flag) {
	sceGuDepthMask(flag ? 0 : 1);
}

void glDepthFunc(GLenum func) {
	st.depth_func = func;
	sceGuDepthFunc(gu_depth_func(func));
}

void glAlphaFunc(GLenum func, GLfloat ref) {
	sceGuAlphaFunc(gu_compare_func(func), (int)clamp_byte(ref), 0xff);
}

void glBlendFunc(GLenum sfactor, GLenum dfactor) {
	st.blend_src = sfactor;
	st.blend_dst = dfactor;
	apply_blend();
}

void glBlendEquation(GLenum mode) {
	st.blend_equation = mode;
	apply_blend();
}

void glBlendEquationEXT(GLenum mode) {
	glBlendEquation(mode);
}

void glBlendFuncSeparate(GLenum sfactorRGB, GLenum dfactorRGB, GLenum sfactorAlpha, GLenum dfactorAlpha) {
	glBlendFunc(sfactorRGB, dfactorRGB); // the GE has one blend for colour and alpha
}

void glBlendFuncSeparateEXT(GLenum sfactorRGB, GLenum dfactorRGB, GLenum sfactorAlpha, GLenum dfactorAlpha) {
	glBlendFunc(sfactorRGB, dfactorRGB);
}

void glCullFace(GLenum mode) {
	st.cull_mode = mode;
	apply_cull();
}

void glFrontFace(GLenum mode) {
	st.front_face = mode;
	apply_cull();
}

void glPolygonOffset(GLfloat factor, GLfloat units) {
	st.polygon_offset_factor = factor;
	st.polygon_offset_units = units;
	apply_depth_offset();
}

void glStencilFunc(GLenum func, GLint ref, GLuint mask) {
	st.stencil_func = gu_compare_func(func);
	st.stencil_ref = ref & 0xff;
	st.stencil_mask = mask & 0xff;
	if (!st.alpha_write) {
		sceGuStencilFunc(st.stencil_func, st.stencil_ref, st.stencil_mask);
	}
}

void glStencilOp(GLenum fail, GLenum zfail, GLenum zpass) {
	st.stencil_ops[0] = gu_stencil_op(fail);
	st.stencil_ops[1] = gu_stencil_op(zfail);
	st.stencil_ops[2] = gu_stencil_op(zpass);
	if (!st.alpha_write) {
		sceGuStencilOp(st.stencil_ops[0], st.stencil_ops[1], st.stencil_ops[2]);
	}
}

void glLineWidth(GLfloat width) {
}

void glPointSize(GLfloat size) {
}

void glDrawBuffer(GLenum buf) {
}

void glReadBuffer(GLenum src) {
	st.read_buffer = src;
}

/* Matrices */

void glMatrixMode(GLenum mode) {
	st.matrix_mode = mode;
}

void glLoadIdentity(void) {
	mat_identity(current_matrix());
	matrix_changed();
}

void glLoadMatrixf(const GLfloat *m) {
	memcpy(current_matrix().m, m, 16 * sizeof(float));
	matrix_changed();
}

void glMultMatrixf(const GLfloat *m) {
	Mat4 b;
	memcpy(b.m, m, sizeof(b.m));
	Mat4 &c = current_matrix();
	mat_mul(c, c, b);
	matrix_changed();
}

void glPushMatrix(void) {
	int *depth;
	int max;
	Mat4 *stack;
	switch (st.matrix_mode) {
		case GL_PROJECTION:
			depth = &st.projection_depth;
			max = PROJECTION_STACK;
			stack = st.projection;
			break;
		case GL_TEXTURE:
			depth = &st.texture_depth;
			max = TEXTURE_STACK;
			stack = st.texture;
			break;
		default:
			depth = &st.modelview_depth;
			max = MODELVIEW_STACK;
			stack = st.modelview;
			break;
	}
	if (*depth + 1 >= max) {
		set_error(GL_INVALID_OPERATION); // GL_STACK_OVERFLOW
		return;
	}
	stack[*depth + 1] = stack[*depth];
	(*depth)++;
}

void glPopMatrix(void) {
	int *depth;
	switch (st.matrix_mode) {
		case GL_PROJECTION:
			depth = &st.projection_depth;
			break;
		case GL_TEXTURE:
			depth = &st.texture_depth;
			break;
		default:
			depth = &st.modelview_depth;
			break;
	}
	if (*depth == 0) {
		set_error(GL_INVALID_OPERATION); // GL_STACK_UNDERFLOW
		return;
	}
	(*depth)--;
	matrix_changed();
}

void glTranslatef(GLfloat x, GLfloat y, GLfloat z) {
	Mat4 t;
	mat_identity(t);
	t.m[12] = x;
	t.m[13] = y;
	t.m[14] = z;
	Mat4 &c = current_matrix();
	mat_mul(c, c, t);
	matrix_changed();
}

void glScalef(GLfloat x, GLfloat y, GLfloat z) {
	Mat4 s;
	mat_identity(s);
	s.m[0] = x;
	s.m[5] = y;
	s.m[10] = z;
	Mat4 &c = current_matrix();
	mat_mul(c, c, s);
	matrix_changed();
}

void glOrtho(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble zNear, GLdouble zFar) {
	Mat4 o;
	mat_identity(o);
	o.m[0] = (float)(2.0 / (right - left));
	o.m[5] = (float)(2.0 / (top - bottom));
	o.m[10] = (float)(-2.0 / (zFar - zNear));
	o.m[12] = (float)(-(right + left) / (right - left));
	o.m[13] = (float)(-(top + bottom) / (top - bottom));
	o.m[14] = (float)(-(zFar + zNear) / (zFar - zNear));
	Mat4 &c = current_matrix();
	mat_mul(c, c, o);
	matrix_changed();
}

/* Lighting, material, fog */

void glColor4f(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha) {
	st.color[0] = red;
	st.color[1] = green;
	st.color[2] = blue;
	st.color[3] = alpha;
}

void glLightf(GLenum light, GLenum pname, GLfloat param) {
	if (light < GL_LIGHT0 || light >= GL_LIGHT0 + GL_LIGHT_COUNT) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	Light &l = st.lights[light - GL_LIGHT0];
	switch (pname) {
		case GL_SPOT_EXPONENT:
			l.spot_exponent = param;
			break;
		case GL_SPOT_CUTOFF:
			l.spot_cutoff = param;
			break;
		case GL_CONSTANT_ATTENUATION:
			l.attenuation[0] = param;
			break;
		case GL_LINEAR_ATTENUATION:
			l.attenuation[1] = param;
			break;
		case GL_QUADRATIC_ATTENUATION:
			l.attenuation[2] = param;
			break;
		default:
			break;
	}
	st.lighting_dirty = true;
}

void glLightfv(GLenum light, GLenum pname, const GLfloat *params) {
	if (light < GL_LIGHT0 || light >= GL_LIGHT0 + GL_LIGHT_COUNT) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	Light &l = st.lights[light - GL_LIGHT0];
	const Mat4 &mv = st.modelview[st.modelview_depth];
	switch (pname) {
		case GL_AMBIENT:
			memcpy(l.ambient, params, 4 * sizeof(float));
			break;
		case GL_DIFFUSE:
			memcpy(l.diffuse, params, 4 * sizeof(float));
			break;
		case GL_SPECULAR:
			memcpy(l.specular, params, 4 * sizeof(float));
			break;
		case GL_POSITION:
			mat_transform4(mv, params, l.position);
			break;
		case GL_SPOT_DIRECTION:
			mat_transform3_dir(mv, params, l.spot_direction);
			break;
		default:
			glLightf(light, pname, params[0]);
			break;
	}
	st.lighting_dirty = true;
}

void glLightModelfv(GLenum pname, const GLfloat *params) {
	if (pname == GL_LIGHT_MODEL_AMBIENT) {
		memcpy(st.light_model_ambient, params, 4 * sizeof(float));
		st.lighting_dirty = true;
	}
}

void glMaterialf(GLenum face, GLenum pname, GLfloat param) {
	if (pname == GL_SHININESS) {
		st.mat_shininess = param;
		st.lighting_dirty = true;
	}
}

void glMaterialfv(GLenum face, GLenum pname, const GLfloat *params) {
	switch (pname) {
		case GL_AMBIENT:
			memcpy(st.mat_ambient, params, 4 * sizeof(float));
			break;
		case GL_DIFFUSE:
			memcpy(st.mat_diffuse, params, 4 * sizeof(float));
			break;
		case GL_AMBIENT_AND_DIFFUSE:
			memcpy(st.mat_ambient, params, 4 * sizeof(float));
			memcpy(st.mat_diffuse, params, 4 * sizeof(float));
			break;
		case GL_SPECULAR:
			memcpy(st.mat_specular, params, 4 * sizeof(float));
			break;
		case GL_EMISSION:
			memcpy(st.mat_emission, params, 4 * sizeof(float));
			break;
		case GL_SHININESS:
			st.mat_shininess = params[0];
			break;
		default:
			return;
	}
	st.lighting_dirty = true;
}

void glColorMaterial(GLenum face, GLenum mode) {
	st.color_material_mode = mode;
	st.lighting_dirty = true;
}

void glFogf(GLenum pname, GLfloat param) {
	switch (pname) {
		case GL_FOG_START:
			st.fog_start = param;
			break;
		case GL_FOG_END:
			st.fog_end = param;
			break;
		case GL_FOG_DENSITY:
			st.fog_density = param;
			break;
		case GL_FOG_MODE:
			st.fog_mode = (GLenum)param;
			break;
		default:
			return; // GL_FOG_COORDINATE_SOURCE etc.
	}
	apply_fog_params();
}

void glFogi(GLenum pname, GLint param) {
	glFogf(pname, (GLfloat)param);
}

void glFogfv(GLenum pname, const GLfloat *params) {
	if (pname == GL_FOG_COLOR) {
		memcpy(st.fog_color, params, 4 * sizeof(float));
		apply_fog_params();
	} else {
		glFogf(pname, params[0]);
	}
}

/* Textures */

void glGenTextures(GLsizei n, GLuint *names) {
	int next = 1;
	for (int i = 0; i < n; i++) {
		while (next < texture_capacity && textures[next].allocated) {
			next++;
		}
		texture_ensure_capacity(next + 1);
		textures[next] = Texture();
		textures[next].allocated = true;
		names[i] = (GLuint)next;
		next++;
	}
}

void glDeleteTextures(GLsizei n, const GLuint *names) {
	for (int i = 0; i < n; i++) {
		Texture *t = texture_get(names[i]);
		if (!t) {
			continue;
		}
		texture_wait_idle(*t);
		texture_free_all(*t);
		*t = Texture();
		if (st.bound_texture == names[i]) {
			st.bound_texture = 0;
		}
		if (st.applied_texture == names[i]) {
			st.applied_texture = 0xffffffff;
		}
	}
}

void glBindTexture(GLenum target, GLuint texture) {
	if (target != GL_TEXTURE_2D || st.active_unit != 0) {
		return; // cube maps / other units aren't advertised
	}
	if (texture) {
		texture_ensure_capacity((int)texture + 1);
		textures[texture].allocated = true;
	}
	if (st.bound_texture != texture) {
		st.bound_texture = texture;
		st.texture_dirty = true;
	}
}

void glActiveTexture(GLenum texture) {
	st.active_unit = (int)(texture - GL_TEXTURE0);
}

void glClientActiveTexture(GLenum texture) {
	st.client_active_unit = (int)(texture - GL_TEXTURE0);
}

void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels) {
	Texture *t = bound_texture();
	if (target != GL_TEXTURE_2D || st.active_unit != 0 || !t) {
		return;
	}
	if (!is_pot(width) || !is_pot(height)) {
		set_error(GL_INVALID_VALUE); // NPOT isn't advertised
		return;
	}
	int psm = level == 0 ? psm_for_internal_format(internalformat) : t->psm;
	if (!texture_alloc_level(*t, level, width, height, psm)) {
		return;
	}
	texture_upload(*t, level, 0, 0, width, height, format, type, pixels);
	st.texture_dirty = true;
}

void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels) {
	Texture *t = bound_texture();
	if (target != GL_TEXTURE_2D || st.active_unit != 0 || !t || level < 0 || level >= MAX_TEX_LEVELS || !t->level_data[level]) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	texture_wait_idle(*t);
	texture_upload(*t, level, xoffset, yoffset, width, height, format, type, pixels);
	if (level == 0) {
		t->flipped = false;
	}
	st.texture_dirty = true;
}

// S3TC blocks to the GE's layout (PPSSPP GPU/Common/TextureDecoder.h): the
// colour block has its halves swapped (indices first, then the two 565
// endpoints), DXT3/5 put the alpha block after the colour block, and DXT5
// stores its two alpha endpoints after the 48 index bits.
static void dxt_block_to_ge(uint8_t *d, const uint8_t *s, int p_psm) {
	const uint8_t *color = p_psm == GU_PSM_DXT1 ? s : s + 8;
	memcpy(d, color + 4, 4);
	memcpy(d + 4, color, 4);
	if (p_psm == GU_PSM_DXT3) {
		memcpy(d + 8, s, 8);
	} else if (p_psm == GU_PSM_DXT5) {
		memcpy(d + 8, s + 2, 6);
		d[14] = s[0];
		d[15] = s[1];
	}
}

void glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLint border, GLsizei imageSize, const void *data) {
	Texture *t = bound_texture();
	if (target != GL_TEXTURE_2D || st.active_unit != 0 || !t) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	int psm = psm_for_compressed_format(internalformat);
	if (psm < 0) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	if (!is_pot(width) || !is_pot(height)) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	if (!data || (size_t)imageSize != dxt_level_size(psm, width, height)) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	if (!texture_alloc_level(*t, level, width, height, psm)) {
		return;
	}
	int block = dxt_block_bytes(psm);
	int blocks = imageSize / block;
	const uint8_t *src = (const uint8_t *)data;
	uint8_t *dst = (uint8_t *)t->level_data[level];
	for (int i = 0; i < blocks; i++) {
		dxt_block_to_ge(dst + i * block, src + i * block, psm);
	}
	sceKernelDcacheWritebackRange(dst, imageSize);
	if (level == 0) {
		t->flipped = false;
	}
	st.texture_dirty = true;
}

// One texel of a GE-layout DXT block, for glGetTexImage. Like the GE (and
// PPSSPP), DXT3/5 colour blocks also use the 3-colour mode when c0 <= c1.
static void dxt_decode_texel(const uint8_t *b, int p_psm, int x, int y, uint8_t *r_rgba) {
	uint16_t c[2] = { (uint16_t)(b[4] | (b[5] << 8)), (uint16_t)(b[6] | (b[7] << 8)) };
	int rgb[4][3];
	for (int i = 0; i < 2; i++) {
		rgb[i][0] = (c[i] >> 8) & 0xF8;
		rgb[i][1] = (c[i] >> 3) & 0xFC;
		rgb[i][2] = (c[i] << 3) & 0xF8;
	}
	bool four = c[0] > c[1];
	for (int k = 0; k < 3; k++) {
		rgb[2][k] = four ? (2 * rgb[0][k] + rgb[1][k]) / 3 : (rgb[0][k] + rgb[1][k]) / 2;
		rgb[3][k] = four ? (rgb[0][k] + 2 * rgb[1][k]) / 3 : 0;
	}
	int idx = (b[y] >> (x * 2)) & 3;
	r_rgba[0] = rgb[idx][0];
	r_rgba[1] = rgb[idx][1];
	r_rgba[2] = rgb[idx][2];
	r_rgba[3] = (p_psm == GU_PSM_DXT1 && !four && idx == 3) ? 0 : 255;
	if (p_psm == GU_PSM_DXT3) {
		int row = b[8 + y * 2] | (b[9 + y * 2] << 8);
		r_rgba[3] = ((row >> (x * 4)) & 0xF) * 17;
	} else if (p_psm == GU_PSM_DXT5) {
		uint64_t bits = 0;
		for (int i = 0; i < 6; i++) {
			bits |= (uint64_t)b[8 + i] << (8 * i);
		}
		int a0 = b[14];
		int a1 = b[15];
		int i = (int)((bits >> (12 * y + 3 * x)) & 7);
		int a;
		if (i == 0) {
			a = a0;
		} else if (i == 1) {
			a = a1;
		} else if (a0 > a1) {
			a = ((8 - i) * a0 + (i - 1) * a1) / 7;
		} else if (i < 6) {
			a = ((6 - i) * a0 + (i - 1) * a1) / 5;
		} else {
			a = i == 6 ? 0 : 255;
		}
		r_rgba[3] = (uint8_t)a;
	}
}

// GE transfer from the current draw buffer into a level; flips via the texture matrix.
static void copy_framebuffer(Texture &p_tex, int p_level, int p_dx, int p_dy, int p_x, int p_y, int p_w, int p_h) {
	int lw = p_tex.level_w[p_level];
	int lh = p_tex.level_h[p_level];
	// Clip to the framebuffer and the level.
	if (p_x < 0) {
		p_dx -= p_x;
		p_w += p_x;
		p_x = 0;
	}
	if (p_y < 0) {
		p_dy -= p_y;
		p_h += p_y;
		p_y = 0;
	}
	if (p_x + p_w > SCR_W) {
		p_w = SCR_W - p_x;
	}
	if (p_y + p_h > SCR_H) {
		p_h = SCR_H - p_y;
	}
	if (p_dx + p_w > lw) {
		p_w = lw - p_dx;
	}
	if (p_dy + p_h > lh) {
		p_h = lh - p_dy;
	}
	if (p_w <= 0 || p_h <= 0) {
		return;
	}
	if (psm_is_dxt(p_tex.psm)) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	int sy = SCR_H - p_y - p_h; // top row in GE coordinates
	void *src = (void *)(VRAM_BASE + draw_buffer_vram);

	if (p_tex.psm == GU_PSM_8888) {
		// The GE writes RAM directly: drop any cached copy of the destination
		// so a later CPU writeback can't overwrite the copied pixels.
		int stride_bytes = p_tex.level_stride[p_level] * p_tex.bpp;
		sceKernelDcacheWritebackInvalidateRange((unsigned char *)p_tex.level_data[p_level] + (size_t)p_dy * stride_bytes, (size_t)p_h * stride_bytes);
		sceGuCopyImage(GU_PSM_8888, p_x, sy, p_w, p_h, BUF_W, src, p_dx, p_dy, p_tex.level_stride[p_level], p_tex.level_data[p_level]);
		sceGuTexSync();
		sceGuTexFlush();
	} else {
		// 16-bit target: read back on the CPU.
		list_restart();
		const unsigned char *fb = (const unsigned char *)(UNCACHED | VRAM_BASE | draw_buffer_vram);
		unsigned char *dst = (unsigned char *)p_tex.level_data[p_level];
		int stride_bytes = p_tex.level_stride[p_level] * p_tex.bpp;
		for (int row = 0; row < p_h; row++) {
			const unsigned char *s = fb + ((size_t)(sy + row) * BUF_W + p_x) * 4;
			unsigned char *d = dst + (size_t)(p_dy + row) * stride_bytes + (size_t)p_dx * p_tex.bpp;
			for (int col = 0; col < p_w; col++) {
				unsigned char rgba[4] = { s[col * 4 + 0], s[col * 4 + 1], s[col * 4 + 2], 255 };
				write_texel(d + col * p_tex.bpp, p_tex.psm, rgba);
			}
		}
		sceKernelDcacheWritebackRange(dst + (size_t)p_dy * stride_bytes, (size_t)p_h * stride_bytes);
	}
	if (p_level == 0) {
		p_tex.flipped = true;
		p_tex.flip_v = (float)(2 * p_dy + p_h) / (float)lh;
	}
	st.texture_dirty = true;
}

void glCopyTexImage2D(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width, GLsizei height, GLint border) {
	Texture *t = bound_texture();
	if (target != GL_TEXTURE_2D || st.active_unit != 0 || !t || !gu_ready) {
		return;
	}
	if (!is_pot(width) || !is_pot(height)) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	int psm = level == 0 ? psm_for_internal_format((GLint)internalformat) : t->psm;
	if (!texture_alloc_level(*t, level, width, height, psm)) {
		return;
	}
	copy_framebuffer(*t, level, 0, 0, x, y, width, height);
}

void glCopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y, GLsizei width, GLsizei height) {
	Texture *t = bound_texture();
	if (target != GL_TEXTURE_2D || st.active_unit != 0 || !t || !gu_ready || level < 0 || level >= MAX_TEX_LEVELS || !t->level_data[level]) {
		return;
	}
	texture_wait_idle(*t);
	copy_framebuffer(*t, level, xoffset, yoffset, x, y, width, height);
}

void glGetTexImage(GLenum target, GLint level, GLenum format, GLenum type, void *pixels) {
	Texture *t = bound_texture();
	if (target != GL_TEXTURE_2D || !t || level < 0 || level >= MAX_TEX_LEVELS || !t->level_data[level] || format != GL_RGBA || type != GL_UNSIGNED_BYTE) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	list_restart(); // the GE may still be copying into it
	int w = t->level_w[level];
	int h = t->level_h[level];
	if (psm_is_dxt(t->psm)) {
		int block = dxt_block_bytes(t->psm);
		int blocks_w = (w + 3) / 4;
		const uint8_t *src = (const uint8_t *)t->level_data[level];
		uint8_t *dst = (uint8_t *)pixels;
		for (int y = 0; y < h; y++) {
			for (int x = 0; x < w; x++) {
				dxt_decode_texel(src + ((size_t)(y / 4) * blocks_w + x / 4) * block, t->psm, x & 3, y & 3, dst + ((size_t)y * w + x) * 4);
			}
		}
		return;
	}
	int stride_bytes = t->level_stride[level] * t->bpp;
	const unsigned char *src = (const unsigned char *)t->level_data[level];
	sceKernelDcacheInvalidateRange((void *)src, (size_t)h * stride_bytes);
	int flip_rows = (t->flipped && level == 0) ? (int)lrintf(t->flip_v * h) : 0;
	unsigned char *dst = (unsigned char *)pixels;
	for (int row = 0; row < h; row++) {
		int src_row = row;
		if (flip_rows > 0 && row < flip_rows) {
			src_row = flip_rows - 1 - row;
		}
		const unsigned char *s = src + (size_t)src_row * stride_bytes;
		for (int col = 0; col < w; col++) {
			read_texel(s + col * t->bpp, t->psm, dst + ((size_t)row * w + col) * 4);
		}
	}
}

void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels) {
	if (!gu_ready || format != GL_RGBA || type != GL_UNSIGNED_BYTE) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	list_restart();
	unsigned int buffer = st.read_buffer == GL_FRONT ? disp_buffer_vram : draw_buffer_vram;
	const unsigned char *fb = (const unsigned char *)(UNCACHED | VRAM_BASE | buffer);
	int align = st.pack_alignment > 0 ? st.pack_alignment : 1;
	int pitch = (width * 4 + align - 1) / align * align;
	unsigned char *dst = (unsigned char *)pixels;
	for (int row = 0; row < height; row++) {
		int gl_y = y + row;
		unsigned char *d = dst + (size_t)row * pitch;
		if (gl_y < 0 || gl_y >= SCR_H) {
			memset(d, 0, (size_t)width * 4);
			continue;
		}
		const unsigned char *s = fb + (size_t)(SCR_H - 1 - gl_y) * BUF_W * 4;
		for (int col = 0; col < width; col++) {
			int gx = x + col;
			if (gx < 0 || gx >= SCR_W) {
				memset(d + col * 4, 0, 4);
				continue;
			}
			d[col * 4 + 0] = s[gx * 4 + 0];
			d[col * 4 + 1] = s[gx * 4 + 1];
			d[col * 4 + 2] = s[gx * 4 + 2];
			d[col * 4 + 3] = 255; // alpha holds the stencil
		}
	}
}

void glTexParameteri(GLenum target, GLenum pname, GLint param) {
	Texture *t = bound_texture();
	if (target != GL_TEXTURE_2D || st.active_unit != 0 || !t) {
		return;
	}
	switch (pname) {
		case GL_TEXTURE_MIN_FILTER:
			t->min_filter = (GLenum)param;
			break;
		case GL_TEXTURE_MAG_FILTER:
			t->mag_filter = (GLenum)param;
			break;
		case GL_TEXTURE_WRAP_S:
			t->wrap_s = (GLenum)param;
			break;
		case GL_TEXTURE_WRAP_T:
			t->wrap_t = (GLenum)param;
			break;
		case GL_TEXTURE_MAX_LEVEL:
			t->max_level = param;
			break;
		default:
			return; // base level, auto mipmap, anisotropy, compare modes
	}
	st.texture_dirty = true;
}

void glTexParameterf(GLenum target, GLenum pname, GLfloat param) {
	glTexParameteri(target, pname, (GLint)param);
}

void glTexParameterfv(GLenum target, GLenum pname, const GLfloat *params) {
	if (pname != GL_TEXTURE_BORDER_COLOR) {
		glTexParameteri(target, pname, (GLint)params[0]);
	}
}

void glTexEnvi(GLenum target, GLenum pname, GLint param) {
	if (st.active_unit != 0) {
		return;
	}
	if (target == GL_TEXTURE_ENV && pname == GL_TEXTURE_ENV_MODE) {
		st.tex_env_mode = (GLenum)param;
		st.texture_dirty = true;
	}
	// GL_COMBINE parameters: combiners aren't advertised.
}

void glTexEnvf(GLenum target, GLenum pname, GLfloat param) {
	if (st.active_unit != 0) {
		return;
	}
	if (target == GL_TEXTURE_FILTER_CONTROL && pname == GL_TEXTURE_LOD_BIAS) {
		st.lod_bias = param;
		st.texture_dirty = true;
	} else {
		glTexEnvi(target, pname, (GLint)param);
	}
}

void glTexEnvfv(GLenum target, GLenum pname, const GLfloat *params) {
	if (st.active_unit != 0) {
		return;
	}
	if (target == GL_TEXTURE_ENV && pname == GL_TEXTURE_ENV_COLOR) {
		memcpy(st.tex_env_color, params, 4 * sizeof(float));
		st.texture_dirty = true;
	} else {
		glTexEnvf(target, pname, params[0]);
	}
}

void glTexGeni(GLenum coord, GLenum pname, GLint param) {
	if (st.active_unit != 0 || coord < GL_S || coord > GL_Q || pname != GL_TEXTURE_GEN_MODE) {
		return;
	}
	st.texgen[coord - GL_S].mode = (GLenum)param;
	st.texture_dirty = true;
}

void glTexGenfv(GLenum coord, GLenum pname, const GLfloat *params) {
	if (st.active_unit != 0 || coord < GL_S || coord > GL_Q) {
		return;
	}
	TexGen &g = st.texgen[coord - GL_S];
	if (pname == GL_OBJECT_PLANE) {
		memcpy(g.object_plane, params, 4 * sizeof(float));
	} else if (pname == GL_EYE_PLANE) {
		// GL stores the plane times the inverse of the current modelview.
		Mat4 inv;
		if (!mat_inverse(inv, st.modelview[st.modelview_depth])) {
			mat_identity(inv);
		}
		for (int c = 0; c < 4; c++) {
			g.eye_plane[c] = params[0] * inv.m[c * 4 + 0] + params[1] * inv.m[c * 4 + 1] + params[2] * inv.m[c * 4 + 2] + params[3] * inv.m[c * 4 + 3];
		}
	} else if (pname == GL_TEXTURE_GEN_MODE) {
		g.mode = (GLenum)params[0];
	}
	st.texture_dirty = true;
}

void glGenerateMipmap(GLenum target) {
	Texture *t = bound_texture();
	if (target == GL_TEXTURE_2D && t) {
		texture_generate_mipmaps(*t);
		st.texture_dirty = true;
	}
}

void glGenerateMipmapEXT(GLenum target) {
	glGenerateMipmap(target);
}

/* Vertex arrays and drawing */

static void set_array(ClientArray *a, GLint size, GLenum type, GLsizei stride, const void *pointer) {
	if (!a) {
		return;
	}
	a->size = size;
	a->type = type;
	a->stride = stride;
	a->buffer = st.array_buffer;
	a->offset = st.array_buffer ? (uintptr_t)pointer : 0;
	a->ptr = st.array_buffer ? nullptr : (const unsigned char *)pointer;
}

void glVertexPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {
	set_array(&st.vertex_array, size, type, stride, pointer);
}

void glColorPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {
	set_array(&st.color_array, size, type, stride, pointer);
}

void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *pointer) {
	if (st.client_active_unit == 0) {
		set_array(&st.texcoord_array, size, type, stride, pointer);
	}
}

void glNormalPointer(GLenum type, GLsizei stride, const void *pointer) {
	set_array(&st.normal_array, 3, type, stride, pointer);
}

void glFogCoordPointer(GLenum type, GLsizei stride, const void *pointer) {
}

void glFogCoordPointerEXT(GLenum type, GLsizei stride, const void *pointer) {
}

void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer) {
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
	draw_arrays_internal(mode, first, count);
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {
	draw_elements_internal(mode, count, type, indices);
}

void glBegin(GLenum mode) {
	st.in_begin = true;
	st.begin_mode = mode;
	imm_count = 0;
}

void glEnd(void) {
	if (!st.in_begin) {
		return;
	}
	st.in_begin = false;
	if (imm_count == 0) {
		return;
	}
	// Draw through the array path with temporary arrays.
	ClientArray saved[4] = { st.vertex_array, st.color_array, st.normal_array, st.texcoord_array };
	GLuint saved_buffer = st.array_buffer;
	st.array_buffer = 0; // the temporary arrays are client memory
	set_array(&st.vertex_array, 3, GL_FLOAT, sizeof(ImmVertex), imm[0].pos);
	set_array(&st.color_array, 4, GL_UNSIGNED_BYTE, sizeof(ImmVertex), imm[0].color);
	set_array(&st.normal_array, 3, GL_FLOAT, sizeof(ImmVertex), imm[0].normal);
	set_array(&st.texcoord_array, 2, GL_FLOAT, sizeof(ImmVertex), imm[0].uv);
	st.vertex_array.enabled = st.color_array.enabled = st.normal_array.enabled = st.texcoord_array.enabled = true;
	draw_arrays_internal(st.begin_mode, 0, imm_count);
	st.array_buffer = saved_buffer;
	st.vertex_array = saved[0];
	st.color_array = saved[1];
	st.normal_array = saved[2];
	st.texcoord_array = saved[3];
	imm_count = 0;
}

void glVertex2f(GLfloat x, GLfloat y) {
	if (st.in_begin) {
		imm_push(x, y, 0.0f);
	}
}

void glTexCoord2f(GLfloat s, GLfloat t) {
	st.texcoord[0] = s;
	st.texcoord[1] = t;
}

void glNormal3f(GLfloat nx, GLfloat ny, GLfloat nz) {
	st.normal[0] = nx;
	st.normal[1] = ny;
	st.normal[2] = nz;
}

void glGenBuffers(GLsizei n, GLuint *r_buffers) {
	for (int i = 0; i < n; i++) {
		int name = 1;
		while (name < buffer_capacity && buffers[name].used) {
			name++;
		}
		if (name >= buffer_capacity) {
			int new_capacity = buffer_capacity ? buffer_capacity * 2 : 256;
			Buffer *nb = new Buffer[new_capacity];
			for (int j = 0; j < buffer_capacity; j++) {
				nb[j] = buffers[j];
			}
			delete[] buffers;
			buffers = nb;
			buffer_capacity = new_capacity;
		}
		buffers[name] = Buffer();
		buffers[name].used = true;
		r_buffers[i] = (GLuint)name;
	}
}
void glDeleteBuffers(GLsizei n, const GLuint *p_buffers) {
	for (int i = 0; i < n; i++) {
		Buffer *b = buffer_get(p_buffers[i]);
		if (!b) {
			continue;
		}
		buffer_free_contents(*b);
		*b = Buffer();
		if (st.array_buffer == p_buffers[i]) {
			st.array_buffer = 0;
		}
		if (st.element_buffer == p_buffers[i]) {
			st.element_buffer = 0;
		}
	}
}
void glBindBuffer(GLenum target, GLuint buffer) {
	GLuint *binding = buffer_binding(target);
	if (!binding) {
		set_error(GL_INVALID_ENUM);
		return;
	}
	*binding = buffer;
}
void glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
	GLuint *binding = buffer_binding(target);
	Buffer *b = binding ? buffer_get(*binding) : nullptr;
	if (!b || size < 0) {
		set_error(GL_INVALID_OPERATION);
		return;
	}
	buffer_free_contents(*b);
	if (size == 0) {
		return;
	}
	b->data = (unsigned char *)memalign(64, cache_lines((unsigned int)size));
	if (!b->data) {
		set_error(GL_OUT_OF_MEMORY);
		return;
	}
	b->size = (int)size;
	buffer_bytes += (unsigned int)size;
	if (data) {
		memcpy(b->data, data, (size_t)size);
	}
	sceKernelDcacheWritebackRange(b->data, cache_lines((unsigned int)size));
}
void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
	GLuint *binding = buffer_binding(target);
	Buffer *b = binding ? buffer_get(*binding) : nullptr;
	if (!b || !b->data || offset < 0 || size < 0 || offset + size > b->size || !data) {
		set_error(GL_INVALID_VALUE);
		return;
	}
	for (int i = 0; i < GE_COPIES; i++) {
		copy_free(b->copies[i]);
	}
	buffer_wait_idle(b->used_serial);
	memcpy(b->data + offset, data, (size_t)size);
	unsigned int from = (unsigned int)offset & ~63u;
	sceKernelDcacheWritebackRange(b->data + from, cache_lines((unsigned int)(offset + size)) - from);
}
void glGenBuffersARB(GLsizei n, GLuint *buffers) {
	glGenBuffers(n, buffers);
}
void glDeleteBuffersARB(GLsizei n, const GLuint *buffers) {
	glDeleteBuffers(n, buffers);
}
void glBindBufferARB(GLenum target, GLuint buffer) {
	glBindBuffer(target, buffer);
}
void glBufferDataARB(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
	glBufferData(target, size, data, usage);
}
void glBufferSubDataARB(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
	glBufferSubData(target, offset, size, data);
}
void gl_gu_get_memory(unsigned int *r_buffer_bytes, unsigned int *r_ge_copy_bytes, unsigned int *r_display_list_bytes) {
	*r_buffer_bytes = buffer_bytes;
	*r_ge_copy_bytes = copy_bytes;
	*r_display_list_bytes = display_list_size;
}

/* Not supported (not advertised) */

void glGenFramebuffersEXT(GLsizei n, GLuint *framebuffers) {
	set_error(GL_INVALID_OPERATION);
	for (int i = 0; i < n; i++) {
		framebuffers[i] = 0;
	}
}
void glDeleteFramebuffersEXT(GLsizei n, const GLuint *framebuffers) {}
void glBindFramebufferEXT(GLenum target, GLuint framebuffer) {}
GLenum glCheckFramebufferStatusEXT(GLenum target) {
	return GL_FRAMEBUFFER_UNSUPPORTED_EXT;
}
void glFramebufferTexture2DEXT(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) {}
void glFramebufferRenderbufferEXT(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer) {}
void glGenRenderbuffersEXT(GLsizei n, GLuint *renderbuffers) {
	set_error(GL_INVALID_OPERATION);
	for (int i = 0; i < n; i++) {
		renderbuffers[i] = 0;
	}
}
void glDeleteRenderbuffersEXT(GLsizei n, const GLuint *renderbuffers) {}
void glBindRenderbufferEXT(GLenum target, GLuint renderbuffer) {}
void glRenderbufferStorageEXT(GLenum target, GLenum internalformat, GLsizei width, GLsizei height) {}

} // extern "C"
