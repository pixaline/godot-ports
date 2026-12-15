#include "rasterizer_scene_glff.h"

#include "rasterizer_storage_glff.h"
#include "core/local_vector.h"
#include "core/project_settings.h"
#include "core/map.h"
#include "core/pair.h"
#include <stdio.h>
#include <string.h>

// Redundant state filter for render_scene() (godot-ports perf round): the
// per-surface code sets its whole state explicitly every draw, which on
// sorted scenes mostly repeats the previous surface's values. Inside
// render_scene() (_GLFFStateCacheScope) these wrappers skip calls that
// don't change anything; everywhere else they pass straight through.
// Only state that nothing outside this file touches during render_scene()
// is cached. Texture-unit state (GL_TEXTURE_2D, texgen) isn't cached.
static _FORCE_INLINE_ void _glc_gl_enable(GLenum p_cap) { glEnable(p_cap); }
static _FORCE_INLINE_ void _glc_gl_disable(GLenum p_cap) { glDisable(p_cap); }
static _FORCE_INLINE_ void _glc_gl_blend_func(GLenum p_s, GLenum p_d) { glBlendFunc(p_s, p_d); }
static _FORCE_INLINE_ void _glc_gl_depth_mask(GLboolean p_flag) { glDepthMask(p_flag); }
static _FORCE_INLINE_ void _glc_gl_depth_func(GLenum p_func) { glDepthFunc(p_func); }
static _FORCE_INLINE_ void _glc_gl_alpha_func(GLenum p_func, GLclampf p_ref) { glAlphaFunc(p_func, p_ref); }
static _FORCE_INLINE_ void _glc_gl_cull_face(GLenum p_mode) { glCullFace(p_mode); }
static _FORCE_INLINE_ void _glc_gl_materialfv(GLenum p_face, GLenum p_pname, const GLfloat *p_params) { glMaterialfv(p_face, p_pname, p_params); }
static _FORCE_INLINE_ void _glc_gl_materialf(GLenum p_face, GLenum p_pname, GLfloat p_param) { glMaterialf(p_face, p_pname, p_param); }

static struct _GLFFStateCache {
	bool active = false;
	// Capabilities: 0 unknown, 1 off, 2 on.
	enum {
		CAP_LIGHTING,
		CAP_BLEND,
		CAP_ALPHA_TEST,
		CAP_CULL_FACE,
		CAP_COLOR_MATERIAL,
		CAP_DEPTH_TEST,
		CAP_POLYGON_OFFSET_FILL,
		CAP_STENCIL_TEST,
		CAP_NORMALIZE,
		CAP_FOG,
		CAP_SCISSOR_TEST,
		CAP_LIGHT0, // .. + 7
		CAP_MAX = CAP_LIGHT0 + 8
	};
	uint8_t caps[CAP_MAX];
	GLenum blend_s, blend_d;
	int depth_mask; // -1 unknown
	GLenum depth_func, alpha_func, cull_face;
	GLclampf alpha_ref;
	// Material (GL_FRONT_AND_BACK), valid only while colour material is
	// known to be off (it rewrites ambient/diffuse with every vertex).
	enum {
		MAT_AMBIENT,
		MAT_DIFFUSE,
		MAT_SPECULAR,
		MAT_EMISSION,
		MAT_MAX
	};
	bool mat_known[MAT_MAX];
	GLfloat mat[MAT_MAX][4];
	bool shininess_known;
	GLfloat shininess;

	void reset() {
		memset(caps, 0, sizeof(caps));
		blend_s = blend_d = GL_INVALID_ENUM;
		depth_mask = -1;
		depth_func = alpha_func = cull_face = GL_INVALID_ENUM;
		alpha_ref = -1.0f;
		forget_material();
	}
	void forget_material() {
		for (int i = 0; i < MAT_MAX; i++) {
			mat_known[i] = false;
		}
		shininess_known = false;
	}
	static int cap_index(GLenum p_cap) {
		switch (p_cap) {
			case GL_LIGHTING:
				return CAP_LIGHTING;
			case GL_BLEND:
				return CAP_BLEND;
			case GL_ALPHA_TEST:
				return CAP_ALPHA_TEST;
			case GL_CULL_FACE:
				return CAP_CULL_FACE;
			case GL_COLOR_MATERIAL:
				return CAP_COLOR_MATERIAL;
			case GL_DEPTH_TEST:
				return CAP_DEPTH_TEST;
			case GL_POLYGON_OFFSET_FILL:
				return CAP_POLYGON_OFFSET_FILL;
			case GL_STENCIL_TEST:
				return CAP_STENCIL_TEST;
			case GL_NORMALIZE:
				return CAP_NORMALIZE;
			case GL_FOG:
				return CAP_FOG;
			case GL_SCISSOR_TEST:
				return CAP_SCISSOR_TEST;
			default:
				if (p_cap >= GL_LIGHT0 && p_cap < GL_LIGHT0 + 8) {
					return CAP_LIGHT0 + (p_cap - GL_LIGHT0);
				}
				return -1;
		}
	}
	void set_cap(GLenum p_cap, bool p_on) {
		int i = active ? cap_index(p_cap) : -1;
		if (i == CAP_COLOR_MATERIAL) {
			// Material values change under colour material: forget them
			// whenever it's (or may have been) on.
			forget_material();
		}
		if (i >= 0 && caps[i] == (p_on ? 2 : 1)) {
			return;
		}
		if (p_on) {
			_glc_gl_enable(p_cap);
		} else {
			_glc_gl_disable(p_cap);
		}
		if (i >= 0) {
			caps[i] = p_on ? 2 : 1;
		}
	}
	void material(GLenum p_face, GLenum p_pname, const GLfloat *p_params) {
		int slot = -1;
		int slot2 = -1;
		switch (p_pname) {
			case GL_AMBIENT:
				slot = MAT_AMBIENT;
				break;
			case GL_DIFFUSE:
				slot = MAT_DIFFUSE;
				break;
			case GL_SPECULAR:
				slot = MAT_SPECULAR;
				break;
			case GL_EMISSION:
				slot = MAT_EMISSION;
				break;
			case GL_AMBIENT_AND_DIFFUSE:
				slot = MAT_AMBIENT;
				slot2 = MAT_DIFFUSE;
				break;
			default:
				break;
		}
		bool cacheable = active && p_face == GL_FRONT_AND_BACK && slot >= 0 && caps[CAP_COLOR_MATERIAL] == 1;
		if (cacheable && mat_known[slot] && memcmp(mat[slot], p_params, sizeof(GLfloat) * 4) == 0 && (slot2 < 0 || (mat_known[slot2] && memcmp(mat[slot2], p_params, sizeof(GLfloat) * 4) == 0))) {
			return;
		}
		_glc_gl_materialfv(p_face, p_pname, p_params);
		if (cacheable) {
			memcpy(mat[slot], p_params, sizeof(GLfloat) * 4);
			mat_known[slot] = true;
			if (slot2 >= 0) {
				memcpy(mat[slot2], p_params, sizeof(GLfloat) * 4);
				mat_known[slot2] = true;
			}
		} else if (slot >= 0 || p_face != GL_FRONT_AND_BACK) {
			forget_material();
		}
	}
	void material_f(GLenum p_face, GLenum p_pname, GLfloat p_param) {
		bool cacheable = active && p_face == GL_FRONT_AND_BACK && p_pname == GL_SHININESS;
		if (cacheable && shininess_known && shininess == p_param) {
			return;
		}
		_glc_gl_materialf(p_face, p_pname, p_param);
		shininess_known = cacheable;
		shininess = p_param;
	}
} _glc;

static _FORCE_INLINE_ void _glc_blend_func(GLenum p_s, GLenum p_d) {
	if (_glc.active && _glc.blend_s == p_s && _glc.blend_d == p_d) {
		return;
	}
	_glc_gl_blend_func(p_s, p_d);
	_glc.blend_s = p_s;
	_glc.blend_d = p_d;
}
static _FORCE_INLINE_ void _glc_depth_mask(GLboolean p_flag) {
	if (_glc.active && _glc.depth_mask == (p_flag ? 1 : 0)) {
		return;
	}
	_glc_gl_depth_mask(p_flag);
	_glc.depth_mask = p_flag ? 1 : 0;
}
static _FORCE_INLINE_ void _glc_depth_func(GLenum p_func) {
	if (_glc.active && _glc.depth_func == p_func) {
		return;
	}
	_glc_gl_depth_func(p_func);
	_glc.depth_func = p_func;
}
static _FORCE_INLINE_ void _glc_alpha_func(GLenum p_func, GLclampf p_ref) {
	if (_glc.active && _glc.alpha_func == p_func && _glc.alpha_ref == p_ref) {
		return;
	}
	_glc_gl_alpha_func(p_func, p_ref);
	_glc.alpha_func = p_func;
	_glc.alpha_ref = p_ref;
}
static _FORCE_INLINE_ void _glc_cull_face(GLenum p_mode) {
	if (_glc.active && _glc.cull_face == p_mode) {
		return;
	}
	_glc_gl_cull_face(p_mode);
	_glc.cull_face = p_mode;
}

// Active (and reset) for the lifetime of one render_scene() call.
struct _GLFFStateCacheScope {
	_GLFFStateCacheScope() {
		_glc.reset();
		_glc.active = true;
	}
	~_GLFFStateCacheScope() {
		_glc.active = false;
	}
};

#undef glEnable
#undef glDisable
#undef glBlendFunc
#undef glDepthMask
#undef glDepthFunc
#undef glAlphaFunc
#undef glCullFace
#undef glMaterialfv
#undef glMaterialf
#define glEnable(m_cap) _glc.set_cap(m_cap, true)
#define glDisable(m_cap) _glc.set_cap(m_cap, false)
#define glBlendFunc(m_s, m_d) _glc_blend_func(m_s, m_d)
#define glDepthMask(m_flag) _glc_depth_mask(m_flag)
#define glDepthFunc(m_func) _glc_depth_func(m_func)
#define glAlphaFunc(m_func, m_ref) _glc_alpha_func(m_func, m_ref)
#define glCullFace(m_mode) _glc_cull_face(m_mode)
#define glMaterialfv(m_face, m_pname, m_params) _glc.material(m_face, m_pname, m_params)
#define glMaterialf(m_face, m_pname, m_param) _glc.material_f(m_face, m_pname, m_param)

// Texture units a normal-mapped (Dot3) draw uses, see _setup_dot3_units().
static const int DOT3_UNITS = 5;

// Transform -> GL column-major 4x4. Basis::xform() (see core/math/basis.h)
// confirms elements[row] is a ROW of the basis, i.e. elements[row].x/y/z
// are that row's 3 columns -- so GL's column-major slot [col*4+row] is
// elements[row][col]. Used for both the view matrix (camera_transform's
// affine_inverse()) and each instance's model matrix.
static void _load_transform_gl(const Transform &p_transform, GLfloat *r_gl) {
	const Basis &b = p_transform.basis;
	r_gl[0] = b.elements[0].x;
	r_gl[1] = b.elements[1].x;
	r_gl[2] = b.elements[2].x;
	r_gl[3] = 0;
	r_gl[4] = b.elements[0].y;
	r_gl[5] = b.elements[1].y;
	r_gl[6] = b.elements[2].y;
	r_gl[7] = 0;
	r_gl[8] = b.elements[0].z;
	r_gl[9] = b.elements[1].z;
	r_gl[10] = b.elements[2].z;
	r_gl[11] = 0;
	r_gl[12] = p_transform.origin.x;
	r_gl[13] = p_transform.origin.y;
	r_gl[14] = p_transform.origin.z;
	r_gl[15] = 1;
}

// CameraMatrix -> GL column-major 4x4. CameraMatrix::xform() (core/math/
// camera_matrix.h) confirms matrix[col][row] is already exactly GL's own
// column-major layout -- a straight flatten, no transpose needed.
static void _load_camera_matrix_gl(const CameraMatrix &p_cm, GLfloat *r_gl) {
	for (int i = 0; i < 4; i++) {
		for (int j = 0; j < 4; j++) {
			r_gl[i * 4 + j] = (GLfloat)p_cm.matrix[i][j];
		}
	}
}

static GLenum _primitive_to_gl(VS::PrimitiveType p_primitive) {
	switch (p_primitive) {
		case VS::PRIMITIVE_POINTS:
			return GL_POINTS;
		case VS::PRIMITIVE_LINES:
			return GL_LINES;
		case VS::PRIMITIVE_LINE_STRIP:
			return GL_LINE_STRIP;
		case VS::PRIMITIVE_LINE_LOOP:
			return GL_LINE_LOOP;
		case VS::PRIMITIVE_TRIANGLE_STRIP:
			return GL_TRIANGLE_STRIP;
		case VS::PRIMITIVE_TRIANGLE_FAN:
			return GL_TRIANGLE_FAN;
		case VS::PRIMITIVE_TRIANGLES:
		default:
			return GL_TRIANGLES;
	}
}

// Mirrors FixedFunctionMaterial::EnvMode (scene/resources/fixed_function_material.h)
// numerically -- drivers/ can't include scene/ headers, so the raw int
// values are translated here instead. Keep these two enums in sync.
static GLenum _ff_env_mode_to_gl(int p_mode) {
	switch (p_mode) {
		case 1: // ENV_REPLACE
			return GL_REPLACE;
		case 2: // ENV_DECAL
			return GL_DECAL;
		case 3: // ENV_BLEND
			return GL_BLEND;
		case 4: // ENV_COMBINE
			return GL_COMBINE;
		case 0: // ENV_MODULATE
		default:
			return GL_MODULATE;
	}
}

// Mirrors FixedFunctionMaterial::CombineFunc numerically. Only reached
// when env_mode is ENV_COMBINE and the driver actually has
// GL_ARB_texture_env_combine (checked by the caller) -- DOT3 additionally
// needs GL_ARB_texture_env_dot3, also checked by the caller, which
// substitutes GL_MODULATE instead when absent (e.g. Rage Pro/128, see
// godot-ports#25's hardware research) rather than emitting an enum the
// driver would reject.
static GLenum _ff_combine_func_to_gl(int p_func) {
	switch (p_func) {
		case 1: // COMBINE_ADD
			return GL_ADD;
		case 2: // COMBINE_SUBTRACT
			return GL_SUBTRACT;
		case 3: // COMBINE_DOT3
			return GL_DOT3_RGB;
		case 0: // COMBINE_MODULATE
		default:
			return GL_MODULATE;
	}
}

// Mirrors FixedFunctionMaterial::TexgenMode numerically. GL_SPHERE_MAP/
// GL_OBJECT_LINEAR/GL_EYE_LINEAR are all core since GL 1.0 and need no
// capability gate; GL_REFLECTION_MAP is gated by the caller
// (has_texgen_reflection_map) since it's GL 1.3/GL_NV_texgen_reflection.
static GLenum _ff_texgen_mode_to_gl(int p_mode) {
	switch (p_mode) {
		case 1: // TEXGEN_SPHERE_MAP
			return GL_SPHERE_MAP;
		case 2: // TEXGEN_REFLECTION_MAP
			return GL_REFLECTION_MAP;
		case 3: // TEXGEN_OBJECT_LINEAR
			return GL_OBJECT_LINEAR;
		case 4: // TEXGEN_EYE_LINEAR
			return GL_EYE_LINEAR;
		case 0: // TEXGEN_NONE
		default:
			return 0;
	}
}

// Sets up one texture unit's full fixed-function state (bind, env mode,
// real GL_COMBINE/dot3 combiner state, and texgen) for godot-ports#35's
// FixedFunctionMaterial. p_gl_texture_unit is GL_TEXTURE0+unit_index for
// glActiveTexture/glClientActiveTexture; p_second_operand_source is
// GL_PRIMARY_COLOR (unit 0, combining the texture against the surface's
// own per-vertex color) or GL_PREVIOUS (unit 1+, chaining against the
// prior stage's result) -- the standard multi-stage combiner pattern
// this authoring surface targets (godot-ports#25's dot3 bump-mapping
// technique: a base/diffuse unit feeding a normal-map unit in
// Combine+Dot3 mode). p_second_operand_source is IGNORED for a real
// Combine+Dot3 unit -- see the GL_DOT3_RGB branch below, which always
// dots the texture against p_dot3_light_direction (this material's one
// baked/static light direction) instead. Returns true if this unit ends
// up with real texture-coordinate-array data the caller should still
// supply (i.e. textured but NOT using texgen, which generates its own
// coordinates and makes the vertex array's UVs irrelevant for this unit).
// godot-ports#42: non-POT textures allocate real GL storage at the next
// POT size (godot-ports#40) and only populate their top-left
// logical-size sub-rect -- 3D consumers (unlike 2D canvas commands,
// which rebuild a fresh UV array per draw) read mesh-baked UVs from a
// shared vertex array that can't be rescaled in place, so this rescales
// via the fixed-function texture matrix instead, transparently on top
// of whatever coordinates (vertex-array or texgen-generated) actually
// reach the unit. A no-op (identity scale) whenever a texture's real
// size is already POT.
static void _get_tex_uv_scale_3d(const RasterizerStorageGLFF::Texture *p_tex, float &r_scale_u, float &r_scale_v) {
	r_scale_u = 1.0f;
	r_scale_v = 1.0f;
	if (p_tex) {
		p_tex->get_uv_scale(r_scale_u, r_scale_v);
	}
}

// Sets (or resets to identity) the CURRENTLY ACTIVE texture unit's texture
// matrix -- caller must have already called glActiveTexture() for the
// unit it wants affected. Always called, never conditionally skipped, so
// no surface/unit can ever leak a stale non-identity scale into a later
// draw that isn't expecting one.
static void _set_tex_matrix_scale(const RasterizerStorageGLFF::Texture *p_tex) {
	float scale_u, scale_v;
	_get_tex_uv_scale_3d(p_tex, scale_u, scale_v);
	glMatrixMode(GL_TEXTURE);
	glLoadIdentity();
	if (scale_u != 1.0f || scale_v != 1.0f) {
		glScalef(scale_u, scale_v, 1.0f);
	}
	glMatrixMode(GL_MODELVIEW);
}

// SpatialMaterial uv1_scale / uv1_offset (or uv2_*): the generated vertex
// code does UV = UV * scale + offset.
static void _material_uv_transform(const RasterizerStorageGLFF::Material *p_mat, bool p_uv2, Vector2 &r_scale, Vector2 &r_offset) {
	r_scale = Vector2(1, 1);
	r_offset = Vector2();
	if (!p_mat || p_mat->ff_active) {
		return;
	}
	const Map<StringName, Variant>::Element *E = p_mat->params.find(p_uv2 ? "uv2_scale" : "uv1_scale");
	if (E && E->get().get_type() == Variant::VECTOR3) {
		Vector3 v = E->get();
		r_scale = Vector2(v.x, v.y);
	}
	E = p_mat->params.find(p_uv2 ? "uv2_offset" : "uv1_offset");
	if (E && E->get().get_type() == Variant::VECTOR3) {
		Vector3 v = E->get();
		r_offset = Vector2(v.x, v.y);
	}
}

// Single-pass lightmap and emission texture: instead of drawing the
// surface again, they go on texture units after the albedo (unit 0):
//   lightmap  RGB = previous * lightmap
//   emission  RGB = emission texture * constant + previous (MODULATE_ADD,
//             ATI_texture_env_combine3; constant = colour x energy <= 1)
// Alpha is passed through from the previous unit.
#define GLFF_MODULATE_ADD_ATI 0x8744

static void _fold_unit_begin(int p_unit, RasterizerStorageGLFF::Texture *p_tex, const GLvoid *p_coords, GLsizei p_stride = 0) {
	glActiveTexture(GL_TEXTURE0 + p_unit);
	glClientActiveTexture(GL_TEXTURE0 + p_unit);
	glDisable(GL_TEXTURE_GEN_S);
	glDisable(GL_TEXTURE_GEN_T);
	glEnable(GL_TEXTURE_2D);
	glff_bind_texture(p_tex);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, p_stride, p_coords);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
	glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
	glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
	glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_PREVIOUS);
	glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
	glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
	glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, GL_PREVIOUS);
	glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA, GL_SRC_ALPHA);
	glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 1.0f);
	glTexEnvf(GL_TEXTURE_ENV, GL_ALPHA_SCALE, 1.0f);
}

static void _fold_lightmap_unit(int p_unit, RasterizerStorageGLFF::Texture *p_tex, const GLvoid *p_uv2, const Rect2 &p_uv_rect) {
	_fold_unit_begin(p_unit, p_tex, p_uv2);
	glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
	_set_tex_matrix_scale(p_tex);
	glMatrixMode(GL_TEXTURE);
	glTranslatef(p_uv_rect.position.x, p_uv_rect.position.y, 0.0f);
	glScalef(p_uv_rect.size.x, p_uv_rect.size.y, 1.0f);
	glMatrixMode(GL_MODELVIEW);
}

// Back to unit 0 only, units 1 .. p_end - 1 off.
static void _fold_units_end(int p_end) {
	for (int u = p_end - 1; u >= 1; u--) {
		glActiveTexture(GL_TEXTURE0 + u);
		glClientActiveTexture(GL_TEXTURE0 + u);
		_set_tex_matrix_scale(nullptr);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glDisable(GL_TEXTURE_2D);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	}
	glActiveTexture(GL_TEXTURE0);
	glClientActiveTexture(GL_TEXTURE0);
}

// Texture matrix for the active unit: padding scale (outermost), then the
// material's UV scale and offset.
static void _set_tex_matrix_uv(const RasterizerStorageGLFF::Texture *p_tex, const Vector2 &p_scale, const Vector2 &p_offset) {
	_set_tex_matrix_scale(p_tex);
	if (p_scale != Vector2(1, 1) || p_offset != Vector2()) {
		glMatrixMode(GL_TEXTURE);
		glTranslatef(p_offset.x, p_offset.y, 0.0f);
		glScalef(p_scale.x, p_scale.y, 1.0f);
		glMatrixMode(GL_MODELVIEW);
	}
}

static void _fold_emission_unit(int p_unit, RasterizerStorageGLFF::Texture *p_tex, const GLvoid *p_uvs, GLsizei p_uv_stride, const Color &p_color, const Vector2 &p_uv_scale, const Vector2 &p_uv_offset) {
	_fold_unit_begin(p_unit, p_tex, p_uvs, p_uv_stride);
	glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GLFF_MODULATE_ADD_ATI);
	glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE2_RGB, GL_CONSTANT);
	glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND2_RGB, GL_SRC_COLOR);
	GLfloat c[4] = { p_color.r, p_color.g, p_color.b, 1.0f };
	glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c);
	_set_tex_matrix_uv(p_tex, p_uv_scale, p_uv_offset);
}

static bool _ff_setup_texture_unit(RasterizerSceneGLFF *p_scene, GLenum p_gl_texture_unit, GLenum p_second_operand_source, RasterizerStorageGLFF::Texture *p_tex, int p_env_mode, int p_combine_func, int p_texgen_mode, const Vector3 &p_dot3_light_direction) {
	if (p_scene->has_multitexture) {
		glActiveTexture(p_gl_texture_unit);
		glClientActiveTexture(p_gl_texture_unit);
	}

	// Always reset texgen first -- a prior surface/unit may have left it
	// enabled, and this authoring surface has no other reset point since
	// draw order (and thus which unit last used texgen) isn't fixed.
	glDisable(GL_TEXTURE_GEN_S);
	glDisable(GL_TEXTURE_GEN_T);

	if (!p_tex) {
		glDisable(GL_TEXTURE_2D);
		_set_tex_matrix_scale(nullptr); // reset to identity -- this unit may be reused unscaled elsewhere
		return false;
	}

	glEnable(GL_TEXTURE_2D);
	glff_bind_texture(p_tex);
	_set_tex_matrix_scale(p_tex);

	if (p_env_mode == 4 /* ENV_COMBINE */ && p_scene->has_texture_env_combine) {
		GLenum combine_func = _ff_combine_func_to_gl(p_combine_func);
		if (combine_func == GL_DOT3_RGB && !p_scene->has_texture_env_dot3) {
			combine_func = GL_MODULATE;
		}
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
		glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, combine_func);
		glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
		glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
		if (combine_func == GL_DOT3_RGB) {
			// godot-ports#25: a Dot3 unit's second operand is the ONE baked
			// light direction (this material's ff_dot3_light_direction,
			// object-space), not the vertex-color/previous-stage chain
			// p_second_operand_source represents for every other combine
			// func -- GL_CONSTANT + GL_TEXTURE_ENV_COLOR is the only way to
			// feed a fixed-function combiner stage an authored constant.
			// Encoded the same way any Dot3 bump-mapping texture is: a unit
			// vector's [-1,1] components packed into a color's [0,1] range.
			Vector3 dir = p_dot3_light_direction.normalized();
			GLfloat light_color[4] = {
				dir.x * 0.5f + 0.5f,
				dir.y * 0.5f + 0.5f,
				dir.z * 0.5f + 0.5f,
				1.0f
			};
			glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, light_color);
			glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_CONSTANT);
		} else {
			glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, p_second_operand_source);
		}
		glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
	} else {
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, _ff_env_mode_to_gl(p_env_mode));
	}

	GLenum texgen_gl = _ff_texgen_mode_to_gl(p_texgen_mode);
	if (texgen_gl == GL_REFLECTION_MAP && !p_scene->has_texgen_reflection_map) {
		texgen_gl = 0; // Degrade to no texgen (plain per-vertex UVs) rather than an unsupported mode.
	}
	if (texgen_gl != 0) {
		glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, texgen_gl);
		glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, texgen_gl);
		if (texgen_gl == GL_OBJECT_LINEAR || texgen_gl == GL_EYE_LINEAR) {
			// Simple planar projection (S along model/eye-space X, T along
			// Y) -- a fixed default, not a per-property-configurable plane
			// equation; sufficient to demonstrate/use these two texgen
			// modes without the larger scope of authoring arbitrary plane
			// vectors (deferred, see godot-ports#35's write-up).
			static const GLfloat plane_s[4] = { 1, 0, 0, 0 };
			static const GLfloat plane_t[4] = { 0, 1, 0, 0 };
			if (texgen_gl == GL_OBJECT_LINEAR) {
				glTexGenfv(GL_S, GL_OBJECT_PLANE, plane_s);
				glTexGenfv(GL_T, GL_OBJECT_PLANE, plane_t);
			} else {
				glTexGenfv(GL_S, GL_EYE_PLANE, plane_s);
				glTexGenfv(GL_T, GL_EYE_PLANE, plane_t);
			}
		}
		glEnable(GL_TEXTURE_GEN_S);
		glEnable(GL_TEXTURE_GEN_T);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		return false;
	}

	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	return true;
}

// godot-ports#30: a panorama sky background is ordinary textured geometry
// (a lat/long "skydome" sphere with equirectangular UVs, matching
// PanoramaSky's own texture layout: u = longitude/2pi, v = latitude/pi),
// not a fixed-function capability question at all -- the earlier "dropped,
// shader-only feature" call confused GLES2's specific *implementation*
// (a fullscreen shader pass sampling by view-ray direction) with the
// underlying concept. Generated once (lazily, on first real use) and
// cached for the process lifetime -- this geometry never changes.
struct _SkyboxVertex {
	GLfloat pos[3];
	GLfloat uv[2];
};
static Vector<_SkyboxVertex> *_skybox_verts = nullptr;
static const int SKYBOX_LAT_SEGMENTS = 16;
static const int SKYBOX_LON_SEGMENTS = 24;

static Vector<_SkyboxVertex> *_get_skybox_verts() {
	if (_skybox_verts) {
		return _skybox_verts;
	}
	_skybox_verts = memnew(Vector<_SkyboxVertex>);
	const float radius = 50.0f;
	for (int lat = 0; lat < SKYBOX_LAT_SEGMENTS; lat++) {
		float v0 = (float)lat / SKYBOX_LAT_SEGMENTS;
		float v1 = (float)(lat + 1) / SKYBOX_LAT_SEGMENTS;
		float theta0 = v0 * Math_PI;
		float theta1 = v1 * Math_PI;
		for (int lon = 0; lon < SKYBOX_LON_SEGMENTS; lon++) {
			float u0 = (float)lon / SKYBOX_LON_SEGMENTS;
			float u1 = (float)(lon + 1) / SKYBOX_LON_SEGMENTS;
			float phi0 = u0 * Math_PI * 2.0f;
			float phi1 = u1 * Math_PI * 2.0f;

			// Quad corners on the unit sphere (y = up, matching Godot's
			// convention); position is that unit vector times radius.
			// Winding is CW-front when viewed from INSIDE the sphere
			// (this backend's glFrontFace(GL_CW) convention, see
			// initialize()) -- a skydome is viewed from its interior, the
			// opposite of ordinary outward-facing scene geometry.
			auto vertex_at = [&](float theta, float phi, float u, float v) {
				_SkyboxVertex vx;
				float sin_theta = Math::sin(theta), cos_theta = Math::cos(theta);
				float sin_phi = Math::sin(phi), cos_phi = Math::cos(phi);
				vx.pos[0] = radius * sin_theta * cos_phi;
				vx.pos[1] = radius * cos_theta;
				vx.pos[2] = radius * sin_theta * sin_phi;
				vx.uv[0] = u;
				vx.uv[1] = v;
				return vx;
			};

			_SkyboxVertex v00 = vertex_at(theta0, phi0, u0, v0);
			_SkyboxVertex v10 = vertex_at(theta0, phi1, u1, v0);
			_SkyboxVertex v01 = vertex_at(theta1, phi0, u0, v1);
			_SkyboxVertex v11 = vertex_at(theta1, phi1, u1, v1);

			_skybox_verts->push_back(v00);
			_skybox_verts->push_back(v01);
			_skybox_verts->push_back(v10);

			_skybox_verts->push_back(v10);
			_skybox_verts->push_back(v01);
			_skybox_verts->push_back(v11);
		}
	}
	return _skybox_verts;
}

// Draws the skydome centered on the camera's world position (so it always
// surrounds the viewer regardless of movement) with a FIXED world
// orientation (no camera-rotation coupling -- a real static environment,
// not something that spins with the player). Called after the frame's
// initial clear and before the main opaque pass, with depth test/write
// both off (it must never occlude or be occluded by real geometry; drawn
// first, into an otherwise-empty depth buffer, is what makes it always
// appear "behind" everything else).
static void _draw_skybox(RasterizerStorageGLFF *p_storage, const Transform &p_cam_transform, RID p_panorama) {
	RasterizerStorageGLFF::Texture *tex = p_storage->texture_owner.getornull(p_panorama);
	if (tex) {
		tex = tex->get_ptr();
	}
	if (!tex) {
		return;
	}

	Vector<_SkyboxVertex> *verts = _get_skybox_verts();

	glPushMatrix();
	GLfloat gl_model[16];
	Transform camera_pos_only;
	camera_pos_only.origin = p_cam_transform.origin;
	_load_transform_gl(camera_pos_only, gl_model);
	glMultMatrixf(gl_model);

	glDisable(GL_DEPTH_TEST);
	glDepthMask(GL_FALSE);
	glDisable(GL_LIGHTING);
	glDisable(GL_CULL_FACE);
	glDisable(GL_BLEND);
	glColor4f(1, 1, 1, 1);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_NORMAL_ARRAY);

	glEnable(GL_TEXTURE_2D);
	glff_bind_texture(tex);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);

	// godot-ports#42: rescale for a non-POT panorama texture (godot-ports#40
	// pads its real GL storage to the next POT size) -- pushed/popped so
	// this self-contained function can never leak a non-identity texture
	// matrix into the main pass that follows.
	float scale_u, scale_v;
	_get_tex_uv_scale_3d(tex, scale_u, scale_v);
	glMatrixMode(GL_TEXTURE);
	glPushMatrix();
	glLoadIdentity();
	if (scale_u != 1.0f || scale_v != 1.0f) {
		glScalef(scale_u, scale_v, 1.0f);
	}
	glMatrixMode(GL_MODELVIEW);

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(_SkyboxVertex), glff_client_ptr(&verts->ptr()[0].pos[0]));
	glTexCoordPointer(2, GL_FLOAT, sizeof(_SkyboxVertex), glff_client_ptr(&verts->ptr()[0].uv[0]));
	glff_draw_arrays(GL_TRIANGLES, 0, verts->size());

	glMatrixMode(GL_TEXTURE);
	glPopMatrix();
	glMatrixMode(GL_MODELVIEW);

	glDepthMask(GL_TRUE);
	glEnable(GL_DEPTH_TEST);
	glPopMatrix();
}

// Hard triplanar for SpatialMaterial "UV1 Triplanar". Godot blends three
// planar projections by pow(abs(NORMAL), sharpness); without a fragment
// stage this picks, per vertex, the single projection the normal faces
// most. Same projected coordinates as the generated shader:
//   pos = VERTEX * uv1_scale + uv1_offset, pos.y = -pos.y
//   X-facing: pos.zy * (-1, 1)   Y-facing: pos.xz   Z-facing: pos.xy
// Flat-shaded geometry (split normals) maps exactly; on smooth geometry the
// triangles where the dominant axis changes are stretched instead of
// blended. With world_vertex_coords (World Triplanar) VERTEX/NORMAL are in
// world space, so this runs per instance every frame either way.
static void _build_triplanar_uvs(PoolVector<Vector2> &triplanar_uvs, const RasterizerStorageGLFF::Surface *p_surface, const RasterizerStorageGLFF::Material *p_material, bool p_world, const Transform &p_world_transform) {
	Vector3 scale(1, 1, 1);
	Vector3 offset;
	if (p_material) {
		const Map<StringName, Variant>::Element *E = p_material->params.find("uv1_scale");
		if (E) {
			scale = E->get();
		}
		E = p_material->params.find("uv1_offset");
		if (E) {
			offset = E->get();
		}
	}

	int count = p_surface->vertices.size();
	if (triplanar_uvs.size() < count) {
		triplanar_uvs.resize(count);
	}

	PoolVector<Vector3>::Read vr = p_surface->vertices.read();
	PoolVector<Vector3>::Read nr;
	bool has_normals = p_surface->has_normals && p_surface->normals.size() >= count;
	if (has_normals) {
		nr = p_surface->normals.read();
	}
	Basis normal_basis = p_world_transform.basis.inverse().transposed();
	PoolVector<Vector2>::Write w = triplanar_uvs.write();

	for (int i = 0; i < count; i++) {
		Vector3 v = p_world ? p_world_transform.xform(vr[i]) : vr[i];
		Vector3 n = has_normals ? (p_world ? normal_basis.xform(nr[i]) : nr[i]) : Vector3(0, 0, 1);
		Vector3 pos = v * scale + offset;
		pos.y = -pos.y;

		float ax = Math::abs(n.x);
		float ay = Math::abs(n.y);
		float az = Math::abs(n.z);
		if (ax >= ay && ax >= az) {
			w[i] = Vector2(-pos.z, pos.y);
		} else if (ay >= az) {
			w[i] = Vector2(pos.x, pos.z);
		} else {
			w[i] = Vector2(pos.x, pos.y);
		}
	}
}

// Surfaces Godot puts in its transparent list: any non-mix blend mode, or
// translucent albedo / vertex alpha. These are drawn after all opaque
// geometry, back to front, without depth writes (GLES2's default
// depth_draw_opaque), and are not relit by the stencil-shadow pass.
// Vertex colours times the material albedo, cached on the surface. Godot
// multiplies COLOR into the albedo; GL_COLOR_MATERIAL (lit) and a plain
// colour array (unlit) would replace it instead.
// RGBA8, for glColorPointer(4, GL_UNSIGNED_BYTE, ...).
static const uint32_t *_surface_tinted_colors(RasterizerStorageGLFF::Surface *p_surface, const Color &p_albedo) {
	int n = p_surface->colors.size();
	if (!p_surface->colors_tint_valid || p_surface->colors_tint != p_albedo || p_surface->colors_tinted.size() != n) {
		p_surface->colors_tinted.resize(n);
		PoolVector<uint32_t>::Read r = p_surface->colors.read();
		uint32_t *w = p_surface->colors_tinted.ptrw();
		for (int i = 0; i < n; i++) {
			w[i] = glff_pack_rgba8(glff_unpack_rgba8(r[i]) * p_albedo);
		}
		p_surface->colors_tint = p_albedo;
		p_surface->colors_tint_valid = true;
	}
	return p_surface->colors_tinted.ptr();
}

// SpatialMaterial Distance Fade (Pixel Alpha): alpha from the distance
// between the camera and p_center, smoothstep(min, max, d). GLES2 does it
// per pixel; per object is close for anything but very large meshes.
static float _distance_fade_alpha(const RasterizerStorageGLFF::Material *p_mat, const RasterizerStorageGLFF::Shader *p_shader, const Vector3 &p_center, const Vector3 &p_cam_pos) {
	if (!p_mat || !p_shader || p_mat->ff_active || !p_shader->distance_fade_alpha) {
		return 1.0f;
	}
	float fade_min = 0.0f, fade_max = 10.0f;
	const Map<StringName, Variant>::Element *E = p_mat->params.find("distance_fade_min");
	if (E) {
		fade_min = E->get();
	}
	E = p_mat->params.find("distance_fade_max");
	if (E) {
		fade_max = E->get();
	}
	return CLAMP(Math::smoothstep(fade_min, fade_max, p_center.distance_to(p_cam_pos)), 0.0f, 1.0f);
}

// Depth writes for a surface, from render_mode depth_draw_* (default:
// opaque surfaces only).
static bool _surface_writes_depth(const RasterizerStorageGLFF::Shader *p_shader, bool p_translucent) {
	RasterizerStorageGLFF::Shader::DepthDrawMode mode = p_shader ? p_shader->depth_draw_mode : RasterizerStorageGLFF::Shader::DEPTH_DRAW_OPAQUE;
	switch (mode) {
		case RasterizerStorageGLFF::Shader::DEPTH_DRAW_ALWAYS:
			return true;
		case RasterizerStorageGLFF::Shader::DEPTH_DRAW_NEVER:
			return false;
		default:
			return !p_translucent;
	}
}

// SpatialMaterial Grow: vertices moved along their normals in object
// space, cached on the surface.
static const Vector3 *_surface_grown_vertices(RasterizerStorageGLFF::Surface *p_surface, float p_amount) {
	int n = p_surface->vertices.size();
	if (!p_surface->vertices_grown_valid || p_surface->vertices_grow_amount != p_amount || p_surface->vertices_grown.size() != n) {
		p_surface->vertices_grown.resize(n);
		PoolVector<Vector3>::Read vr = p_surface->vertices.read();
		PoolVector<Vector3>::Read nr = p_surface->normals.read();
		Vector3 *w = p_surface->vertices_grown.ptrw();
		bool has_normals = p_surface->has_normals && p_surface->normals.size() == n;
		for (int i = 0; i < n; i++) {
			w[i] = has_normals ? vr[i] + nr[i] * p_amount : vr[i];
		}
		p_surface->vertices_grow_amount = p_amount;
		p_surface->vertices_grown_valid = true;
	}
	return p_surface->vertices_grown.ptr();
}

// One draw of a mesh surface: its material, or one of that material's
// next_pass chain.
struct _GLFFSurfaceElement {
	int surface;
	RID material;
	bool base; // false for next_pass materials
};
static LocalVector<_GLFFSurfaceElement> _surface_elements;
static const int MAX_NEXT_PASS_DEPTH = 4;

// Normal maps with Dot3 combiners (any GL with texture_env_combine/dot3,
// cube maps and 5 texture units, e.g. Radeon 9550, GMA X3100). Only the
// primary directional light is bumped; every other light stays per-vertex.
// Per vertex, the light direction in tangent space goes in as texture
// coordinates into a normalization cube map (unit 0), which keeps the
// primary colour free for the normal GL lighting:
//   unit 0  cube map            -> L (tangent space, normalized)
//   unit 1  normal map          -> DOT3(N, L)
//   unit 2  constant            -> * sun colour * albedo colour
//   unit 3  primary colour      -> + ambient, other lights, emission
//   unit 4  albedo texture      -> * albedo
// Unit 3 is left out for the sun-only relight draw.

// 32x32 per face: each texel holds its own direction, normalized and
// biased to 0..1.
static GLuint _normalization_cube(RasterizerSceneGLFF *p_scene) {
	if (p_scene->normalization_cube_tex) {
		return p_scene->normalization_cube_tex;
	}
	const int size = 32;
	Vector<uint8_t> face;
	face.resize(size * size * 3);
	glGenTextures(1, &p_scene->normalization_cube_tex);
	glBindTexture(GL_TEXTURE_CUBE_MAP, p_scene->normalization_cube_tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	for (int f = 0; f < 6; f++) {
		uint8_t *w = face.ptrw();
		for (int y = 0; y < size; y++) {
			for (int x = 0; x < size; x++) {
				float sc = (x + 0.5f) / size * 2.0f - 1.0f;
				float tc = (y + 0.5f) / size * 2.0f - 1.0f;
				Vector3 v;
				switch (f) {
					case 0:
						v = Vector3(1, -tc, -sc);
						break; // +X
					case 1:
						v = Vector3(-1, -tc, sc);
						break; // -X
					case 2:
						v = Vector3(sc, 1, tc);
						break; // +Y
					case 3:
						v = Vector3(sc, -1, -tc);
						break; // -Y
					case 4:
						v = Vector3(sc, -tc, 1);
						break; // +Z
					default:
						v = Vector3(-sc, -tc, -1);
						break; // -Z
				}
				v.normalize();
				uint8_t *t = w + (y * size + x) * 3;
				t[0] = (uint8_t)CLAMP((v.x * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f);
				t[1] = (uint8_t)CLAMP((v.y * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f);
				t[2] = (uint8_t)CLAMP((v.z * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f);
			}
		}
		glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGB, size, size, 0, GL_RGB, GL_UNSIGNED_BYTE, face.ptr());
	}
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	RasterizerStorageGLFF::texture_mem_used += 6 * size * size * 3;
	return p_scene->normalization_cube_tex;
}

// Per-vertex light vector in tangent space (T.L, B.L, N.L), cached on the
// surface for one object-space light direction. normal_scale scales the
// normal map's x/y (exact for the common 1 and -1).
static const Vector3 *_surface_dot3_light(RasterizerStorageGLFF::Surface *p_surface, const Vector3 &p_light_obj, float p_normal_scale) {
	int n = p_surface->tangents.size();
	if (!p_surface->dot3_light_valid || p_surface->dot3_light_dir != p_light_obj || p_surface->dot3_normal_scale != p_normal_scale || p_surface->dot3_light.size() != n) {
		p_surface->dot3_light.resize(n);
		PoolVector<Vector3>::Read nr = p_surface->normals.read();
		const Vector3 *t = p_surface->tangents.ptr();
		const float *sign = p_surface->tangent_signs.ptr();
		Vector3 *w = p_surface->dot3_light.ptrw();
		for (int i = 0; i < n; i++) {
			Vector3 b = nr[i].cross(t[i]) * sign[i];
			w[i] = Vector3(t[i].dot(p_light_obj) * p_normal_scale, b.dot(p_light_obj) * p_normal_scale, nr[i].dot(p_light_obj));
		}
		p_surface->dot3_light_dir = p_light_obj;
		p_surface->dot3_normal_scale = p_normal_scale;
		p_surface->dot3_light_valid = true;
	}
	return p_surface->dot3_light.ptr();
}

static void _dot3_select_unit(int p_unit) {
	glActiveTexture(GL_TEXTURE0 + p_unit);
	glClientActiveTexture(GL_TEXTURE0 + p_unit);
}

static void _dot3_combine(GLenum p_rgb_func, GLenum p_src0, GLenum p_src1, GLenum p_alpha_func, GLenum p_alpha_src0, GLenum p_alpha_src1, float p_scale) {
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
	glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, p_rgb_func);
	glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, p_src0);
	glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
	glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, p_src1);
	glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
	glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, p_alpha_func);
	glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, p_alpha_src0);
	glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA, GL_SRC_ALPHA);
	glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_ALPHA, p_alpha_src1);
	glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_ALPHA, GL_SRC_ALPHA);
	glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, p_scale);
	glTexEnvf(GL_TEXTURE_ENV, GL_ALPHA_SCALE, 1.0f);
}

// Sets units 0..3 (or 0..4 with an albedo texture) for a Dot3 draw; the
// vertex arrays are set by the caller. p_add_primary false: sun only.
static void _setup_dot3_units(RasterizerSceneGLFF *p_scene, RasterizerStorageGLFF::Surface *p_surface, RasterizerStorageGLFF::Texture *p_normal_tex, RasterizerStorageGLFF::Texture *p_albedo_tex, const Color &p_sun_albedo, bool p_add_primary, const Vector2 &p_uv_scale, const Vector2 &p_uv_offset, const Vector3 &p_light_obj, float p_normal_scale, const Vector2 *p_client_uvs) {
	GLuint cube = _normalization_cube(p_scene);

	// Unit 0: tangent-space light vector, normalized by the cube map.
	_dot3_select_unit(0);
	glDisable(GL_TEXTURE_2D);
	glEnable(GL_TEXTURE_CUBE_MAP);
	glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
	_dot3_combine(GL_REPLACE, GL_TEXTURE, GL_TEXTURE, GL_REPLACE, GL_PRIMARY_COLOR, GL_PRIMARY_COLOR, 1.0f);
	_set_tex_matrix_scale(nullptr);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(3, GL_FLOAT, 0, glff_client_ptr(_surface_dot3_light(p_surface, p_light_obj, p_normal_scale)));

	// Unit 1: N.L.
	_dot3_select_unit(1);
	glEnable(GL_TEXTURE_2D);
	glff_bind_texture(p_normal_tex);
	_dot3_combine(GL_DOT3_RGB, GL_TEXTURE, GL_PREVIOUS, GL_REPLACE, GL_PREVIOUS, GL_PREVIOUS, 1.0f);
	_set_tex_matrix_uv(p_normal_tex, p_uv_scale, p_uv_offset);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, glff_surface_stride(p_surface, RasterizerStorageGLFF::GLFF_ARRAY_UV), glff_surface_ptr(p_surface, RasterizerStorageGLFF::GLFF_ARRAY_UV, p_client_uvs));

	// Unit 2: * sun colour * albedo colour. Stages clamp to 0..1, so
	// brighter constants go through RGB_SCALE.
	_dot3_select_unit(2);
	glEnable(GL_TEXTURE_2D); // needs a texture to run; it isn't sampled
	glff_bind_texture(p_normal_tex);
	float m = MAX(p_sun_albedo.r, MAX(p_sun_albedo.g, p_sun_albedo.b));
	float scale = m > 2.0f ? 4.0f : (m > 1.0f ? 2.0f : 1.0f);
	GLfloat constant[4] = { MIN(p_sun_albedo.r / scale, 1.0f), MIN(p_sun_albedo.g / scale, 1.0f), MIN(p_sun_albedo.b / scale, 1.0f), 1.0f };
	glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, constant);
	_dot3_combine(GL_MODULATE, GL_PREVIOUS, GL_CONSTANT, GL_REPLACE, GL_PREVIOUS, GL_PREVIOUS, scale);
	_set_tex_matrix_scale(nullptr);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);

	int unit = 3;
	if (p_add_primary) {
		// Unit 3: + per-vertex lighting (ambient, other lights, emission).
		_dot3_select_unit(3);
		glEnable(GL_TEXTURE_2D);
		glff_bind_texture(p_normal_tex);
		_dot3_combine(GL_ADD, GL_PREVIOUS, GL_PRIMARY_COLOR, GL_REPLACE, GL_PREVIOUS, GL_PREVIOUS, 1.0f);
		_set_tex_matrix_scale(nullptr);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		unit = 4;
	}

	if (p_albedo_tex) {
		_dot3_select_unit(unit);
		glEnable(GL_TEXTURE_2D);
		glff_bind_texture(p_albedo_tex);
		_dot3_combine(GL_MODULATE, GL_PREVIOUS, GL_TEXTURE, GL_MODULATE, GL_PREVIOUS, GL_TEXTURE, 1.0f);
		_set_tex_matrix_uv(p_albedo_tex, p_uv_scale, p_uv_offset);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, glff_surface_stride(p_surface, RasterizerStorageGLFF::GLFF_ARRAY_UV), glff_surface_ptr(p_surface, RasterizerStorageGLFF::GLFF_ARRAY_UV, p_client_uvs));
	}
	_dot3_select_unit(0);
}

// Units back to the single-texture state everything else expects.
static void _reset_dot3_units() {
	for (int u = DOT3_UNITS - 1; u >= 0; u--) {
		_dot3_select_unit(u);
		glDisable(GL_TEXTURE_CUBE_MAP);
		if (u > 0) {
			glDisable(GL_TEXTURE_2D);
		}
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 1.0f);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		_set_tex_matrix_scale(nullptr);
	}
}

// Object-space direction towards the light, for the tangent frame
// (inverse, not transpose: scaled objects stay right). Zero if degenerate.
static Vector3 _dot3_light_object_space(const Transform &p_transform, const Vector3 &p_dir_world) {
	real_t det = p_transform.basis.determinant();
	if (Math::is_zero_approx(det)) {
		return Vector3();
	}
	return p_transform.basis.inverse().xform(p_dir_world).normalized();
}

// The material's normal map texture, if it has a usable one.
static RasterizerStorageGLFF::Texture *_material_normal_texture(RasterizerStorageGLFF *p_storage, const RasterizerStorageGLFF::Material *p_mat) {
	const Map<StringName, Variant>::Element *E = p_mat->params.find("texture_normal");
	if (!E || E->get().get_type() == Variant::NIL) {
		return nullptr;
	}
	RasterizerStorageGLFF::Texture *t = p_storage->texture_owner.getornull(RID(E->get()));
	return t ? t->get_ptr() : nullptr;
}

static float _material_normal_scale(const RasterizerStorageGLFF::Material *p_mat) {
	const Map<StringName, Variant>::Element *E = p_mat->params.find("normal_scale");
	return E ? (float)E->get() : 1.0f;
}

static bool _surface_is_translucent(const RasterizerStorageGLFF::Material *p_mat, const RasterizerStorageGLFF::Shader *p_shader, const RasterizerStorageGLFF::Surface *p_surface) {
	if (p_mat && p_mat->ff_active) {
		return p_mat->ff_blend_mode != RasterizerStorageGLFF::GLFF_BLEND_MIX || p_mat->albedo.a < 0.999f;
	}
	if (p_shader && p_shader->blend_mode != RasterizerStorageGLFF::GLFF_BLEND_MIX) {
		return true;
	}
	if (p_mat && p_mat->albedo.a < 0.999f) {
		return true;
	}
	if (p_shader && (p_shader->distance_fade_alpha || p_shader->alpha_blend)) {
		return true;
	}
	return p_shader && p_shader->alpha_from_vertex_color && p_surface->has_colors;
}

// SpatialMaterial metallic as GLES2/3 apply it to the material: the
// "metallic" parameter times its texture in the chosen channel. Without
// per-texel lookups (one texture unit on the oldest targets) the texture's
// average stands in; compressed textures have none and count as 1.
static float _material_metallic(RasterizerStorageGLFF *p_storage, const RasterizerStorageGLFF::Material *p_mat) {
	if (!p_mat || p_mat->ff_active) {
		return 0.0f;
	}
	const Map<StringName, Variant>::Element *E = p_mat->params.find("metallic");
	float metallic = E ? (float)E->get() : 0.0f;
	if (metallic <= 0.0f) {
		return 0.0f;
	}
	E = p_mat->params.find("texture_metallic");
	if (E && E->get().get_type() != Variant::NIL) {
		RasterizerStorageGLFF::Texture *t = p_storage->texture_owner.getornull(RID(E->get()));
		t = t ? t->get_ptr() : nullptr;
		if (t && t->average_valid) {
			Plane channel(1, 0, 0, 0); // TEXTURE_CHANNEL_RED, SpatialMaterial's default
			const Map<StringName, Variant>::Element *C = p_mat->params.find("metallic_texture_channel");
			if (C && C->get().get_type() == Variant::PLANE) {
				channel = C->get();
			}
			const Color &a = t->average;
			metallic *= a.r * channel.normal.x + a.g * channel.normal.y + a.b * channel.normal.z + a.a * channel.d;
		}
	}
	return CLAMP(metallic, 0.0f, 1.0f);
}

// GLES2/3 scale diffuse and ambient light by 1 - metallic (metals reflect,
// they don't scatter): GL_DIFFUSE / GL_AMBIENT for a lit surface, alpha kept.
static void _material_diffuse_ambient(RasterizerStorageGLFF *p_storage, const RasterizerStorageGLFF::Material *p_mat, const Color &p_albedo, GLfloat r_diffuse[4]) {
	float k = 1.0f - _material_metallic(p_storage, p_mat);
	r_diffuse[0] = p_albedo.r * k;
	r_diffuse[1] = p_albedo.g * k;
	r_diffuse[2] = p_albedo.b * k;
	r_diffuse[3] = p_albedo.a;
}

// GLES2 reflects the environment background into every shaded surface:
// without a sky, specular_light = bg_color * bg_energy, scaled by its
// environment-BRDF curve (scene.glsl, "environment BRDF approximation").
// This returns that scale for a material, evaluated at ndotv = 0.5 since
// GLFF has no per-pixel view angle. Added via GL_EMISSION, so it isn't
// multiplied by albedo again (GLES2's F already includes albedo for metals).
static Color _env_specular_weight(RasterizerStorageGLFF *p_storage, const RasterizerStorageGLFF::Material *p_mat, const Color &p_albedo) {
	float roughness = 1.0f;
	float specular = 0.5f;
	float metallic = 0.0f;
	if (p_mat) {
		roughness = p_mat->roughness;
		specular = p_mat->specular;
		metallic = _material_metallic(p_storage, p_mat);
	}
	const float ndotv = 0.5f;
	const float fresnel = 0.03125f; // pow(1 - ndotv, 5)
	float dielectric = 0.16f * specular * specular;
	float f0[3] = {
		Math::lerp(dielectric, p_albedo.r, metallic),
		Math::lerp(dielectric, p_albedo.g, metallic),
		Math::lerp(dielectric, p_albedo.b, metallic)
	};

	// c0 = (-1.0, -0.0275, -0.572, 0.022), c1 = (1.0, 0.0425, 1.04, -0.04)
	float rx = roughness * -1.0f + 1.0f;
	float ry = roughness * -0.0275f + 0.0425f;
	float rz = roughness * -0.572f + 1.04f;
	float rw = roughness * 0.022f - 0.04f;
	float a004 = MIN(rx * rx, Math::pow(2.0f, -9.28f * ndotv)) * rx + ry;
	float env_x = -1.04f * a004 + rz;
	float env_y = 1.04f * a004 + rw;

	float w[3];
	for (int i = 0; i < 3; i++) {
		float F = f0[i] + (MAX(1.0f - roughness, f0[i]) - f0[i]) * fresnel;
		w[i] = MAX(env_x * F + env_y, 0.0f);
	}
	return Color(w[0], w[1], w[2], 1.0f);
}

// godot-ports#31: whole-framebuffer glow/bloom. Fixed-function GL 1.2 has no
// shaders and no framebuffer objects, so this can't be a real HDR threshold
// pass -- it's the classic "capture the frame, force-sample a blurry small
// mip, blend it back additively" trick instead: cheap, texture-only, and
// entirely expressible with glCopyTexImage2D + GL_SGIS_generate_mipmap +
// GL_TEXTURE_BASE_LEVEL/MAX_LEVEL, all of which are present in this project's
// GL 1.2 floor (see has_generate_mipmap's capability comment in the header).
// Deliberately no threshold/luminance-cap/HDR-bleed support (environment_set_
// glow() ignores those params) -- everything above the ambient/opaque scene
// bleeds into the blur uniformly, which reads close enough to "glow" for
// this driver's vintage-hardware target and needs zero per-pixel math.
static int _next_pot(int p_value) {
	int p = 1;
	while (p < p_value) {
		p <<= 1;
	}
	return p;
}

// How strongly the blurred frame is blended back. GLES2's first glow pass
// weights each pixel by max(smoothstep(hdr_threshold, hdr_threshold +
// hdr_scale, luminance), bloom), then the result is scaled by strength per
// level and by intensity, summed over the enabled levels. GLFF renders LDR,
// so luminance never exceeds 1.0; without per-pixel math the weight at
// luminance 1.0 is used for the whole frame. That's exact for bloom, and an
// overestimate for darker pixels when hdr_threshold is below 1. With the
// default threshold (1.0) and bloom 0 the result is 0, the same as GLES2,
// which is also LDR.
float RasterizerSceneGLFF::_get_glow_amount(const Environment *p_env) {
	int levels = 0;
	for (int i = 0; i < 7; i++) {
		if (p_env->glow_level_flags & (1 << i)) {
			levels++;
		}
	}
	if (levels == 0) {
		return 0.0f;
	}

	float scale = MAX(p_env->glow_hdr_scale, 0.0001f);
	float x = CLAMP((1.0f - p_env->glow_hdr_threshold) / scale, 0.0f, 1.0f);
	float hdr_weight = x * x * (3.0f - 2.0f * x); // smoothstep
	float feedback = MAX(hdr_weight, p_env->glow_bloom);

	return feedback * p_env->glow_strength * p_env->glow_intensity * levels;
}

// Full-target quad (ortho 0..1) sampling the bound texture over
// p_uv0..p_uv1, shifted by p_offset.
static void _glow_quad(const Vector2 &p_uv0, const Vector2 &p_uv1, const Vector2 &p_offset = Vector2()) {
	const GLfloat pos[8] = { 0, 0, 1, 0, 1, 1, 0, 1 };
	float u0 = p_uv0.x + p_offset.x, v0 = p_uv0.y + p_offset.y;
	float u1 = p_uv1.x + p_offset.x, v1 = p_uv1.y + p_offset.y;
	const GLfloat uv[8] = { u0, v0, u1, v0, u1, v1, u0, v1 };
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, glff_client_ptr(pos));
	glTexCoordPointer(2, GL_FLOAT, 0, glff_client_ptr(uv));
	glff_draw_arrays(GL_TRIANGLE_FAN, 0, 4);
}

bool RasterizerSceneGLFF::_glow_fbo_prepare(int p_w, int p_h) {
	if (glow_fbo[0] && glow_fbo_w == p_w && glow_fbo_h == p_h) {
		return glow_fbo_ok;
	}
	if (!glow_fbo[0]) {
		glGenFramebuffersEXT(2, glow_fbo);
		glGenTextures(2, glow_fbo_tex);
	}
	glow_fbo_w = p_w;
	glow_fbo_h = p_h;
	glow_fbo_ok = true;
	GLuint prev = RasterizerStorageGLFF::bound_framebuffer;
	for (int i = 0; i < 2; i++) {
		glBindTexture(GL_TEXTURE_2D, glow_fbo_tex[i]);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1000);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, p_w, p_h, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
		RasterizerStorageGLFF::bind_framebuffer(glow_fbo[i]);
		glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, glow_fbo_tex[i], 0);
		if (glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) != GL_FRAMEBUFFER_COMPLETE_EXT) {
			glow_fbo_ok = false;
		}
	}
	RasterizerStorageGLFF::bind_framebuffer(prev);
	glBindTexture(GL_TEXTURE_2D, 0);
	RasterizerStorageGLFF::track_texture_mem(glow_fbo_mem, RasterizerStorageGLFF::estimate_gl_mem(p_w, p_h, GL_RGB, true) + RasterizerStorageGLFF::estimate_gl_mem(p_w, p_h, GL_RGB, false));
	if (!glow_fbo_ok) {
		print_verbose("GLFF: glow framebuffer objects incomplete, using mipmap glow.");
	}
	return glow_fbo_ok;
}

// Glow with framebuffer objects, closer to GLES2 than the mipmap trick:
//  1. bright pass into [0] at 1/4 size (capture mip 2):
//     max(colour x bloom, (colour - hdr_threshold) / hdr_scale)
//     -- the threshold part per channel with REVERSE_SUBTRACT and MAX
//     blending, where available (GLES2 gates on luminance instead);
//  2. 5-tap Gaussian blur, horizontal [0] -> [1], vertical [1] -> [0];
//  3. mipmaps of [0]: glow level n (1/2^n size) is mip n - 2.
// Leaves the previous framebuffer, viewport and projection as found.
// r_content_uv: the part of [0] holding the frame.
bool RasterizerSceneGLFF::_glow_fbo_blur(const Environment *p_env, int p_pot_w, int p_pot_h, int p_vp_w, int p_vp_h, float p_u_max, float p_v_max, Vector2 &r_content_uv) {
	int a_w = MAX(1, p_pot_w >> 2);
	int a_h = MAX(1, p_pot_h >> 2);
	if (!_glow_fbo_prepare(a_w, a_h)) {
		return false;
	}
	int c_w = MAX(1, (p_vp_w + 3) >> 2);
	int c_h = MAX(1, (p_vp_h + 3) >> 2);
	r_content_uv = Vector2((float)c_w / a_w, (float)c_h / a_h);
	GLuint prev_fbo = RasterizerStorageGLFF::bound_framebuffer;
	GLint prev_viewport[4];
	glGetIntegerv(GL_VIEWPORT, prev_viewport);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0, 0, 0, 1);

	int capture_level = 0;
	for (int w = p_pot_w, h = p_pot_h; capture_level < 2 && w > 1 && h > 1; w >>= 1, h >>= 1) {
		capture_level++;
	}
	const Vector2 capture_uv(p_u_max, p_v_max);

	// 1. Bright pass.
	RasterizerStorageGLFF::bind_framebuffer(glow_fbo[0]);
	glViewport(0, 0, c_w, c_h);
	glClear(GL_COLOR_BUFFER_BIT);
	glBindTexture(GL_TEXTURE_2D, glow_capture_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, capture_level);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, capture_level);
	glDisable(GL_BLEND);
	float bloom = CLAMP(p_env->glow_bloom, 0.0f, 1.0f);
	if (bloom > 0.0f) {
		glColor4f(bloom, bloom, bloom, 1.0f);
		_glow_quad(Vector2(), capture_uv);
	}
	float threshold = MAX(p_env->glow_hdr_threshold, 0.0f);
	if (threshold < 1.0f && RasterizerStorageGLFF::blend_minmax_subtract_supported) {
		// [1] = max(colour - threshold, 0)
		RasterizerStorageGLFF::bind_framebuffer(glow_fbo[1]);
		glClear(GL_COLOR_BUFFER_BIT);
		glColor4f(1, 1, 1, 1);
		_glow_quad(Vector2(), capture_uv);
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE);
		glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
		glDisable(GL_TEXTURE_2D);
		glColor4f(threshold, threshold, threshold, 1.0f);
		_glow_quad(Vector2(), capture_uv);
		glEnable(GL_TEXTURE_2D);
		// [0] = max([0], [1] / hdr_scale)
		RasterizerStorageGLFF::bind_framebuffer(glow_fbo[0]);
		glBlendEquation(GL_MAX);
		float k = 1.0f / MAX(p_env->glow_hdr_scale, 0.01f);
		float scale = k > 2.0f ? 4.0f : (k > 1.0f ? 2.0f : 1.0f);
		if (scale > 1.0f) {
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
			glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
			glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
			glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
			glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_PRIMARY_COLOR);
			glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
			glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, scale);
		}
		float c = MIN(k / scale, 1.0f);
		glColor4f(c, c, c, 1.0f);
		glBindTexture(GL_TEXTURE_2D, glow_fbo_tex[1]);
		_glow_quad(Vector2(), r_content_uv);
		if (scale > 1.0f) {
			glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 1.0f);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		}
		glBlendEquation(GL_FUNC_ADD);
		glDisable(GL_BLEND);
	}
	glBindTexture(GL_TEXTURE_2D, glow_capture_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1000);

	// 2. Blur.
	static const float weights[5] = { 0.0625f, 0.25f, 0.375f, 0.25f, 0.0625f };
	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE);
	for (int dir = 0; dir < 2; dir++) {
		RasterizerStorageGLFF::bind_framebuffer(glow_fbo[dir == 0 ? 1 : 0]);
		glClear(GL_COLOR_BUFFER_BIT);
		glBindTexture(GL_TEXTURE_2D, glow_fbo_tex[dir == 0 ? 0 : 1]);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
		Vector2 step = dir == 0 ? Vector2(1.0f / a_w, 0.0f) : Vector2(0.0f, 1.0f / a_h);
		for (int t = 0; t < 5; t++) {
			glColor4f(weights[t], weights[t], weights[t], 1.0f);
			_glow_quad(Vector2(), r_content_uv, step * (float)(t - 2));
		}
	}
	glDisable(GL_BLEND);
	glColor4f(1, 1, 1, 1);

	// 3. Mipmaps for the levels.
	glBindTexture(GL_TEXTURE_2D, glow_fbo_tex[0]);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1000);
	glGenerateMipmapEXT(GL_TEXTURE_2D);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);

	RasterizerStorageGLFF::bind_framebuffer(prev_fbo);
	glViewport(prev_viewport[0], prev_viewport[1], prev_viewport[2], prev_viewport[3]);
	return true;
}

void RasterizerSceneGLFF::_draw_glow(float p_amount, VS::EnvironmentGlowBlendMode p_blend_mode, const Environment *p_env) {
	if (!has_generate_mipmap || p_amount <= 0.001f) {
		return;
	}

	GLint viewport[4];
	glGetIntegerv(GL_VIEWPORT, viewport);
	int vp_w = viewport[2];
	int vp_h = viewport[3];
	if (vp_w <= 0 || vp_h <= 0) {
		return;
	}

	// This driver (a real, live-tested finding on G4/RV250 -- confirmed via
	// glGetError() returning GL_INVALID_VALUE, not a spec assumption)
	// rejects glCopyTexImage2D at the viewport's actual size whenever
	// either dimension isn't a power of two (a 2002-era chip, predating
	// GL_ARB_texture_non_power_of_two). The standard fix: allocate the
	// texture once at POT size via glTexImage2D (a plain empty allocation,
	// no capture involved, so its size is unconstrained), then update just
	// the used bottom-left sub-rectangle every frame via
	// glCopyTexSubImage2D, which has no such POT requirement. Sample only
	// that sub-rectangle's UV range thereafter (see quad_uv below) --
	// never the full [0,1] range, which would also pull in the unused
	// (undefined) padding this texture carries whenever vp_w/vp_h aren't
	// already POT.
	int pot_w = _next_pot(vp_w);
	int pot_h = _next_pot(vp_h);

	if (glow_capture_tex == 0) {
		glGenTextures(1, &glow_capture_tex);
	}
	glBindTexture(GL_TEXTURE_2D, glow_capture_tex);

	if (pot_w != glow_capture_pot_w || pot_h != glow_capture_pot_h) {
		glow_capture_pot_w = pot_w;
		glow_capture_pot_h = pot_h;
		glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP_SGIS, GL_TRUE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, pot_w, pot_h, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
		RasterizerStorageGLFF::track_texture_mem(glow_capture_mem, RasterizerStorageGLFF::estimate_gl_mem(pot_w, pot_h, GL_RGB, true));
	}

	// Capturing into a texture with GL_GENERATE_MIPMAP_SGIS enabled makes
	// the driver regenerate the entire mip chain as a side effect of this
	// call -- a real box-filtered downsample series, "for free."
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, viewport[0], viewport[1], vp_w, vp_h);

	// Force sampling from a small mip level instead of level 0 -- this is
	// what actually produces the blur; ordinary GL_LINEAR magnification of
	// a tiny image back up to full-screen size does the rest. Deliberately
	// shallow (capped at 3, i.e. 1/8th resolution) rather than descending
	// as deep as possible, matching this same live-tested caution as the
	// POT fix above: this 2002-era driver's GL_SGIS_generate_mipmap chain
	// is not assumed trustworthy many levels down without hardware
	// verification, and a shallow level still gives a visible, if softer,
	// bloom.
	int level = 0;
	int w = pot_w, h = pot_h;
	while (level < 3 && w > 2 && h > 2) {
		level++;
		w >>= 1;
		h >>= 1;
	}
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, level);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, level);

	glMatrixMode(GL_PROJECTION);
	glPushMatrix();
	glLoadIdentity();
	glOrtho(0, 1, 0, 1, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glPushMatrix();
	glLoadIdentity();

	glDisable(GL_DEPTH_TEST);
	glDepthMask(GL_FALSE);
	glDisable(GL_LIGHTING);
	glDisable(GL_CULL_FACE);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_NORMAL_ARRAY);

	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

	// With framebuffer objects: thresholded, blurred levels (see
	// _glow_fbo_blur()); the amount is then strength x intensity per
	// enabled level, since bloom/threshold were applied per pixel.
	Vector2 fbo_uv;
	bool fbo_glow = p_env && glow_fbo_enabled && RasterizerStorageGLFF::fbo_supported && _glow_fbo_blur(p_env, pot_w, pot_h, vp_w, vp_h, (float)vp_w / pot_w, (float)vp_h / pot_h, fbo_uv);
	if (fbo_glow) {
		p_amount = p_env->glow_strength * p_env->glow_intensity;
		glBindTexture(GL_TEXTURE_2D, glow_fbo_tex[0]);
	} else {
		glBindTexture(GL_TEXTURE_2D, glow_capture_tex);
	}

	// Blend-mode approximations (dst = scene, src = glow):
	//   additive:  dst + src                 (GL_ONE, GL_ONE)
	//   screen:    dst + src * (1 - dst)     (exact)
	//   softlight: dst + 0.5 * src * dst     (brightens mids, not blacks,
	//              roughly like Godot's softlight for small glow values)
	//   replace:   src
	float amount = CLAMP(p_amount, 0.0f, 4.0f);
	glEnable(GL_BLEND);
	glBlendEquation(GL_FUNC_ADD);
	switch (p_blend_mode) {
		case VS::GLOW_BLEND_MODE_SCREEN: {
			glBlendFunc(GL_ONE_MINUS_DST_COLOR, GL_ONE);
		} break;
		case VS::GLOW_BLEND_MODE_SOFTLIGHT: {
			glBlendFunc(GL_DST_COLOR, GL_ONE);
			amount *= 0.5f;
		} break;
		case VS::GLOW_BLEND_MODE_REPLACE: {
			glBlendFunc(GL_ONE, GL_ZERO);
			amount = MIN(amount, 1.0f);
		} break;
		default: {
			glBlendFunc(GL_ONE, GL_ONE);
		} break;
	}
	// Vertex colours clamp to 1.0, so amounts above 1 take extra passes.
	int passes = MAX(1, (int)Math::ceil(amount));
	float per_pass = amount / passes;
	glColor4f(per_pass, per_pass, per_pass, 1.0f);
	// The capture is RGB (alpha reads as 1), so an additive pass would make
	// a transparent Viewport fully opaque. Glow only adds colour.
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);

	// UVs sample only the real (bottom-left) sub-rectangle actually
	// written by glCopyTexSubImage2D above, not the full [0,1] range --
	// the rest of this POT-sized texture is unused padding.
	float u_max = (float)vp_w / (float)pot_w;
	float v_max = (float)vp_h / (float)pot_h;
	const GLfloat quad_pos[8] = { 0, 0, 1, 0, 1, 1, 0, 1 };
	const GLfloat quad_uv[8] = { 0, 0, u_max, 0, u_max, v_max, 0, v_max };
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	if (fbo_glow) {
		int max_mip = 0;
		for (int mw = glow_fbo_w, mh = glow_fbo_h; mw > 1 || mh > 1; mw = MAX(1, mw >> 1), mh = MAX(1, mh >> 1)) {
			max_mip++;
		}
		bool first = true;
		for (int n = 0; n < 7; n++) {
			if (!(p_env->glow_level_flags & (1 << n))) {
				continue;
			}
			// Level n + 1 is 1/2^(n+1) of the frame; [0] is 1/4.
			int mip = CLAMP(n - 1, 0, max_mip);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, mip);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, mip);
			for (int i = 0; i < passes; i++) {
				_glow_quad(Vector2(), fbo_uv);
				if (first && p_blend_mode == VS::GLOW_BLEND_MODE_REPLACE) {
					glBlendFunc(GL_ONE, GL_ONE); // later levels add
				}
				first = false;
			}
		}
	} else {
		glVertexPointer(2, GL_FLOAT, 0, glff_client_ptr(quad_pos));
		glTexCoordPointer(2, GL_FLOAT, 0, glff_client_ptr(quad_uv));
		for (int i = 0; i < passes; i++) {
			glff_draw_arrays(GL_TRIANGLE_FAN, 0, 4);
		}
	}

	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glDisable(GL_BLEND);
	glColor4f(1, 1, 1, 1);

	// Reset the mip clamp back to the full chain -- this texture object is
	// reused frame to frame (recaptured, not recreated), so a stale forced-
	// small-mip range must not survive past this draw.
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1000);

	glMatrixMode(GL_PROJECTION);
	glPopMatrix();
	glMatrixMode(GL_MODELVIEW);
	glPopMatrix();

	glDepthMask(GL_TRUE);
	glEnable(GL_DEPTH_TEST);
}

// godot-ports#26: real two-pass (Heidmann/"z-pass") stencil shadow volumes
// for exactly one primary shadow-casting DirectionalLight -- see this
// issue's own reopened success criteria for the full scope statement.
// Everything below is real, working geometry construction + GL state, not
// a spike: verified live on G4/RV250 (see render_scene()'s own call site
// comment further down for the frame-level integration).
//
// _build_shadow_volume_triangles() builds a CLOSED volume (front cap +
// extruded silhouette side walls + reverse-wound back cap) in the
// SURFACE's own object space, given the light direction already converted
// to that same object space (mirrors godot-ports#38's own Dot3-dynamic-
// light object-space conversion, same reasoning: direction vectors are
// scale/translation-independent, so this avoids re-transforming every
// vertex to world space just to build shadow geometry). Capping is
// REQUIRED for z-pass to count correctly -- it's not an optional nicety,
// unlike a z-fail ("Carmack's Reverse") implementation, which trades the
// capping requirement for a stencil-wrap requirement this GL 1.2 hardware
// doesn't reliably have without an unchecked extension. Known, documented
// limitation of z-pass specifically: if the CAMERA itself ends up inside a
// shadow volume, the near clip plane can clip away part of the volume's
// own front cap and the stencil count goes wrong for that frame -- not
// fixed this pass (z-fail avoids it but isn't a small change on this
// hardware); acceptable for the scoped single-primary-light/simple-content
// case this issue targets.
// godot-ports#26 perf fix: builds (once, cached on the Surface -- see
// RasterizerStorageGLFF::Surface::shadow_tri_indices/shadow_edges) the
// mesh-topology-only edge adjacency this function used to rebuild from
// scratch every single call. Purely a function of vertex/index data, never
// the light direction, so it's safe to share across every instance/every
// frame that uses this surface until the underlying data changes
// (invalidated in _decode_surface_arrays()).
// A transform with negative determinant (an odd number of negative scale
// axes) mirrors the mesh, which reverses its triangle winding on screen.
// Godot's renderers flip the front face for such instances; GLFF's
// convention is GL_CW front (see initialize()), so mirrored instances use
// GL_CCW. Call before drawing, and _restore_front_face() after.
static _FORCE_INLINE_ void _set_front_face_for(const Basis &p_basis) {
	glFrontFace(p_basis.determinant() < 0 ? GL_CCW : GL_CW);
}
static _FORCE_INLINE_ void _restore_front_face() {
	glFrontFace(GL_CW);
}

// Depth fog through GL_FOG (GL_LINEAR on eye depth). Godot's amount is
// pow(smoothstep(begin, end, d), curve) * density (fog colour alpha); the
// linear ramp is fitted to reach half of that at the same distance and the
// full density at `end`. Like GLES2's additive light passes, additive
// passes fog towards black, and the multiplying lightmap pass towards
// white, so fog isn't applied twice.
//
// Height fog needs a per-vertex fog coordinate (EXT_fog_coord / GL 1.4).
// With it enabled, every 3D draw computes GLES2's per-vertex amount on the
// CPU -- max(depth amount, height amount) -- and feeds it as the fog
// coordinate through GL_LINEAR 0..1 (factor = 1 - amount). Depth fog is
// then exact too. Without fog coordinates height fog isn't drawn.
#define GLFF_FOG_COORDINATE_SOURCE 0x8450
#define GLFF_FOG_COORDINATE 0x8451
#define GLFF_FRAGMENT_DEPTH 0x8452
#define GLFF_FOG_COORDINATE_ARRAY 0x8457
enum _GLFFFogColor {
	GLFF_FOG_COLOR_ENV,
	GLFF_FOG_COLOR_BLACK,
	GLFF_FOG_COLOR_WHITE,
};
static bool _fog_active = false;
static GLfloat _fog_env_color[4] = { 0, 0, 0, 1 };

static bool _fog_height_fog_setting = true;
static struct {
	bool on = false; // fog coordinates in use this frame
	bool array_on = false;
	bool depth = false;
	bool height = false;
	Vector3 cam_origin;
	float depth_begin = 0, depth_end = 1, depth_curve = 1, density = 1;
	float height_min = 0, height_max = 1, height_curve = 1;
	LocalVector<GLfloat> coords;
} _fog_coord;

static _FORCE_INLINE_ float _fog_smoothstep(float p_from, float p_to, float p_x) {
	float d = p_to - p_from;
	if (Math::is_zero_approx(d)) {
		return p_x < p_from ? 0.0f : 1.0f;
	}
	float t = CLAMP((p_x - p_from) / d, 0.0f, 1.0f);
	return t * t * (3.0f - 2.0f * t);
}

static _FORCE_INLINE_ float _fog_curve(float p_x, float p_curve) {
	return p_curve == 1.0f ? p_x : Math::pow(p_x, p_curve);
}

// Fog coordinates for p_count vertices drawn with p_world (object to
// world). Call after the vertex pointer is set, before drawing; the array
// stays enabled until _fog_unbind_coords() or the next bind.
static void _fog_bind_coords(const Vector3 *p_vertices, int p_count, const Transform &p_world) {
	if (!_fog_coord.on || p_count <= 0) {
		return;
	}
	if ((int)_fog_coord.coords.size() < p_count) {
		_fog_coord.coords.resize(p_count);
	}
	GLfloat *out = _fog_coord.coords.ptr();
	for (int i = 0; i < p_count; i++) {
		Vector3 w = p_world.xform(p_vertices[i]);
		float amount = 0.0f;
		if (_fog_coord.depth) {
			float z = _fog_smoothstep(_fog_coord.depth_begin, _fog_coord.depth_end, w.distance_to(_fog_coord.cam_origin));
			amount = _fog_curve(z, _fog_coord.depth_curve) * _fog_coord.density;
		}
		if (_fog_coord.height) {
			amount = MAX(amount, _fog_curve(_fog_smoothstep(_fog_coord.height_min, _fog_coord.height_max, w.y), _fog_coord.height_curve));
		}
		out[i] = amount;
	}
	glFogCoordPointer(GL_FLOAT, 0, glff_client_ptr(out));
	if (!_fog_coord.array_on) {
		glEnableClientState(GLFF_FOG_COORDINATE_ARRAY);
		_fog_coord.array_on = true;
	}
}

static void _fog_unbind_coords() {
	if (_fog_coord.array_on) {
		glDisableClientState(GLFF_FOG_COORDINATE_ARRAY);
		_fog_coord.array_on = false;
	}
}

static void _fog_end() {
	if (_fog_active) {
		glDisable(GL_FOG);
		_fog_active = false;
	}
	if (_fog_coord.on) {
		_fog_unbind_coords();
		glFogi(GLFF_FOG_COORDINATE_SOURCE, GLFF_FRAGMENT_DEPTH);
		_fog_coord.on = false;
	}
}

static void _fog_begin(const RasterizerSceneGLFF::Environment *p_env, const CameraMatrix &p_cam_projection, const Transform &p_cam_transform, bool p_has_sun, const Vector3 &p_toward_sun) {
	_fog_active = true; // so _fog_end() always disables
	_fog_end();
	if (!p_env || !p_env->fog_enabled) {
		return;
	}
	float density = CLAMP(p_env->fog_color.a, 0.0f, 1.0f);
	bool depth_on = p_env->fog_depth_enabled && density > 0.0001f;
	bool height_on = p_env->fog_height_enabled && _fog_height_fog_setting && RasterizerStorageGLFF::fog_coord_supported;
	if (!depth_on && !height_on) {
		return;
	}
	float begin = p_env->fog_depth_begin;
	float end = p_env->fog_depth_end > 0.0f ? p_env->fog_depth_end : (float)p_cam_projection.get_z_far();
	end = MAX(end, begin + 0.001f);

	// Distance where pow(smoothstep(), curve) = 0.5: invert smoothstep.
	float target = Math::pow(0.5f, 1.0f / MAX(p_env->fog_depth_curve, 0.001f));
	float lo = 0.0f, hi = 1.0f;
	for (int i = 0; i < 20; i++) {
		float t = (lo + hi) * 0.5f;
		if (t * t * (3.0f - 2.0f * t) < target) {
			lo = t;
		} else {
			hi = t;
		}
	}
	float d_half = begin + (end - begin) * (lo + hi) * 0.5f;
	float gl_start = 2.0f * d_half - end;
	float gl_end = gl_start + 2.0f * (end - d_half) / density;

	// Sun scatter, per frame from the view direction (GLES2 does it per
	// vertex against the light's travel direction).
	Color c = p_env->fog_color;
	if (p_has_sun && p_env->fog_sun_amount > 0.0f) {
		Vector3 view_dir = -p_cam_transform.basis.get_axis(2).normalized();
		float d = MAX(view_dir.dot(-p_toward_sun), 0.0f);
		c = c.linear_interpolate(p_env->fog_sun_color, p_env->fog_sun_amount * Math::pow(d, 8.0f));
	}
	_fog_env_color[0] = c.r;
	_fog_env_color[1] = c.g;
	_fog_env_color[2] = c.b;
	_fog_env_color[3] = 1.0f;

	if (height_on) {
		_fog_coord.on = true;
		_fog_coord.depth = depth_on;
		_fog_coord.height = true;
		_fog_coord.cam_origin = p_cam_transform.origin;
		_fog_coord.depth_begin = begin;
		_fog_coord.depth_end = end;
		_fog_coord.depth_curve = MAX(p_env->fog_depth_curve, 0.001f);
		_fog_coord.density = density;
		_fog_coord.height_min = p_env->fog_height_min;
		_fog_coord.height_max = p_env->fog_height_max;
		_fog_coord.height_curve = MAX(p_env->fog_height_curve, 0.001f);
		gl_start = 0.0f;
		gl_end = 1.0f;
		glFogi(GLFF_FOG_COORDINATE_SOURCE, GLFF_FOG_COORDINATE);
	}

	glFogi(GL_FOG_MODE, GL_LINEAR);
	glFogf(GL_FOG_START, gl_start);
	glFogf(GL_FOG_END, gl_end);
	glFogfv(GL_FOG_COLOR, _fog_env_color);
	glHint(GL_FOG_HINT, GL_DONT_CARE);
	glEnable(GL_FOG);
	_fog_active = true;
}

static void _fog_set_color(_GLFFFogColor p_color) {
	if (!_fog_active) {
		return;
	}
	static const GLfloat black[4] = { 0, 0, 0, 1 };
	static const GLfloat white[4] = { 1, 1, 1, 1 };
	glFogfv(GL_FOG_COLOR, p_color == GLFF_FOG_COLOR_BLACK ? black : (p_color == GLFF_FOG_COLOR_WHITE ? white : _fog_env_color));
}

// SpatialMaterial billboard modes, Billboard Keep Scale and Fixed Size
// rewrite MODELVIEW_MATRIX in generated vertex code (Material3D::
// _update_shader()). GLFF has no vertex stage, so the same math runs here
// on the CPU and yields the world transform to draw with. p_particle_angle
// is INSTANCE_CUSTOM.x (BILLBOARD_PARTICLES only).
static bool _shader_overrides_transform(const RasterizerStorageGLFF::Shader *p_shader) {
	return p_shader && (p_shader->billboard_mode != RasterizerStorageGLFF::Shader::BILLBOARD_DISABLED || p_shader->fixed_size);
}

static Transform _billboard_transform(const Transform &p_world, const RasterizerStorageGLFF::Shader *p_shader, const Transform &p_cam_transform, const CameraMatrix &p_cam_projection, float p_particle_angle = 0.0f) {
	if (!_shader_overrides_transform(p_shader)) {
		return p_world;
	}

	Transform xform = p_world;
	Vector3 cam_x = p_cam_transform.basis.get_axis(0).normalized();
	Vector3 cam_y = p_cam_transform.basis.get_axis(1).normalized();
	Vector3 cam_z = p_cam_transform.basis.get_axis(2).normalized();
	Vector3 world_scale(p_world.basis.get_axis(0).length(), p_world.basis.get_axis(1).length(), p_world.basis.get_axis(2).length());

	switch (p_shader->billboard_mode) {
		case RasterizerStorageGLFF::Shader::BILLBOARD_ENABLED: {
			// mat4(CAMERA_MATRIX[0], CAMERA_MATRIX[1], CAMERA_MATRIX[2], WORLD_MATRIX[3])
			xform.basis = p_cam_transform.basis;
			if (p_shader->billboard_keep_scale) {
				xform.basis.scale_local(world_scale);
			}
		} break;
		case RasterizerStorageGLFF::Shader::BILLBOARD_FIXED_Y: {
			// X = normalize(cross(up, CAMERA_MATRIX[2])), Y = up,
			// Z = normalize(cross(CAMERA_MATRIX[0], up)). Basis' 3-vector
			// constructor takes rows, so build it column by column.
			Vector3 up(0, 1, 0);
			Basis b;
			b.set_axis(0, up.cross(cam_z).normalized());
			b.set_axis(1, up);
			b.set_axis(2, cam_x.cross(up).normalized());
			xform.basis = b;
			if (p_shader->billboard_keep_scale) {
				xform.basis.scale_local(world_scale);
			}
		} break;
		case RasterizerStorageGLFF::Shader::BILLBOARD_PARTICLES: {
			// Camera axes, X/Y scaled by length(WORLD_MATRIX[0]) and Z by
			// length(WORLD_MATRIX[2]), then the shader post-multiplies a
			// local rotation by -angle around Z.
			Basis b;
			b.set_axis(0, cam_x * world_scale.x);
			b.set_axis(1, cam_y * world_scale.x);
			b.set_axis(2, cam_z * world_scale.z);
			xform.basis = b.rotated(cam_z, -p_particle_angle);
		} break;
		default:
			break;
	}

	if (p_shader->fixed_size) {
		// Orthogonal: scale by the view height. Perspective: scale by the
		// view-space depth, so the object keeps its on-screen size.
		float sc;
		if (p_cam_projection.matrix[3][3] != 0.0) {
			sc = Math::abs(1.0f / (2.0f * p_cam_projection.matrix[1][1])) * 2.0f;
		} else {
			sc = -p_cam_transform.affine_inverse().xform(xform.origin).z;
		}
		xform.basis.scale_local(Vector3(sc, sc, sc));
	}

	return xform;
}

// Billboard state as a small key, so a surface only reloads the modelview
// matrix when its transform rule differs from the previous surface's.
static int _transform_override_key(const RasterizerStorageGLFF::Shader *p_shader) {
	if (!_shader_overrides_transform(p_shader)) {
		return 0;
	}
	return 1 + (int)p_shader->billboard_mode + (p_shader->billboard_keep_scale ? 8 : 0) + (p_shader->fixed_size ? 16 : 0);
}

// Material of a mesh instance's first surface, as the draw passes resolve
// it (override, then per-instance, then the mesh's own).
static RasterizerStorageGLFF::Shader *_instance_first_shader(RasterizerStorageGLFF *p_storage, RasterizerScene::InstanceBase *p_instance, RasterizerStorageGLFF::Mesh *p_mesh) {
	RID mat_rid;
	if (p_instance->material_override.is_valid()) {
		mat_rid = p_instance->material_override;
	} else if (p_instance->materials.size() > 0 && p_instance->materials[0].is_valid()) {
		mat_rid = p_instance->materials[0];
	} else if (p_mesh && p_mesh->surfaces.size() > 0) {
		mat_rid = p_mesh->surfaces[0]->material;
	}
	RasterizerStorageGLFF::Material *mat = p_storage->material_owner.getornull(mat_rid);
	return (mat && mat->shader.is_valid()) ? p_storage->shader_owner.getornull(mat->shader) : nullptr;
}

// Per-object light selection. GL 1.2 only guarantees GL_LIGHT0-7, so like
// GLES2 (which binds lights per draw) lights are chosen per instance:
// directional lights keep fixed slots for the whole frame, and the other
// slots go to the omni/spot lights the engine paired with the instance
// (InstanceBase::light_instances), strongest at the instance's origin
// first. Light cull masks are honoured. A slot is only reconfigured when
// its light changes.
//
// GL_POSITION/GL_SPOT_DIRECTION are transformed by the current modelview,
// so configure() and apply() must run while the modelview is the view
// matrix, i.e. between instances.
struct _GLFFLightSetup {
	static const int MAX_SLOTS = 8;
	static const int MAX_DIRECTIONAL = 4;

	RasterizerSceneGLFF *scene;
	RasterizerStorageGLFF *storage;

	int dir_count;
	uint32_t dir_cull_mask[MAX_DIRECTIONAL];
	bool has_omni_spot;
	// Slot whose light is kept off (the primary shadow light during an
	// additive base pass, see render_scene()). -1 for none.
	int suppressed_slot;

	const RasterizerSceneGLFF::LightInstance *slot_light[MAX_SLOTS];
	bool slot_enabled[MAX_SLOTS];

	_GLFFLightSetup(RasterizerSceneGLFF *p_scene, RasterizerStorageGLFF *p_storage) {
		scene = p_scene;
		storage = p_storage;
		dir_count = 0;
		has_omni_spot = false;
		suppressed_slot = -1;
		for (int i = 0; i < MAX_SLOTS; i++) {
			slot_light[i] = nullptr;
			slot_enabled[i] = false;
			glDisable(GL_LIGHT0 + i);
		}
	}

	bool has_lights() const { return dir_count > 0 || has_omni_spot; }

	static void configure(GLenum p_gl_light, const RasterizerSceneGLFF::LightInstance *p_li, const RasterizerStorageGLFF::Light *p_light) {
		float energy = p_light->param[VS::LIGHT_PARAM_ENERGY] * (p_light->negative ? -1.0f : 1.0f);
		float spec = p_light->param[VS::LIGHT_PARAM_SPECULAR];
		GLfloat diffuse[4] = { p_light->color.r * energy, p_light->color.g * energy, p_light->color.b * energy, 1.0f };
		GLfloat specular[4] = { diffuse[0] * spec, diffuse[1] * spec, diffuse[2] * spec, 1.0f };
		GLfloat zero[4] = { 0, 0, 0, 1 };
		glLightfv(p_gl_light, GL_DIFFUSE, diffuse);
		glLightfv(p_gl_light, GL_SPECULAR, specular);
		glLightfv(p_gl_light, GL_AMBIENT, zero);

		GLfloat pos[4];
		if (p_light->type == VS::LIGHT_DIRECTIONAL) {
			// Godot directional lights shine along their transform's -Z;
			// GL's directional light position is the direction *toward*
			// the light, i.e. the opposite (+Z) of that.
			Vector3 dir = p_li->transform.basis.xform(Vector3(0, 0, 1)).normalized();
			pos[0] = dir.x;
			pos[1] = dir.y;
			pos[2] = dir.z;
			pos[3] = 0.0f;
			glLightf(p_gl_light, GL_SPOT_CUTOFF, 180.0f);
			glLightf(p_gl_light, GL_CONSTANT_ATTENUATION, 1.0f);
			glLightf(p_gl_light, GL_LINEAR_ATTENUATION, 0.0f);
			glLightf(p_gl_light, GL_QUADRATIC_ATTENUATION, 0.0f);
		} else {
			Vector3 origin = p_li->transform.origin;
			pos[0] = origin.x;
			pos[1] = origin.y;
			pos[2] = origin.z;
			pos[3] = 1.0f;
			// Godot: (1 - d/range)^attenuation, zero at range. GL can only
			// do 1/(1 + q*d^2); q is picked so both curves agree at half
			// range (and GL keeps a faint tail past it).
			float range = MAX(p_light->param[VS::LIGHT_PARAM_RANGE], 0.01f);
			float decay = MAX(p_light->param[VS::LIGHT_PARAM_ATTENUATION], 0.01f);
			float q = 4.0f * (Math::pow(2.0f, decay) - 1.0f) / (range * range);
			glLightf(p_gl_light, GL_CONSTANT_ATTENUATION, 1.0f);
			glLightf(p_gl_light, GL_LINEAR_ATTENUATION, 0.0f);
			glLightf(p_gl_light, GL_QUADRATIC_ATTENUATION, q);
			if (p_light->type == VS::LIGHT_SPOT) {
				Vector3 spot_dir = p_li->transform.basis.xform(Vector3(0, 0, -1)).normalized();
				GLfloat sdir[3] = { spot_dir.x, spot_dir.y, spot_dir.z };
				glLightfv(p_gl_light, GL_SPOT_DIRECTION, sdir);
				float cutoff_deg = CLAMP(p_light->param[VS::LIGHT_PARAM_SPOT_ANGLE], 0.1f, 90.0f);
				glLightf(p_gl_light, GL_SPOT_CUTOFF, cutoff_deg);
				// Godot: 1 - rim^spot_attenuation, rim = (1 - cos a) /
				// (1 - cos cutoff). GL: cos(a)^exponent. Match at half the
				// cone angle.
				float cos_cut = Math::cos(Math::deg2rad(cutoff_deg));
				float cos_half = Math::cos(Math::deg2rad(cutoff_deg * 0.5f));
				float rim = (1.0f - cos_half) / MAX(1.0f - cos_cut, 0.0001f);
				float target = 1.0f - Math::pow(rim, MAX(p_light->param[VS::LIGHT_PARAM_SPOT_ATTENUATION], 0.01f));
				float exponent = 128.0f;
				if (target > 0.0001f && cos_half < 0.99999f) {
					exponent = CLAMP(Math::log(target) / Math::log(cos_half), 0.0f, 128.0f);
				}
				glLightf(p_gl_light, GL_SPOT_EXPONENT, exponent);
			} else {
				glLightf(p_gl_light, GL_SPOT_CUTOFF, 180.0f);
			}
		}
		glLightfv(p_gl_light, GL_POSITION, pos);
	}

	// Directional lights into the first slots. Returns the first directional
	// light (the primary one), or null.
	const RasterizerSceneGLFF::LightInstance *begin(RID *p_lights, int p_count) {
		const RasterizerSceneGLFF::LightInstance *primary = nullptr;
		for (int i = 0; i < p_count; i++) {
			RasterizerSceneGLFF::LightInstance *li = scene->light_instance_owner.getornull(p_lights[i]);
			RasterizerStorageGLFF::Light *light = li ? storage->light_owner.getornull(li->light) : nullptr;
			if (!light) {
				continue;
			}
			if (light->type != VS::LIGHT_DIRECTIONAL) {
				has_omni_spot = true;
				continue;
			}
			if (dir_count >= MAX_DIRECTIONAL) {
				continue;
			}
			configure(GL_LIGHT0 + dir_count, li, light);
			slot_light[dir_count] = li;
			dir_cull_mask[dir_count] = light->cull_mask;
			if (!primary) {
				primary = li;
			}
			dir_count++;
		}
		return primary;
	}

	_FORCE_INLINE_ void _set_slot_enabled(int p_slot, bool p_enabled) {
		if (slot_enabled[p_slot] != p_enabled) {
			slot_enabled[p_slot] = p_enabled;
			if (p_enabled) {
				glEnable(GL_LIGHT0 + p_slot);
			} else {
				glDisable(GL_LIGHT0 + p_slot);
			}
		}
	}

	// Enable the lights affecting p_instance. With p_omni_spot false only
	// the directional slots are considered.
	void apply(const RasterizerScene::InstanceBase *p_instance, bool p_omni_spot = true) {
		for (int i = 0; i < dir_count; i++) {
			_set_slot_enabled(i, i != suppressed_slot && (dir_cull_mask[i] & p_instance->layer_mask));
		}

		int free_slots = MAX_SLOTS - dir_count;
		const RasterizerSceneGLFF::LightInstance *chosen[MAX_SLOTS];
		const RasterizerStorageGLFF::Light *chosen_light[MAX_SLOTS];
		float chosen_score[MAX_SLOTS];
		int chosen_count = 0;

		if (p_omni_spot && free_slots > 0) {
			Vector3 at = p_instance->transform.origin;
			for (int i = 0; i < p_instance->light_instances.size(); i++) {
				const RasterizerSceneGLFF::LightInstance *li = scene->light_instance_owner.getornull(p_instance->light_instances[i]);
				const RasterizerStorageGLFF::Light *light = li ? storage->light_owner.getornull(li->light) : nullptr;
				if (!light || light->type == VS::LIGHT_DIRECTIONAL || !(light->cull_mask & p_instance->layer_mask)) {
					continue;
				}
				float range = MAX(light->param[VS::LIGHT_PARAM_RANGE], 0.01f);
				float nd = MIN(li->transform.origin.distance_to(at) / range, 1.0f);
				float score = Math::abs(light->param[VS::LIGHT_PARAM_ENERGY]) * light->color.get_v() * (1.05f - nd);

				// Keep the free_slots best, sorted by descending score.
				int pos = chosen_count;
				while (pos > 0 && chosen_score[pos - 1] < score) {
					pos--;
				}
				if (pos >= free_slots) {
					continue;
				}
				int last = MIN(chosen_count, free_slots - 1);
				for (int k = last; k > pos; k--) {
					chosen[k] = chosen[k - 1];
					chosen_light[k] = chosen_light[k - 1];
					chosen_score[k] = chosen_score[k - 1];
				}
				chosen[pos] = li;
				chosen_light[pos] = light;
				chosen_score[pos] = score;
				chosen_count = MIN(chosen_count + 1, free_slots);
			}
		}

		for (int i = 0; i < free_slots; i++) {
			int slot = dir_count + i;
			if (i < chosen_count) {
				if (slot_light[slot] != chosen[i]) {
					configure(GL_LIGHT0 + slot, chosen[i], chosen_light[i]);
					slot_light[slot] = chosen[i];
				}
				_set_slot_enabled(slot, true);
			} else {
				_set_slot_enabled(slot, false);
			}
		}
	}

	// Only p_slot on (the relight pass's additive draw).
	void apply_only(int p_slot) {
		for (int i = 0; i < MAX_SLOTS; i++) {
			_set_slot_enabled(i, i == p_slot);
		}
	}

	void disable_all() {
		for (int i = 0; i < MAX_SLOTS; i++) {
			_set_slot_enabled(i, false);
		}
	}
};

static void _build_shadow_topology_if_needed(RasterizerStorageGLFF::Surface *p_surface) {
	if (p_surface->shadow_topology_built) {
		return;
	}
	p_surface->shadow_topology_built = true;
	p_surface->shadow_tri_indices.clear();
	p_surface->shadow_edges.clear();
	p_surface->shadow_tri_edges.clear();

	if (p_surface->primitive != VS::PRIMITIVE_TRIANGLES || p_surface->index_count < 3 || p_surface->vertex_count == 0) {
		return;
	}

	int tri_count = p_surface->index_count / 3;
	PoolVector<uint8_t>::Read ir = p_surface->index_array.read();
	bool use_32 = p_surface->vertex_count >= (1 << 16);
	const uint16_t *idx16 = use_32 ? nullptr : (const uint16_t *)ir.ptr();
	const uint32_t *idx32 = use_32 ? (const uint32_t *)ir.ptr() : nullptr;

	p_surface->shadow_tri_indices.resize(tri_count * 3);
	for (int t = 0; t < tri_count; t++) {
		p_surface->shadow_tri_indices.write[t * 3 + 0] = use_32 ? (int)idx32[t * 3 + 0] : (int)idx16[t * 3 + 0];
		p_surface->shadow_tri_indices.write[t * 3 + 1] = use_32 ? (int)idx32[t * 3 + 1] : (int)idx16[t * 3 + 1];
		p_surface->shadow_tri_indices.write[t * 3 + 2] = use_32 ? (int)idx32[t * 3 + 2] : (int)idx16[t * 3 + 2];
	}

	// godot-ports#48: compute + cache each triangle's raw (unnormalized)
	// object-space geometric normal ONCE here, instead of recomputing the
	// same cross product every frame in _build_shadow_volume_triangles()
	// for a light direction that's the only thing that actually changes
	// frame to frame. See Surface::shadow_tri_normal_x's field comment.
	{
		PoolVector<Vector3>::Read norm_vr = p_surface->vertices.read();
		const int *norm_tri_idx = p_surface->shadow_tri_indices.ptr();
		p_surface->shadow_tri_normal_x.resize(tri_count);
		p_surface->shadow_tri_normal_y.resize(tri_count);
		p_surface->shadow_tri_normal_z.resize(tri_count);
		// godot-ports#53: each triangle's normal LENGTH, cached here too
		// (not just its direction) -- the temporal-coherence reuse-or-
		// retest bound needs |n| every frame to compare a raw
		// (unnormalized) dot product against a normalized-space margin,
		// and recomputing sqrt(nx^2+ny^2+nz^2) per triangle per frame was
		// measured to cost MORE than the exact per-triangle test it was
		// meant to help avoid -- caching it once here (same lifecycle as
		// the normal components themselves) makes the per-frame check
		// pure multiply/compare, no sqrt.
		p_surface->shadow_tri_normal_len.resize(tri_count);
		for (int t = 0; t < tri_count; t++) {
			const Vector3 &v0 = norm_vr[norm_tri_idx[t * 3 + 0]];
			const Vector3 &v1 = norm_vr[norm_tri_idx[t * 3 + 1]];
			const Vector3 &v2 = norm_vr[norm_tri_idx[t * 3 + 2]];
			Vector3 n = (v1 - v0).cross(v2 - v0); // not normalized -- only the dot's sign matters
			p_surface->shadow_tri_normal_x.write[t] = n.x;
			p_surface->shadow_tri_normal_y.write[t] = n.y;
			p_surface->shadow_tri_normal_z.write[t] = n.z;
			p_surface->shadow_tri_normal_len.write[t] = (float)n.length();
		}
	}

	// godot-ports#26 bugfix: real meshes (Godot's own CubeMesh, any glTF
	// export like this project's mob.glb/player.glb) duplicate vertices at
	// every hard edge/UV seam so each face can carry its own normal/UV --
	// e.g. a cube has 24 vertex-buffer entries for 8 geometric corners,
	// never sharing an index across faces. Keying silhouette-edge
	// adjacency off raw vertex INDEX (as this used to) therefore can never
	// recognize a shared edge between two faces at all -- every hard edge
	// misreads as a mesh boundary regardless of true adjacency, producing
	// a wildly over-extruded, self-intersecting shadow volume. Its net
	// stencil count then depends sensitively on exact orientation: fixed
	// (if wrong) for a static caster, so no visible symptom -- but as the
	// caster rotates (this project's own idle-bob AnimationPlayer, used by
	// both Player and every Mob) which triangles are light-facing keeps
	// changing, so the (wrong) volume's silhouette shape and net count
	// keep changing too, producing genuine per-frame stencil-count
	// instability -- confirmed via a minimal isolated repro (a plain
	// rotating CubeMesh box): motionless, no flicker; rotating, flickers
	// heavily. Fix: weld vertices by POSITION (quantized, since real
	// duplicate-for-normals/UVs vertices share bit-identical or
	// near-identical positions) before computing edge keys, so two
	// duplicate-but-coincident vertices across a real hard edge resolve to
	// the same welded id and the adjacency test sees the true topology.
	PoolVector<Vector3>::Read weld_vr = p_surface->vertices.read();
	Map<uint64_t, int> pos_to_welded;
	Vector<int> welded_id;
	welded_id.resize(p_surface->vertex_count);
	for (int v = 0; v < p_surface->vertex_count; v++) {
		const Vector3 &p = weld_vr[v];
		int64_t xi = (int64_t)Math::round((double)p.x * 4096.0);
		int64_t yi = (int64_t)Math::round((double)p.y * 4096.0);
		int64_t zi = (int64_t)Math::round((double)p.z * 4096.0);
		uint64_t h = 1469598103934665603ULL; // FNV-1a offset basis
		h = (h ^ (uint64_t)xi) * 1099511628211ULL;
		h = (h ^ (uint64_t)yi) * 1099511628211ULL;
		h = (h ^ (uint64_t)zi) * 1099511628211ULL;
		Map<uint64_t, int>::Element *WE = pos_to_welded.find(h);
		if (WE) {
			welded_id.write[v] = WE->value();
		} else {
			int new_id = pos_to_welded.size();
			pos_to_welded[h] = new_id;
			welded_id.write[v] = new_id;
		}
	}

	// Canonical edge key: pack two (unordered) WELDED vertex ids into one
	// 64-bit key -- real welded-id counts are always far under 2^32, so
	// this never collides. Only used here, once, at build time --
	// shadow_tri_edges below is what lets the per-frame pass skip
	// re-keying/re-searching entirely.
	Map<uint64_t, int> key_to_edge;
	p_surface->shadow_tri_edges.resize(tri_count * 3);
	for (int t = 0; t < tri_count; t++) {
		for (int e = 0; e < 3; e++) {
			int a = p_surface->shadow_tri_indices[t * 3 + e];
			int b = p_surface->shadow_tri_indices[t * 3 + (e + 1) % 3];
			int wa = welded_id[a];
			int wb = welded_id[b];
			uint64_t key = ((uint64_t)MIN(wa, wb) << 32) | (uint32_t)MAX(wa, wb);
			Map<uint64_t, int>::Element *E = key_to_edge.find(key);
			int edge_idx;
			if (E) {
				edge_idx = E->value();
			} else {
				edge_idx = p_surface->shadow_edges.size();
				RasterizerStorageGLFF::Surface::ShadowEdge se;
				se.va = a;
				se.vb = b;
				p_surface->shadow_edges.push_back(se);
				key_to_edge[key] = edge_idx;
			}
			p_surface->shadow_edges.write[edge_idx].owner_tris.push_back(t);
			p_surface->shadow_tri_edges.write[t * 3 + e] = edge_idx;
		}
	}

	// godot-ports#48 phase 2: flatten each edge's owner_tris (a separate
	// heap-allocated Vector<int> per edge -- see the field comment on
	// shadow_edge_owner0/1) into two parallel arrays indexed directly by
	// edge index, so the per-frame silhouette test doesn't have to follow
	// shadow_edges[ei].owner_tris.ptr() (a scattered, individually
	// allocated buffer per edge) just to read 1-2 ints.
	int edge_count = p_surface->shadow_edges.size();
	p_surface->shadow_edge_owner0.resize(edge_count);
	p_surface->shadow_edge_owner1.resize(edge_count);
	for (int ei = 0; ei < edge_count; ei++) {
		const Vector<int> &owners = p_surface->shadow_edges[ei].owner_tris;
		p_surface->shadow_edge_owner0.write[ei] = owners[0];
		if (owners.size() == 1) {
			p_surface->shadow_edge_owner1.write[ei] = -1; // boundary edge
		} else if (owners.size() == 2) {
			p_surface->shadow_edge_owner1.write[ei] = owners[1];
		} else {
			p_surface->shadow_edge_owner1.write[ei] = -2; // non-manifold overflow -- caller falls back to owner_tris
		}
	}
}

// godot-ports#49: flat 6-bucket normal-cone bounding hierarchy, built
// lazily (only the first time a surface is actually asked to use the
// NORMAL_CONE algorithm -- most content stays on the default FULL
// algorithm and never allocates this). See the field comments on
// RasterizerStorageGLFF::Surface::shadow_cluster_* for what each array
// holds; this function only fills them in, using the SAME cached
// (unnormalized) per-triangle normals _build_shadow_topology_if_needed()
// already computed for the plain per-triangle test -- no new geometry
// reads, no new cross products.
static void _build_shadow_clusters_if_needed(RasterizerStorageGLFF::Surface *p_surface) {
	_build_shadow_topology_if_needed(p_surface);
	if (p_surface->shadow_cluster_built) {
		return;
	}
	p_surface->shadow_cluster_built = true;

	int tri_count = p_surface->shadow_tri_indices.size() / 3;
	if (tri_count == 0) {
		return;
	}

	static const Vector3 CLUSTER_DIRS[6] = {
		Vector3(1, 0, 0), Vector3(-1, 0, 0),
		Vector3(0, 1, 0), Vector3(0, -1, 0),
		Vector3(0, 0, 1), Vector3(0, 0, -1)
	};

	const float *nx = p_surface->shadow_tri_normal_x.ptr();
	const float *ny = p_surface->shadow_tri_normal_y.ptr();
	const float *nz = p_surface->shadow_tri_normal_z.ptr();

	// Pass 1: classify each triangle into whichever of the 6 cluster
	// directions its (normalized) cached normal is closest to (max dot),
	// and count cluster sizes for a contiguous counting sort in pass 2.
	Vector<int> cluster_of_tri;
	cluster_of_tri.resize(tri_count);
	int counts[6] = { 0, 0, 0, 0, 0, 0 };
	for (int t = 0; t < tri_count; t++) {
		Vector3 n(nx[t], ny[t], nz[t]);
		real_t len = n.length();
		int best = 0;
		if (len > CMP_EPSILON) {
			n /= len;
			real_t best_dot = -2.0;
			for (int c = 0; c < 6; c++) {
				real_t d = n.dot(CLUSTER_DIRS[c]);
				if (d > best_dot) {
					best_dot = d;
					best = c;
				}
			}
		}
		// Degenerate (zero-area) triangle: len <= CMP_EPSILON, arbitrarily
		// assigned to cluster 0. Harmless either way -- a degenerate
		// triangle contributes nothing to the emitted shadow geometry
		// regardless of which cluster's verdict it inherits.
		cluster_of_tri.write[t] = best;
		counts[best]++;
	}

	// Pass 2: counting sort into shadow_cluster_tri_order, contiguous per
	// cluster (shadow_cluster_tri_start[c]..+shadow_cluster_tri_count[c]).
	int offsets[6];
	offsets[0] = 0;
	for (int c = 1; c < 6; c++) {
		offsets[c] = offsets[c - 1] + counts[c - 1];
	}
	for (int c = 0; c < 6; c++) {
		p_surface->shadow_cluster_tri_start[c] = offsets[c];
		p_surface->shadow_cluster_tri_count[c] = counts[c];
		p_surface->shadow_cluster_dir[c] = CLUSTER_DIRS[c];
	}
	p_surface->shadow_cluster_tri_order.resize(tri_count);
	{
		int cursor[6] = { offsets[0], offsets[1], offsets[2], offsets[3], offsets[4], offsets[5] };
		for (int t = 0; t < tri_count; t++) {
			int c = cluster_of_tri[t];
			p_surface->shadow_cluster_tri_order.write[cursor[c]++] = t;
		}
	}

	// Pass 3: per cluster, find the widest angle (smallest dot) between
	// the cluster's own representative direction and any triangle normal
	// actually assigned to it -- this is alpha, the half-angle margin.
	// NOT optional/approximate: a per-frame verdict of "every triangle in
	// this cluster is definitely lit/dark" is only provably correct if it
	// accounts for the cluster's full angular spread, not just its
	// average direction (see _build_shadow_volume_triangles()'s use of
	// shadow_cluster_sin_alpha for the exact test this guards).
	const int *order = p_surface->shadow_cluster_tri_order.ptr();
	for (int c = 0; c < 6; c++) {
		real_t min_dot = 1.0;
		int start = p_surface->shadow_cluster_tri_start[c];
		int count = p_surface->shadow_cluster_tri_count[c];
		for (int i = 0; i < count; i++) {
			int t = order[start + i];
			Vector3 n(nx[t], ny[t], nz[t]);
			real_t len = n.length();
			if (len > CMP_EPSILON) {
				n /= len;
				real_t d = n.dot(CLUSTER_DIRS[c]);
				if (d < min_dot) {
					min_dot = d;
				}
			}
		}
		real_t alpha = (count > 0) ? Math::acos(CLAMP(min_dot, (real_t)-1.0, (real_t)1.0)) : 0.0;
		p_surface->shadow_cluster_sin_alpha[c] = (float)Math::sin(alpha);
	}
}

// godot-ports#50: exact closed-form bound for dot(n, p_light_dir_objspace)
// over every unit normal n whose angle from the mesh's local +Y axis lies
// in [p_beta_lo, p_beta_hi] and whose azimuth around Y is completely free
// (a real ring covers the full 2*PI azimuth by construction -- see
// create_mesh_array() in scene/resources/primitive_meshes.cpp).
//
// Not a heuristic/sampled bound -- exact, derived as follows. Writing a
// candidate normal as n = (sin(beta)*cos(phi), cos(beta), sin(beta)*sin(phi))
// and L = (lx, ly, lz), with lxz = sqrt(lx^2+lz^2) and phi_L = atan2(lz,lx):
//   dot(n,L) = ly*cos(beta) + sin(beta)*lxz*cos(phi - phi_L)
// As phi sweeps the ring's full 2*PI, cos(phi-phi_L) sweeps [-1,1], so for
// a FIXED beta:
//   min over phi = ly*cos(beta) - lxz*sin(beta) = R*cos(beta + delta)
//   max over phi = ly*cos(beta) + lxz*sin(beta) = R*cos(beta - delta)
// where R = sqrt(ly^2+lxz^2) = |L| and delta = atan2(lxz, ly) (this is
// where cos(delta)=ly/R, sin(delta)=lxz/R comes from). These are TWO
// DIFFERENT cosines of beta (opposite-signed phase shift) -- min and max
// are each then just that cosine's own min/max over beta in
// [p_beta_lo, p_beta_hi], handled exactly below (endpoints plus any
// PI/2*PI crossing inside the range), not sampled/approximated.
// godot-ports#50 followup (algebraic): p_c_lo/p_c_hi are now
// passed in by the caller (computed via the exact angle-sum identity
// below), instead of this function calling cos() on p_lo/p_hi directly.
// p_lo/p_hi are still needed as real angle values ONLY for the interval-
// crossing check further down -- that part is untouched. This is an
// EXACT substitution, not an approximation: no error margin, no LUT.
static float _cos_range_extreme(float p_lo, float p_hi, float p_c_lo, float p_c_hi, float p_scale, bool p_want_max) {
	float result = p_want_max ? MAX(p_c_lo, p_c_hi) : MIN(p_c_lo, p_c_hi);
	if (p_want_max) {
		// Does [p_lo, p_hi] contain a point where theta is a multiple of
		// 2*PI (cos == +1, the unconstrained max)?
		double k = Math::floor((double)p_lo / (2.0 * Math_PI));
		double candidate = k * 2.0 * Math_PI;
		if (candidate < (double)p_lo) {
			candidate += 2.0 * Math_PI;
		}
		if (candidate <= (double)p_hi) {
			result = p_scale;
		}
	} else {
		// Does it contain a point where theta is an odd multiple of PI
		// (cos == -1, the unconstrained min)?
		double k = Math::floor(((double)p_lo - Math_PI) / (2.0 * Math_PI));
		double candidate = Math_PI + k * 2.0 * Math_PI;
		if (candidate < (double)p_lo) {
			candidate += 2.0 * Math_PI;
		}
		if (candidate <= (double)p_hi) {
			result = -p_scale;
		}
	}
	return result;
}

// godot-ports#50 followup (algebraic): p_cos_beta_lo/
// p_sin_beta_lo/p_cos_beta_hi/p_sin_beta_hi are cached per-ring constants
// (see Surface::shadow_ring_sin_beta_lo's own comment -- cos(beta_lo/hi)
// need no separate storage, they're exactly the already-cached max/min_
// cos_from_y). cos(beta +- delta) is computed here via the exact angle-
// sum identity
//   cos(beta + delta) = cos(beta)*cos(delta) - sin(beta)*sin(delta)
//   cos(beta - delta) = cos(beta)*cos(delta) + sin(beta)*sin(delta)
// using cos(delta) = ly/R, sin(delta) = lxz/R straight from the raw
// per-frame light vector -- no atan2/acos needed to get THESE, and no
// cos() call needed at all for the 4 endpoint values this function used
// to make (2 per _cos_range_extreme() call x 2 calls). Folding the R
// scaling into these products directly (R*cos(beta) = cos_beta*ly -
// sin_beta*lxz, etc.) also avoids ever dividing by R for this part --
// R is only otherwise needed for the degenerate check and the final
// scale of the two range extremes. atan2() is NOT eliminated: the
// interval-crossing check inside _cos_range_extreme() still needs a real
// angle value (beta +- delta) to test against real 2*PI/PI boundaries,
// and reformulating that test away without reconstructing an angle
// wasn't found to be sound (a derivative sign-change can't by itself
// distinguish a max-crossing from a min-crossing). This is still a real
// reduction: 4 exact cos() calls removed entirely (not approximated),
// 1 atan2() call remains.
static void _ring_dot_bounds(float p_beta_lo, float p_beta_hi, float p_cos_beta_lo, float p_sin_beta_lo, float p_cos_beta_hi, float p_sin_beta_hi, const Vector3 &p_light_dir_objspace, float &r_min_dot, float &r_max_dot) {
	float lxz = Math::sqrt(p_light_dir_objspace.x * p_light_dir_objspace.x + p_light_dir_objspace.z * p_light_dir_objspace.z);
	float ly = p_light_dir_objspace.y;
	float R = Math::sqrt(lxz * lxz + ly * ly);
	if (R < CMP_EPSILON) {
		// Degenerate: light direction has ~no component in this mesh's own
		// (Y, XZ-radius) plane at all -- vanishingly rare, but handle it
		// safely rather than divide by (near-)zero. Every dot is ~0 here;
		// report full ambiguity so the caller always falls back per-triangle.
		r_min_dot = -1.0f;
		r_max_dot = 1.0f;
		return;
	}
	float delta = Math::atan2(lxz, ly);
	// R*cos(beta + delta) = cos_beta*ly - sin_beta*lxz (angle-sum identity,
	// with cos(delta)=ly/R, sin(delta)=lxz/R, R folded straight in).
	float r_c_lo_min = p_cos_beta_lo * ly - p_sin_beta_lo * lxz;
	float r_c_hi_min = p_cos_beta_hi * ly - p_sin_beta_hi * lxz;
	// R*cos(beta - delta) = cos_beta*ly + sin_beta*lxz.
	float r_c_lo_max = p_cos_beta_lo * ly + p_sin_beta_lo * lxz;
	float r_c_hi_max = p_cos_beta_hi * ly + p_sin_beta_hi * lxz;
	// min uses R*cos(beta + delta); max uses R*cos(beta - delta) -- two
	// DIFFERENT phase-shifted ranges of beta, not the same one. Passing
	// R itself as p_scale means _cos_range_extreme()'''s crossing-override
	// correctly reports +-R (not +-1) to match these already-R-scaled
	// endpoint values.
	r_min_dot = _cos_range_extreme(p_beta_lo + delta, p_beta_hi + delta, r_c_lo_min, r_c_hi_min, R, false);
	r_max_dot = _cos_range_extreme(p_beta_lo - delta, p_beta_hi - delta, r_c_lo_max, r_c_hi_max, R, true);
}

// godot-ports#50: ring-level coarse cull build, lazy + keyed on the
// (radial_segments, rings) pair actually requested (see the field comment
// on RasterizerStorageGLFF::Surface::shadow_ring_built_for_* for why).
// Requires the topology cache (for tri_count + cached triangle normals)
// but is otherwise independent of the #49 cluster cache.
static void _build_shadow_rings_if_needed(RasterizerStorageGLFF::Surface *p_surface, int p_radial_segments, int p_rings) {
	_build_shadow_topology_if_needed(p_surface);
	if (p_surface->shadow_ring_built && p_surface->shadow_ring_built_for_radial_segments == p_radial_segments && p_surface->shadow_ring_built_for_rings == p_rings) {
		return;
	}
	p_surface->shadow_ring_built = true;
	p_surface->shadow_ring_built_for_radial_segments = p_radial_segments;
	p_surface->shadow_ring_built_for_rings = p_rings;
	p_surface->shadow_ring_actual_count = 0;
	p_surface->shadow_ring_tri_start.clear();
	p_surface->shadow_ring_tri_count.clear();
	p_surface->shadow_ring_min_cos_from_y.clear();
	p_surface->shadow_ring_max_cos_from_y.clear();
	p_surface->shadow_ring_beta_lo.clear();
	p_surface->shadow_ring_beta_hi.clear();
	p_surface->shadow_ring_sin_beta_lo.clear();
	p_surface->shadow_ring_sin_beta_hi.clear();

	int tri_count = p_surface->shadow_tri_indices.size() / 3;
	if (p_radial_segments <= 0 || p_rings < 0 || tri_count == 0) {
		return; // no real ring topology declared -- leave empty, caller falls back to FULL
	}

	int side_rings = p_rings + 1; // create_mesh_array() emits rings+1 latitude bands
	int tris_per_ring = 2 * p_radial_segments;
	int side_tri_count = tris_per_ring * side_rings;
	if (side_tri_count <= 0 || side_tri_count > tri_count) {
		// Doesn't match this surface's real triangle count -- misconfigured
		// (radial_segments/rings pushed don't describe the actual mesh).
		// Leave the ring cache empty rather than reading past real data;
		// caller falls back to FULL for the whole surface.
		return;
	}

	int total_rings = side_rings + ((tri_count > side_tri_count) ? 1 : 0); // + 1 synthetic catch-all for any trailing (cap) triangles
	p_surface->shadow_ring_actual_count = total_rings;
	p_surface->shadow_ring_tri_start.resize(total_rings);
	p_surface->shadow_ring_tri_count.resize(total_rings);
	p_surface->shadow_ring_min_cos_from_y.resize(total_rings);
	p_surface->shadow_ring_max_cos_from_y.resize(total_rings);
	p_surface->shadow_ring_has_degenerate.resize(total_rings);
	p_surface->shadow_ring_beta_lo.resize(total_rings);
	p_surface->shadow_ring_beta_hi.resize(total_rings);
	p_surface->shadow_ring_sin_beta_lo.resize(total_rings);
	p_surface->shadow_ring_sin_beta_hi.resize(total_rings);

	const float *nx = p_surface->shadow_tri_normal_x.ptr();
	const float *ny = p_surface->shadow_tri_normal_y.ptr();
	const float *nz = p_surface->shadow_tri_normal_z.ptr();

	for (int r = 0; r < side_rings; r++) {
		int start = r * tris_per_ring;
		p_surface->shadow_ring_tri_start.write[r] = start;
		p_surface->shadow_ring_tri_count.write[r] = tris_per_ring;
		float min_cy = 1.0f, max_cy = -1.0f;
		bool has_degenerate = false;
		for (int i = 0; i < tris_per_ring; i++) {
			int t = start + i;
			Vector3 n(nx[t], ny[t], nz[t]);
			real_t len = n.length();
			if (len > CMP_EPSILON) {
				float cy = (float)(n.y / len);
				if (cy < min_cy) {
					min_cy = cy;
				}
				if (cy > max_cy) {
					max_cy = cy;
				}
			} else {
				// godot-ports#50 bugfix: a zero-area triangle (both pole
				// rings have half their triangles collapse to this, per
				// create_mesh_array()'s own row-0/row-(rings+1) generation)
				// has dot(normal, L) == 0 for ANY light direction under
				// FULL's exact test (`> 0.0f` is false) -- it can never
				// legitimately be swept into a ring's "definitely lit"
				// blanket verdict. Flagging the whole ring for per-triangle
				// fallback is simpler and safer than tracking exactly
				// which triangle indices are degenerate.
				has_degenerate = true;
			}
		}
		if (min_cy > max_cy) {
			// Every triangle in this ring was degenerate (zero-area) --
			// can't bound anything real, report full ambiguity (safe).
			min_cy = -1.0f;
			max_cy = 1.0f;
		}
		p_surface->shadow_ring_min_cos_from_y.write[r] = min_cy;
		p_surface->shadow_ring_max_cos_from_y.write[r] = max_cy;
		p_surface->shadow_ring_has_degenerate.write[r] = has_degenerate;
		// godot-ports#53-followup: precompute beta_lo/beta_hi here (pure
		// functions of min_cy/max_cy, which never change after this) --
		// see the field comment on shadow_ring_beta_lo for why this used
		// to be recomputed needlessly every frame.
		p_surface->shadow_ring_beta_lo.write[r] = Math::acos(CLAMP(max_cy, -1.0f, 1.0f));
		p_surface->shadow_ring_beta_hi.write[r] = Math::acos(CLAMP(min_cy, -1.0f, 1.0f));
		{
			float cbl = CLAMP(max_cy, -1.0f, 1.0f);
			float cbh = CLAMP(min_cy, -1.0f, 1.0f);
			p_surface->shadow_ring_sin_beta_lo.write[r] = Math::sqrt(MAX(0.0f, 1.0f - cbl * cbl));
			p_surface->shadow_ring_sin_beta_hi.write[r] = Math::sqrt(MAX(0.0f, 1.0f - cbh * cbh));
		}
	}

	if (tri_count > side_tri_count) {
		// Synthetic catch-all bucket for cap/leftover triangles this ring
		// model doesn't describe -- [-1, 1] cos-from-Y range always spans
		// the full possible bound, so the per-frame test below always
		// treats it as ambiguous and falls back to exact per-triangle,
		// with zero special-casing needed at that call site.
		int last = side_rings;
		p_surface->shadow_ring_tri_start.write[last] = side_tri_count;
		p_surface->shadow_ring_tri_count.write[last] = tri_count - side_tri_count;
		p_surface->shadow_ring_min_cos_from_y.write[last] = -1.0f;
		p_surface->shadow_ring_max_cos_from_y.write[last] = 1.0f;
		p_surface->shadow_ring_has_degenerate.write[last] = false; // irrelevant -- [-1,1] always falls back anyway
		p_surface->shadow_ring_beta_lo.write[last] = Math::acos(1.0f); // 0 -- irrelevant, [-1,1] always falls back anyway
		p_surface->shadow_ring_beta_hi.write[last] = Math::acos(-1.0f); // PI -- irrelevant, [-1,1] always falls back anyway
		p_surface->shadow_ring_sin_beta_lo.write[last] = 0.0f; // irrelevant, [-1,1] always falls back anyway
		p_surface->shadow_ring_sin_beta_hi.write[last] = 0.0f; // irrelevant, [-1,1] always falls back anyway
	}
}

// godot-ports#53, redesigned (followup, v2): temporal coherence.
// p_last_dot/p_snapshot (both null unless the caller wants temporal
// tracking for THIS exact instance+surface; mutated IN PLACE, see the
// call site) enable a per-triangle reuse-or-retest decision, still
// PROVEN correct, not a heuristic margin -- but no longer needing a
// fresh dot product against
// last frame's exact direction for every triangle on every frame (the
// ORIGINAL design's actual bottleneck: it measured "about the same cost
// as the real test," because it WAS almost the real test, just against
// L_old instead of L_new).
//
// Per triangle, this version persists the ACTUAL dot value from whenever
// it was last truly retested (last_dot), plus a cumulative margin that
// only grows while the triangle keeps being reused and resets to 0 the
// moment it's retested. For light directions L_0 (direction last_dot was
// computed against) ... L_k (this frame), the triangle inequality on
// vector norms gives
//   |L_k - L_0| <= sum_{i=1}^{k} |L_i - L_i-1|
// so a running SUM of single-frame deltas (cum_margin) is a valid, if
// looser-than-exact, upper bound on the true cumulative delta -- the same
// Cauchy-Schwarz argument as before then applies against that bound:
//   |dot(n, L_k) - dot(n, L_0)| <= |L_k - L_0| <= cum_margin
// so if |last_dot| exceeds cum_margin * |n|, dot(n, L_k) is still
// PROVABLY on the same side of zero as last_dot -- reused with zero risk
// of being wrong. The looseness (vs. the exact one-frame margin the
// original design used) means a reused triangle can retest slightly
// sooner than strictly necessary under a light path that zigzags a lot;
// for this project's own smooth, roughly-constant-angular-velocity idle-
// bob rotation, the looseness stays small in practice (verified below).
// v2 (this version): the cumulative margin is no longer stored explicitly
// per triangle. Instead each triangle stores last_dot (the real dot value
// as of its last retest) and snapshot (the caller's running per-instance
// cumulative-delta total AT that retest); the margin is derived on read
// as (cumulative_delta_now - snapshot). A first attempt at this design
// stored an explicit per-triangle margin and unconditionally wrote BOTH
// output arrays for every triangle including reused ones -- measured
// WORSE than the pre-existing per-frame-dot-recompute design (the 2 extra
// writes per triangle outweighed the 1 saved dot product). This version
// writes NOTHING at all on the reuse path, mutating the caller's
// persistent arrays in place instead of copying them out and reassigning
// wholesale every frame. The caller resets its running cumulative-delta
// total (and clears/reseeds all per-triangle state) once it grows past a
// fixed threshold, to bound floating-point precision loss in the
// snapshot subtraction over a long play session -- this doesn't affect
// the bound's correctness (proven exact regardless of magnitude), only
// numerical precision.
// godot-ports#55 perf fix: the caller used to reset r_triangles between
// frames via `vol_tris.resize(0)`, which for CowData means "free the
// buffer entirely" (see core/cowdata.h's resize()), not "keep capacity,
// reset size" -- so any animating caster's persistent per-instance
// vol_tris buffer was regrowing from a null pointer every single frame
// (~14 reallocations, doubling from 0 up to its real size) instead of
// settling into a stable buffer reused frame to frame. Measured ~71%
// faster emission-phase time and ~27% less total per-frame shadow cost
// with the fix (see #55 for the full before/after breakdown). Writes now
// go through r_triangles.write[(*r_write_idx)++] = ... at fixed indices
// instead of push_back(), into a buffer the caller guarantees is already
// sized to this call's real worst case (24 verts/triangle -- 2 cap tris
// + up to 3 silhouette-edge quads, 6 verts each -- see the ensure-
// capacity block just below), so nothing in this function ever grows/
// reallocates r_triangles itself.
// godot-ports#50 followup: analytic billboard-disc shadow
// volume. A sphere's silhouette from ANY external viewpoint is always
// EXACTLY a circle of the sphere's own radius, lying in the plane
// through its center perpendicular to the view/light direction -- not
// an approximation, a geometric fact about spheres specifically. A disc
// of that exact radius, built fresh each frame in that exact plane,
// therefore produces a shadow volume IDENTICAL to the real sphere
// mesh's own classify+emit result, for any light direction.
//
// Unlike the general per-triangle path, this needs NO classification and
// NO edge-adjacency walk at all: since the disc always faces the light
// by construction, we already know, unconditionally, which triangles are
// lit (100%, always) and which edges are silhouette walls (100% of the
// outer boundary, always -- the internal fan edges between adjacent
// wedges are NEVER silhouette, since both neighboring wedges are always
// lit too). The only genuinely per-frame quantity is the ring's actual
// 3D positions, since the disc's orientation must track the current
// object-space light direction (which changes every frame purely from
// the caster's own rotation, even though the world-space light is
// fixed) -- the topology (which vertex indices form which triangles)
// never changes and is emitted the same way every call.
static void _build_billboard_disc_shadow_triangles(float p_radius, const Vector3 &p_center_local, const Vector3 &p_light_dir_objspace, float p_extrude_distance, int p_segments, Vector<Vector3> &r_triangles, int *r_write_idx) {
	Vector3 light_dir = p_light_dir_objspace.normalized();
	// Two orthonormal basis vectors spanning the plane perpendicular to
	// light_dir, chosen so basis1 x basis2 == light_dir exactly (verified
	// by the vector triple product identity) -- this fixes the winding
	// convention used below to match the real mesh path's "front cap
	// normal faces the light" rule.
	Vector3 ref = (Math::abs(light_dir.y) < 0.99f) ? Vector3(0, 1, 0) : Vector3(1, 0, 0);
	Vector3 basis1 = light_dir.cross(ref).normalized();
	Vector3 basis2 = light_dir.cross(basis1).normalized();

	int needed = *r_write_idx + p_segments * 12; // (cap + back-cap + wall) = 4 triangles/segment, 3 verts each
	if (r_triangles.size() < needed) {
		r_triangles.resize(needed);
	}

	Vector3 extrude = -light_dir * p_extrude_distance;
	Vector3 center_ext = p_center_local + extrude;

	Vector<Vector3> ring;
	ring.resize(p_segments);
	for (int i = 0; i < p_segments; i++) {
		float theta = (float)i * (2.0f * (float)Math_PI / (float)p_segments);
		ring.write[i] = p_center_local + basis1 * (p_radius * Math::cos(theta)) + basis2 * (p_radius * Math::sin(theta));
	}

	for (int i = 0; i < p_segments; i++) {
		int j = (i + 1) % p_segments;
		Vector3 va = ring[i];
		Vector3 vb = ring[j];
		Vector3 va_ext = va + extrude;
		Vector3 vb_ext = vb + extrude;

		// Front cap wedge: normal along +light_dir (matches "lit triangle"
		// convention -- see the basis construction comment above).
		r_triangles.write[(*r_write_idx)++] = p_center_local;
		r_triangles.write[(*r_write_idx)++] = va;
		r_triangles.write[(*r_write_idx)++] = vb;
		// Back cap wedge: same, extruded, winding reversed.
		r_triangles.write[(*r_write_idx)++] = center_ext;
		r_triangles.write[(*r_write_idx)++] = vb_ext;
		r_triangles.write[(*r_write_idx)++] = va_ext;
		// Silhouette wall quad for this boundary segment -- unconditional,
		// every segment is a silhouette edge by construction.
		r_triangles.write[(*r_write_idx)++] = va;
		r_triangles.write[(*r_write_idx)++] = vb;
		r_triangles.write[(*r_write_idx)++] = vb_ext;
		r_triangles.write[(*r_write_idx)++] = va;
		r_triangles.write[(*r_write_idx)++] = vb_ext;
		r_triangles.write[(*r_write_idx)++] = va_ext;
	}
}

static void _build_shadow_volume_triangles(RasterizerStorageGLFF::Surface *p_surface, const Vector3 &p_light_dir_objspace, float p_extrude_distance, VS::ShadowSilhouetteAlgorithm p_algorithm, int p_ring_radial_segments, int p_ring_count, real_t p_cumulative_delta, Vector<float> *p_last_dot, Vector<float> *p_snapshot, Vector<Vector3> &r_triangles, int *r_write_idx) {
	_build_shadow_topology_if_needed(p_surface);
	int tri_count = p_surface->shadow_tri_indices.size() / 3;
	if (tri_count == 0) {
		return;
	}

	// Worst case: every triangle lit (2 cap tris, 6 verts) and every one
	// of its 3 edges a silhouette wall (2 tris each, 6 verts) -- 24 verts/
	// triangle, never exceeded regardless of real light direction. Only
	// grows the buffer (never shrinks it) -- once an instance's proxy
	// mesh has been built once, every later frame for the same instance
	// finds the buffer already big enough and this is a no-op check, not
	// a real allocation.
	int needed = *r_write_idx + tri_count * 24;
	if (r_triangles.size() < needed) {
		r_triangles.resize(needed);
	}


	PoolVector<Vector3>::Read vr = p_surface->vertices.read();
	const int *tri_idx = p_surface->shadow_tri_indices.ptr();

	// Only this part is genuinely per-frame/light-dependent: which
	// triangles currently face the light. Both the geometric normal
	// (shadow_tri_normal_x/y/z, cached at topology-build time) and the
	// edge adjacency (shadow_edges/shadow_edge_owner0/1) were already
	// built (or reused from the cache) above -- this is now just a dot
	// product per triangle against a cached vector, no vertex reads, no
	// cross product.
	Vector<bool> faces_light;
	faces_light.resize(tri_count);
	const float *nx = p_surface->shadow_tri_normal_x.ptr();
	const float *ny = p_surface->shadow_tri_normal_y.ptr();
	const float *nz = p_surface->shadow_tri_normal_z.ptr();

	// godot-ports#53: temporal coherence takes priority over the
	// silhouette-algorithm axis when the caller actually has usable
	// previous-frame state for this instance+surface (same mesh, same
	// triangle count) -- see the proof in this function's own leading
	// comment block for why this per-triangle reuse-or-retest is exact,
	// not approximate.
	bool want_temporal = p_last_dot != nullptr && p_snapshot != nullptr;
	bool have_valid_temporal_state = want_temporal && p_last_dot->size() == tri_count && p_snapshot->size() == tri_count;
	if (have_valid_temporal_state) {
		const float *nlen = p_surface->shadow_tri_normal_len.ptr();
		for (int t = 0; t < tri_count; t++) {
			real_t cum_margin = p_cumulative_delta - (real_t)(*p_snapshot)[t];
			real_t d_old = (real_t)(*p_last_dot)[t];
			real_t len = nlen[t];
			if (len > CMP_EPSILON && Math::abs(d_old) > cum_margin * len) {
				// Provably can't have crossed zero since it was last truly
				// tested -- reuse directly. NO writes at all: last_dot and
				// snapshot remain correct as-is for however many more
				// frames this triangle keeps qualifying for reuse.
				faces_light.write[t] = d_old > 0.0f;
				continue;
			}
			// Degenerate normal, or within the provable-uncertainty band --
			// exact retest against the real per-frame light direction, and
			// re-snapshot since this triangle now has a fresh reference.
			real_t d_new = nx[t] * p_light_dir_objspace.x + ny[t] * p_light_dir_objspace.y + nz[t] * p_light_dir_objspace.z;
			faces_light.write[t] = d_new > 0.0f;
			p_last_dot->write[t] = (float)d_new;
			p_snapshot->write[t] = (float)p_cumulative_delta;
		}
	} else if (want_temporal) {
		// No valid previous state yet (bootstrap frame, or right after the
		// caller reset/invalidated it) -- full exact retest for every
		// triangle, seeding last_dot/snapshot for future frames. A
		// one-time cost, never paid again on the steady-state reused path.
		if (p_last_dot->size() != tri_count) {
			p_last_dot->resize(tri_count);
			p_snapshot->resize(tri_count);
		}
		for (int t = 0; t < tri_count; t++) {
			real_t d_new = nx[t] * p_light_dir_objspace.x + ny[t] * p_light_dir_objspace.y + nz[t] * p_light_dir_objspace.z;
			faces_light.write[t] = d_new > 0.0f;
			p_last_dot->write[t] = (float)d_new;
			p_snapshot->write[t] = (float)p_cumulative_delta;
		}
	} else if (p_algorithm == VS::SHADOW_SILHOUETTE_ALGORITHM_NORMAL_CONE) {
		_build_shadow_clusters_if_needed(p_surface);
		const int *order = p_surface->shadow_cluster_tri_order.ptr();
		for (int c = 0; c < 6; c++) {
			int start = p_surface->shadow_cluster_tri_start[c];
			int count = p_surface->shadow_cluster_tri_count[c];
			if (count == 0) {
				continue;
			}
			const Vector3 &C = p_surface->shadow_cluster_dir[c];
			float dot_cl = C.x * p_light_dir_objspace.x + C.y * p_light_dir_objspace.y + C.z * p_light_dir_objspace.z;
			float sin_alpha = p_surface->shadow_cluster_sin_alpha[c];
			if (dot_cl > sin_alpha) {
				// angle(C, L) < 90 - alpha: every triangle in the cluster
				// clears 90 degrees even at its widest deviation -- all lit.
				for (int i = 0; i < count; i++) {
					faces_light.write[order[start + i]] = true;
				}
			} else if (dot_cl < -sin_alpha) {
				// angle(C, L) > 90 + alpha: symmetric guarantee -- all dark.
				for (int i = 0; i < count; i++) {
					faces_light.write[order[start + i]] = false;
				}
			} else {
				// Gray band: light falls close enough to this cluster's
				// own 90-degree line that individual members could
				// disagree with the cluster average -- resolve each one
				// exactly, same test the FULL algorithm always uses.
				for (int i = 0; i < count; i++) {
					int t = order[start + i];
					faces_light.write[t] = (nx[t] * p_light_dir_objspace.x + ny[t] * p_light_dir_objspace.y + nz[t] * p_light_dir_objspace.z) > 0.0f;
				}
			}
		}
	} else if (p_algorithm == VS::SHADOW_SILHOUETTE_ALGORITHM_RING_SEGMENT && p_ring_radial_segments > 0) {
		// godot-ports#50: ring-level coarse cull, only for content with a
		// real declared ring/radial-segment topology (SphereMesh/
		// CylinderMesh -- see mesh_instance.cpp's push site). If the
		// requested topology doesn't actually match this surface's real
		// triangle count, _build_shadow_rings_if_needed() leaves the ring
		// cache empty (shadow_ring_actual_count == 0) and this whole branch
		// safely degrades to the plain per-triangle test below.
		_build_shadow_rings_if_needed(p_surface, p_ring_radial_segments, p_ring_count);
		int ring_n = p_surface->shadow_ring_actual_count;
		if (ring_n == 0) {
			for (int t = 0; t < tri_count; t++) {
				faces_light.write[t] = (nx[t] * p_light_dir_objspace.x + ny[t] * p_light_dir_objspace.y + nz[t] * p_light_dir_objspace.z) > 0.0f;
			}
		} else {
			for (int r = 0; r < ring_n; r++) {
				int start = p_surface->shadow_ring_tri_start[r];
				int count = p_surface->shadow_ring_tri_count[r];

				if (p_surface->shadow_ring_has_degenerate[r]) {
					// godot-ports#50 bugfix: never blanket-resolve a ring
					// containing a degenerate triangle (both pole rings) --
					// see the field comment on shadow_ring_has_degenerate.
					for (int i = start; i < start + count; i++) {
						faces_light.write[i] = (nx[i] * p_light_dir_objspace.x + ny[i] * p_light_dir_objspace.y + nz[i] * p_light_dir_objspace.z) > 0.0f;
					}
					continue;
				}

				// godot-ports#53-followup perf fix: beta_lo/beta_hi are
				// cached at ring-build time now (pure function of this
				// ring's topology, never the per-frame light direction)
				// -- see the field comment on shadow_ring_beta_lo. Removes
				// 2 acos() calls per ring per frame that used to be paid
				// here unconditionally, part of the overhead #50's own
				// closing comment identified as the likely regression cause.
				//
				// godot-ports#50 followup (algebraic): also
				// pass cos(beta_lo/hi) (== the already-cached max/min_cos_
				// from_y, clamped) and sin(beta_lo/hi) (newly cached) so
				// _ring_dot_bounds() can compute cos(beta +- delta) via an
				// exact angle-sum identity instead of calling cos() itself
				// -- see that function's own comment.
				float beta_lo = p_surface->shadow_ring_beta_lo[r];
				float beta_hi = p_surface->shadow_ring_beta_hi[r];
				float cos_beta_lo = CLAMP(p_surface->shadow_ring_max_cos_from_y[r], -1.0f, 1.0f);
				float cos_beta_hi = CLAMP(p_surface->shadow_ring_min_cos_from_y[r], -1.0f, 1.0f);
				float sin_beta_lo = p_surface->shadow_ring_sin_beta_lo[r];
				float sin_beta_hi = p_surface->shadow_ring_sin_beta_hi[r];
				float min_dot, max_dot;
				_ring_dot_bounds(beta_lo, beta_hi, cos_beta_lo, sin_beta_lo, cos_beta_hi, sin_beta_hi, p_light_dir_objspace, min_dot, max_dot);

				if (min_dot > 0.0f) {
					for (int i = 0; i < count; i++) {
						faces_light.write[start + i] = true;
					}
				} else if (max_dot <= 0.0f) {
					for (int i = 0; i < count; i++) {
						faces_light.write[start + i] = false;
					}
				} else {
					for (int i = start; i < start + count; i++) {
						faces_light.write[i] = (nx[i] * p_light_dir_objspace.x + ny[i] * p_light_dir_objspace.y + nz[i] * p_light_dir_objspace.z) > 0.0f;
					}
				}
			}
		}
	} else {
		// SHADOW_SILHOUETTE_ALGORITHM_FULL (the default) and any algorithm
		// not yet implemented/applicable (including RING_SEGMENT requested
		// on content with no declared ring topology) fall back to this
		// exact, unconditional per-triangle test -- always correct, just
		// O(tri_count).
		for (int t = 0; t < tri_count; t++) {
			faces_light.write[t] = (nx[t] * p_light_dir_objspace.x + ny[t] * p_light_dir_objspace.y + nz[t] * p_light_dir_objspace.z) > 0.0f;
		}
	}

	// godot-ports#53 v2: no separate "hand back to caller" step needed --
	// the temporal-coherence and bootstrap branches above already mutate
	// p_last_dot/p_snapshot (the caller's own persistent storage) directly
	// in place, covering every branch that can run when temporal coherence
	// is the active mode (NORMAL_CONE/RING_SEGMENT below are only ever
	// reached when it is NOT).

	Vector3 extrude = -p_light_dir_objspace.normalized() * p_extrude_distance;

	// Caps: exactly one front+back cap pair per light-facing triangle,
	// nothing shared between triangles here -- unchanged from before.
	for (int t = 0; t < tri_count; t++) {
		if (!faces_light[t]) {
			continue;
		}
		Vector3 vp0 = vr[tri_idx[t * 3 + 0]], vp1 = vr[tri_idx[t * 3 + 1]], vp2 = vr[tri_idx[t * 3 + 2]];

		// Front cap: the light-facing triangle itself, unmodified winding.
		r_triangles.write[(*r_write_idx)++] = vp0;
		r_triangles.write[(*r_write_idx)++] = vp1;
		r_triangles.write[(*r_write_idx)++] = vp2;
		// Back cap: the same triangle extruded, winding REVERSED so it
		// faces the opposite way once translated behind the object --
		// this is what closes the volume correctly for z-pass counting.
		r_triangles.write[(*r_write_idx)++] = vp0 + extrude;
		r_triangles.write[(*r_write_idx)++] = vp2 + extrude;
		r_triangles.write[(*r_write_idx)++] = vp1 + extrude;
	}

	// godot-ports#48 phase 2: silhouette walls. Two prior restructurings of
	// this loop were tried and rejected (see the #48 comment thread for
	// the numbers): a pure edge-centric walk gave up the outer loop's
	// cheap "skip dark triangles entirely" and roughly broke even; adding
	// a per-frame visited-edge tracking array on top of the original
	// per-triangle walk cost MORE than the redundant owners-list rescans
	// it eliminated. The real bottleneck was never redundant computation
	// -- there isn't any real math in this loop to redo (determining
	// silhouette-ness is pure lookups/comparisons, no floating point at
	// all) -- it's memory INDIRECTION: shadow_edges[ei].owner_tris is a
	// separate heap-allocated Vector<int> PER EDGE, so reading a shared
	// edge's 1-2 owners meant hopping into a scattered, individually
	// allocated buffer for every edge, every frame. shadow_edge_owner0/1
	// (flat arrays, built once alongside the rest of the topology cache)
	// replace that hop with a single direct array read, keeping the
	// original triangle-centric outer loop (still skips dark triangles
	// for ~free) and the original per-triangle emission (still uses `t`'s
	// own vi[e]/vi[(e+1)%3] directly, no reverse-search needed to recover
	// a specific owner's directed edge order).
	for (int t = 0; t < tri_count; t++) {
		if (!faces_light[t]) {
			continue;
		}
		int vi[3] = { tri_idx[t * 3 + 0], tri_idx[t * 3 + 1], tri_idx[t * 3 + 2] };
		for (int e = 0; e < 3; e++) {
			int a = vi[e];
			int b = vi[(e + 1) % 3];
			int ei = p_surface->shadow_tri_edges[t * 3 + e];
			int o1 = p_surface->shadow_edge_owner1[ei];
			bool is_silhouette;
			if (o1 == -1) {
				is_silhouette = true; // boundary edge -- t is its only owner
			} else if (o1 == -2) {
				// Rare non-manifold case (3+ owners) -- fast arrays can't
				// represent it, fall back to the full owners-list scan:
				// silhouette from t's perspective iff some OTHER owner
				// doesn't face the light. Same logic (and cost) as the
				// very first version of this loop had for every edge.
				const Vector<int> &owners = p_surface->shadow_edges[ei].owner_tris;
				is_silhouette = false;
				for (int k = 0; k < owners.size(); k++) {
					if (owners[k] != t && !faces_light[owners[k]]) {
						is_silhouette = true;
						break;
					}
				}
			} else {
				// The overwhelmingly common case: exactly 2 owners, one
				// of which is `t` itself. Silhouette iff the OTHER owner
				// doesn't face the light -- both lit means this edge is
				// purely interior, no wall needed.
				int o0 = p_surface->shadow_edge_owner0[ei];
				int other = (o0 == t) ? o1 : o0;
				is_silhouette = !faces_light[other];
			}
			if (!is_silhouette) {
				continue;
			}
			Vector3 va = vr[a];
			Vector3 vb = vr[b];
			Vector3 va_ext = va + extrude;
			Vector3 vb_ext = vb + extrude;
			// Side quad (split into 2 triangles), wound to match the front
			// cap's own directed-edge sense so the whole volume's outward
			// winding stays consistent.
			r_triangles.write[(*r_write_idx)++] = va;
			r_triangles.write[(*r_write_idx)++] = vb;
			r_triangles.write[(*r_write_idx)++] = vb_ext;
			r_triangles.write[(*r_write_idx)++] = va;
			r_triangles.write[(*r_write_idx)++] = vb_ext;
			r_triangles.write[(*r_write_idx)++] = va_ext;
		}
	}
}

// godot-ports#26 perf fix: per-instance cache of a fully-built shadow
// volume (see its use in _render_primary_shadow_and_relight() below for the
// full reasoning). Keyed by the instance pointer -- stable/persistent for a
// given logical node across frames, but not tied to that node's lifetime,
// so entries for since-destroyed instances would otherwise accumulate
// forever over a long play session (e.g. this project's own Squash the
// Creeps, which spawns a new Mob every 0.5s indefinitely). Pruned by a
// simple size cap rather than real lifecycle tracking (which would need a
// destroy hook this cull-result-only code path doesn't have): once the
// cache holds more entries than a single frame plausibly needs, it's
// cheaper and simpler to drop the whole thing and let it repopulate from
// scratch (a one-frame cost) than to chase down which entries are actually
// stale.
// godot-ports#52: direction-quantized precomputed silhouette caching.
// Fixed set of 26 evenly-spread unit directions (a cube's 6 face normals +
// 12 edge midpoint directions + 8 corner directions, all normalized) --
// a standard, simple discrete covering of the sphere of directions, not
// hand-tuned. Real per-frame cost is just finding the nearest of these 26
// via max dot product (26 dot products + compares, no trig) -- cheap
// regardless of whether the result hits or misses the object-space light
// direction's own per-instance cache slot.
static const Vector3 DIRECTION_BUCKET_DIRS_RAW[26] = {
	// 6 face directions
	Vector3(1, 0, 0), Vector3(-1, 0, 0), Vector3(0, 1, 0), Vector3(0, -1, 0), Vector3(0, 0, 1), Vector3(0, 0, -1),
	// 12 edge directions
	Vector3(1, 1, 0), Vector3(1, -1, 0), Vector3(-1, 1, 0), Vector3(-1, -1, 0),
	Vector3(1, 0, 1), Vector3(1, 0, -1), Vector3(-1, 0, 1), Vector3(-1, 0, -1),
	Vector3(0, 1, 1), Vector3(0, 1, -1), Vector3(0, -1, 1), Vector3(0, -1, -1),
	// 8 corner directions
	Vector3(1, 1, 1), Vector3(1, 1, -1), Vector3(1, -1, 1), Vector3(1, -1, -1),
	Vector3(-1, 1, 1), Vector3(-1, 1, -1), Vector3(-1, -1, 1), Vector3(-1, -1, -1)
};
static const int DIRECTION_BUCKET_COUNT = 26;

static Vector3 g_direction_bucket_dirs[DIRECTION_BUCKET_COUNT];
static bool g_direction_bucket_dirs_init = false;

static int _direction_bucket_index(const Vector3 &p_dir_objspace) {
	if (!g_direction_bucket_dirs_init) {
		for (int i = 0; i < DIRECTION_BUCKET_COUNT; i++) {
			g_direction_bucket_dirs[i] = DIRECTION_BUCKET_DIRS_RAW[i].normalized();
		}
		g_direction_bucket_dirs_init = true;
	}
	Vector3 n = p_dir_objspace.normalized();
	int best = 0;
	real_t best_dot = -2.0;
	for (int i = 0; i < DIRECTION_BUCKET_COUNT; i++) {
		real_t d = n.dot(g_direction_bucket_dirs[i]);
		if (d > best_dot) {
			best_dot = d;
			best = i;
		}
	}
	return best;
}

struct ShadowVolumeCacheEntry {
	Transform transform;
	Vector3 light_dir_objspace;
	RasterizerStorageGLFF::Mesh *mesh = nullptr;
	// godot-ports#49/#54: included in the cache key so a script changing an
	// instance's shadow_silhouette_algorithm at runtime (rare, but possible)
	// invalidates the cache instead of silently reusing volume geometry
	// built under the OLD algorithm for one stale frame.
	VS::ShadowSilhouetteAlgorithm algorithm = VS::SHADOW_SILHOUETTE_ALGORITHM_FULL;
	// godot-ports#50: also part of the cache key for the same reason --
	// only meaningful when algorithm == RING_SEGMENT, but cheap to compare
	// unconditionally.
	int ring_radial_segments = 0;
	int ring_count = 0;
	// godot-ports#52: -1 means "built for the exact per-frame light
	// direction" (shadow_temporal_cache == NONE, today's default
	// behavior); >= 0 means "built for direction bucket N's own
	// representative direction, not the real per-frame one" -- see
	// _direction_bucket_index()'s own comment for what this trades away.
	int bucket_index = -1;
	// godot-ports#55: vol_tris is a persistent scratch buffer that only
	// ever GROWS (see the call site's own comment for why) -- vol_tris.
	// size() is its allocated capacity, not how much of it is actually
	// valid this frame. vol_tris_valid (a vertex count, same units
	// .size() used to be trusted for) is the real "how much to draw"
	// value now.
	Vector<Vector3> vol_tris;
	int vol_tris_valid = 0;
	// godot-ports#53 (v2): per-surface, per-triangle cached reference dot
	// value and a "snapshot" of temporal_cumulative_delta at the point it
	// was last recorded, only populated/consumed when shadow_temporal_cache
	// == TEMPORAL_COHERENCE. Indexed [surface_index][triangle_index].
	// Mutated IN PLACE by _build_shadow_volume_triangles() (never copied
	// out and reassigned) -- a reused triangle touches neither array at
	// all. Reset (cleared) whenever the mesh changes or temporal_cumulative_
	// delta crosses its reset threshold, so stale data can never be
	// misread against new state. See _build_shadow_volume_triangles()'s
	// own leading comment for the full proof.
	Vector<Vector<float>> temporal_last_dot;
	Vector<Vector<float>> temporal_snapshot;
	float temporal_cumulative_delta = 0.0f;
};
static Map<RasterizerScene::InstanceBase *, ShadowVolumeCacheEntry> shadow_volume_cache;
static const int SHADOW_VOLUME_CACHE_MAX_ENTRIES = 256;

// The stencil-volume + additive-relight frame pass. Called once per frame
// (not per-instance) from render_scene(), AFTER the normal opaque pass has
// already populated the real color+depth buffers -- the shadow volumes'
// own depth test needs to compare against that real scene depth to know
// which fragments the shadow-casting light's ray actually reaches before
// hitting real geometry. p_light_dir_world is GL's own light-position
// convention already used elsewhere in this file: the direction FROM a
// surface TOWARD the light, not the direction the light travels.
// Shadow map lookup for the relight pass (see _render_shadow_map()): an
// ARB_shadow depth texture on its own texture unit, coordinates from
// eye-linear texgen (world -> shadow texture space).
#define GLFF_TEXTURE_COMPARE_MODE 0x884C
#define GLFF_TEXTURE_COMPARE_FUNC 0x884D
#define GLFF_COMPARE_R_TO_TEXTURE 0x884E
#define GLFF_DEPTH_TEXTURE_MODE 0x884B
struct _GLFFShadowMapLookup {
	GLuint texture = 0;
	int unit = 1;
	CameraMatrix world_to_shadow;
};

// Additive: the unit multiplies the colour by visibility (1 lit, 0 in
// shadow). Subtractive: it puts "in shadow" into alpha for an alpha test.
// Must be called while the modelview is the view matrix (texgen planes).
static void _shadow_lookup_begin(const _GLFFShadowMapLookup *p_sm, bool p_subtractive) {
	glActiveTexture(GL_TEXTURE0 + p_sm->unit);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, p_sm->texture);
	glTexParameteri(GL_TEXTURE_2D, GLFF_TEXTURE_COMPARE_FUNC, p_subtractive ? GL_GEQUAL : GL_LEQUAL);
	glTexParameteri(GL_TEXTURE_2D, GLFF_DEPTH_TEXTURE_MODE, p_subtractive ? GL_ALPHA : GL_LUMINANCE);
	if (p_subtractive) {
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
		glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_REPLACE);
		glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_PREVIOUS);
		glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
		glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
		glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, GL_TEXTURE);
		glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA, GL_SRC_ALPHA);
	} else {
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	}
	const CameraMatrix &m = p_sm->world_to_shadow;
	static const GLenum coords[4] = { GL_S, GL_T, GL_R, GL_Q };
	static const GLenum gens[4] = { GL_TEXTURE_GEN_S, GL_TEXTURE_GEN_T, GL_TEXTURE_GEN_R, GL_TEXTURE_GEN_Q };
	for (int r = 0; r < 4; r++) {
		// Row r of the matrix; eye-linear planes given while the modelview
		// is the view matrix act on world coordinates.
		GLfloat plane[4] = { (GLfloat)m.matrix[0][r], (GLfloat)m.matrix[1][r], (GLfloat)m.matrix[2][r], (GLfloat)m.matrix[3][r] };
		glTexGeni(coords[r], GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
		glTexGenfv(coords[r], GL_EYE_PLANE, plane);
		glEnable(gens[r]);
	}
	glMatrixMode(GL_TEXTURE);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glActiveTexture(GL_TEXTURE0);
}

static void _shadow_lookup_end(const _GLFFShadowMapLookup *p_sm) {
	glActiveTexture(GL_TEXTURE0 + p_sm->unit);
	glDisable(GL_TEXTURE_GEN_S);
	glDisable(GL_TEXTURE_GEN_T);
	glDisable(GL_TEXTURE_GEN_R);
	glDisable(GL_TEXTURE_GEN_Q);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glBindTexture(GL_TEXTURE_2D, 0);
	glDisable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE0);
}

static void _render_primary_shadow_and_relight(RasterizerStorageGLFF *p_storage, _GLFFLightSetup *p_light_setup, GLenum p_gl_light, const Vector3 &p_light_dir_world, const Transform &p_cam_transform, const CameraMatrix &p_cam_projection, RasterizerScene::InstanceBase **p_cull_result, int p_cull_count, bool p_subtractive, const Color &p_ambient_color, int p_max_distance_casters, int p_max_priority_casters, const _GLFFShadowMapLookup *p_shadow_map = nullptr) {
	if (shadow_volume_cache.size() > SHADOW_VOLUME_CACHE_MAX_ENTRIES) {
		shadow_volume_cache.clear();
	}
	static const float SHADOW_EXTRUDE_DISTANCE = 200.0f;

	// godot-ports#26 perf fix: shadow-caster budget. The per-instance
	// volume cache above only pays off for casters that stay still --
	// real content (this project's own Squash the Creeps) can have every
	// single shadow-casting instance animating every frame (Player and
	// every Mob share a continuous idle-bob AnimationPlayer), so caching
	// alone doesn't bound the cost as caster count grows over a long
	// session (MobTimer spawns a new one every 0.5s, indefinitely, with
	// nothing despawning them but leaving the screen or being squashed).
	// Cap the real silhouette-extraction + stencil-draw work to the
	// MAX_DISTANCE_CASTERS instances closest to the camera -- a reasonable
	// proxy for "large enough on screen for its shadow to actually read
	// as one," since a shadow from something far away/small on screen is
	// the least likely to be missed. Selection is a bounded O(p_cull_count
	// * MAX_DISTANCE_CASTERS) partial selection (track the current worst
	// of the kept set, replace it when something closer turns up) rather
	// than a full sort, since the budget is small and fixed regardless of
	// how many total casters exist. Instances beyond the budget simply
	// don't cast a shadow this frame -- they're still fully relit and
	// still correctly receive shadows cast by the instances that made the
	// cut, only their own casting is skipped, the same real trade-off
	// "max shadow casters" budgets make in modern engines.
	//
	// PRIORITY_SHADOW_LAYER_BIT is a separate, unconditional guarantee on
	// top of that distance budget: an instance with this bit set in its
	// layer_mask (VisualInstance's existing, already-editor-exposed
	// `layers` property -- no new engine API needed) always casts a
	// shadow this frame regardless of distance to camera. Exists because
	// distance-to-camera is only a proxy for "will be missed if it
	// doesn't cast a shadow" -- it breaks down for a specific, important
	// case this project's own camera setup hits directly: Main.tscn's
	// Camera is a fixed Position3D rig, not something that follows the
	// Player, so the Player can end up farther from the camera than a
	// cluster of Mobs converging on it and lose its budget slot to them
	// even though the Player losing its own shadow is far more
	// noticeable than any one Mob losing its. Content opts a specific
	// instance into this guarantee by setting the bit itself (e.g.
	// Player.gd could call set_layer_mask_bit(31, true) in _ready()) --
	// this file only defines which bit means "always cast," it doesn't
	// decide who gets it.
	static const uint32_t PRIORITY_SHADOW_LAYER_BIT = 1u << 31;
	// godot-ports#47: MAX_DISTANCE_CASTERS/MAX_PRIORITY_CASTERS are now a
	// per-light configurable budget (Light.shadow_max_distance_casters/
	// shadow_max_priority_casters, defaulting to today'''s exact 3/8)
	// instead of hardcoded constants -- clamped to a fixed absolute
	// ceiling so the backing arrays below can stay plain fixed-size stack
	// arrays rather than needing a heap allocation for an arbitrary runtime
	// size.
	static const int ABSOLUTE_MAX_PRIORITY_CASTERS = 32;
	static const int ABSOLUTE_MAX_DISTANCE_CASTERS = 64;
	const int MAX_PRIORITY_CASTERS = CLAMP(p_max_priority_casters, 0, ABSOLUTE_MAX_PRIORITY_CASTERS);
	const int MAX_DISTANCE_CASTERS = CLAMP(p_max_distance_casters, 0, ABSOLUTE_MAX_DISTANCE_CASTERS);
	int caster_idx[ABSOLUTE_MAX_PRIORITY_CASTERS + ABSOLUTE_MAX_DISTANCE_CASTERS];
	float caster_dist_sq[ABSOLUTE_MAX_DISTANCE_CASTERS];
	int priority_count = 0;
	int distance_count = 0;
	for (int i = 0; i < p_cull_count; i++) {
		RasterizerScene::InstanceBase *instance = p_cull_result[i];
		if (!instance->visible || instance->base_type != VS::INSTANCE_MESH) {
			continue;
		}
		if (instance->cast_shadows == VS::SHADOW_CASTING_SETTING_OFF) {
			continue;
		}
		// Billboarded / fixed-size meshes are drawn with a camera-dependent
		// transform, so a volume built from instance->transform wouldn't
		// match them. The billboard-disc source doesn't depend on it.
		if (instance->shadow_geometry_source != VS::SHADOW_GEOMETRY_SOURCE_BILLBOARD_DISC && _shader_overrides_transform(_instance_first_shader(p_storage, instance, p_storage->mesh_owner.getornull(instance->base)))) {
			continue;
		}
		if ((instance->layer_mask & PRIORITY_SHADOW_LAYER_BIT) && priority_count < MAX_PRIORITY_CASTERS) {
			caster_idx[priority_count] = i;
			priority_count++;
			continue;
		}
		float dist_sq = instance->transform.origin.distance_squared_to(p_cam_transform.origin);
		if (distance_count < MAX_DISTANCE_CASTERS) {
			caster_idx[MAX_PRIORITY_CASTERS + distance_count] = i;
			caster_dist_sq[distance_count] = dist_sq;
			distance_count++;
		} else {
			int worst = 0;
			for (int k = 1; k < MAX_DISTANCE_CASTERS; k++) {
				if (caster_dist_sq[k] > caster_dist_sq[worst]) {
					worst = k;
				}
			}
			if (dist_sq < caster_dist_sq[worst]) {
				caster_idx[MAX_PRIORITY_CASTERS + worst] = i;
				caster_dist_sq[worst] = dist_sq;
			}
		}
	}
	// Compact the two ranges (priority casters at [0, priority_count),
	// distance casters stored starting at a fixed offset) into one
	// contiguous [0, caster_count) run the draw loop can walk plainly.
	for (int k = 0; k < distance_count; k++) {
		caster_idx[priority_count + k] = caster_idx[MAX_PRIORITY_CASTERS + k];
	}
	int caster_count = priority_count + distance_count;

	glDisable(GL_LIGHTING);
	glDisable(GL_TEXTURE_2D);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_NORMAL_ARRAY);
	glEnableClientState(GL_VERTEX_ARRAY);

	// With a shadow map there are no volumes: the relight pass looks the
	// map up instead (no stencil test).
	if (!p_shadow_map) {
	// Stencil is now cleared once, up front, alongside the frame's main
	// color+depth clear (see render_scene()'s own comment on this) --
	// not re-cleared here.
	glEnable(GL_STENCIL_TEST);
	glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
	glDepthMask(GL_FALSE);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	glStencilFunc(GL_ALWAYS, 0, 0xFF);

	// Self-shadow z-fighting fix: a shadow volume's own front cap is built
	// directly from the caster's light-facing triangles (see
	// _build_shadow_volume_triangles()), so for any caster whose own
	// surface faces the light -- which for a flat receiver like a ground
	// plane (a default SHADOW_CASTING_SETTING_ON GeometryInstance, same as
	// everything else) means its own visible top surface -- the cap is
	// EXACTLY coincident with geometry the opaque base pass already wrote
	// into the depth buffer. Testing that cap with GL_LESS against its own
	// identical depth is a coin flip decided by FP rounding, which differs
	// frame to frame as the camera moves -- exactly the "ground flickers
	// like a light switching on/off" symptom, since the ground is most of
	// the screen. A small constant polygon offset pushes the cap's tested
	// depth reliably farther than the real surface, so the coincident case
	// deterministically resolves to "not in front of itself" (the
	// physically sane answer -- a single-layer surface cannot occlude
	// itself) instead of flickering.
	glEnable(GL_POLYGON_OFFSET_FILL);
	glPolygonOffset(1.0f, 4.0f);

	for (int ci = 0; ci < caster_count; ci++) {
		RasterizerScene::InstanceBase *instance = p_cull_result[caster_idx[ci]];
		RasterizerStorageGLFF::Mesh *mesh = p_storage->mesh_owner.getornull(instance->base);
		if (!mesh) {
			continue;
		}

		// godot-ports#51: LOD proxy geometry source -- walk a separate,
		// lower-poly Mesh for shadow-volume construction instead of the
		// actual render mesh, when explicitly assigned. Purely a
		// substitution at THIS point (which Surfaces get walked below);
		// everything else about this instance (its own transform, the
		// per-instance cache, the light direction) is unaffected, and the
		// proxy is assumed authored in the same local coordinate space as
		// the render mesh (same convention as shadow_lod_proxy_mesh's own
		// property doc). An invalid/unresolvable proxy RID (never
		// assigned, or a freed resource) safely falls back to the real
		// render mesh -- GLFF never silently drops a caster's shadow for a
		// misconfigured proxy.
		RasterizerStorageGLFF::Mesh *shadow_mesh = mesh;
		if (instance->shadow_geometry_source == VS::SHADOW_GEOMETRY_SOURCE_LOD_PROXY && instance->shadow_lod_proxy_mesh.is_valid()) {
			RasterizerStorageGLFF::Mesh *proxy = p_storage->mesh_owner.getornull(instance->shadow_lod_proxy_mesh);
			if (proxy) {
				shadow_mesh = proxy;
			}
		}

		Basis inv_rot = instance->transform.basis.orthonormalized().transposed();
		Vector3 light_dir_objspace = inv_rot.xform(p_light_dir_world).normalized();

		// godot-ports#26 perf fix: the fully-built shadow volume (front
		// cap + extruded silhouette walls + back cap, across all of this
		// instance's surfaces) is cached per-instance and only rebuilt
		// when something it actually depends on changes -- its own
		// transform (world position/orientation), the mesh it's using,
		// or the light direction in its own object space. For a caster
		// that never moves (level geometry, a static Ground plane) this
		// is every field, every frame, forever -- exactly the case that
		// used to pay the full CPU-side silhouette-extraction cost (a
		// per-triangle light-facing test plus a walk of every candidate
		// silhouette edge) for literally zero change in output. Genuinely
		// moving/rotating casters (this project's own Player/Mob, both
		// using a continuous idle-bob AnimationPlayer) still rebuild
		// every frame, same as before -- their transform really does
		// change every frame, so the cache correctly never hits for them.
		// Keyed by the instance pointer, which is stable/persistent for a
		// given logical node across frames (VisualServerScene::Instance
		// objects are created once and reused by culling, not recreated
		// per frame) -- see the cache's own pruning comment further down
		// for how a since-destroyed instance's stale entry gets cleared
		// out rather than accumulating forever.
		// godot-ports#52: direction-quantized caching. When selected, snap
		// light_dir_objspace to the nearest of 26 fixed bucket directions
		// and key/build the cache off the BUCKET's own representative
		// direction instead of the real per-frame one -- trades a small,
		// bounded silhouette error (using the nearest sampled direction
		// instead of the true one) for a cache that stays hit across many
		// consecutive frames of a rotating caster (as long as it hasn't
		// crossed into a different bucket), instead of missing every
		// single frame the way the NONE default does for anything that
		// rotates. Unlike the transform-exact NONE mode, this doesn't
		// depend on translation at all (silhouette shape is a pure
		// function of object-space light direction, never position), so
		// the cache key intentionally omits `transform`.
		bool use_bucket = instance->shadow_temporal_cache == VS::SHADOW_TEMPORAL_CACHE_DIRECTION_QUANTIZED;
		int bucket_idx = use_bucket ? _direction_bucket_index(light_dir_objspace) : -1;
		Vector3 build_light_dir = use_bucket ? g_direction_bucket_dirs[bucket_idx] : light_dir_objspace;

		Map<RasterizerScene::InstanceBase *, ShadowVolumeCacheEntry>::Element *CE = shadow_volume_cache.find(instance);
		bool cache_hit;
		if (use_bucket) {
			cache_hit = CE && CE->value().mesh == shadow_mesh && CE->value().algorithm == instance->shadow_silhouette_algorithm && CE->value().ring_radial_segments == instance->shadow_ring_radial_segments && CE->value().ring_count == instance->shadow_ring_count && CE->value().bucket_index == bucket_idx;
		} else {
			cache_hit = CE && CE->value().mesh == shadow_mesh && CE->value().transform == instance->transform && CE->value().light_dir_objspace == light_dir_objspace && CE->value().algorithm == instance->shadow_silhouette_algorithm && CE->value().ring_radial_segments == instance->shadow_ring_radial_segments && CE->value().ring_count == instance->shadow_ring_count && CE->value().bucket_index == -1;
		}
		if (!CE) {
			CE = shadow_volume_cache.insert(instance, ShadowVolumeCacheEntry());
		}
		if (!cache_hit) {
			// godot-ports#53 v2: mutate temporal_last_dot/temporal_snapshot
			// IN PLACE (no copy-out/reassign-wholesale each frame). Only
			// meaningful if the previous entry is for the SAME mesh with
			// the SAME surface count -- a mesh swap invalidates temporal
			// state the same way it invalidates everything else cached
			// here. Read the previous light direction BEFORE it gets
			// overwritten below.
			bool want_temporal = instance->shadow_temporal_cache == VS::SHADOW_TEMPORAL_CACHE_TEMPORAL_COHERENCE;
			bool temporal_shape_ok = want_temporal && CE->value().mesh == shadow_mesh && CE->value().temporal_last_dot.size() == shadow_mesh->surfaces.size() && CE->value().temporal_snapshot.size() == shadow_mesh->surfaces.size();
			real_t cumulative_delta = 0.0;
			if (want_temporal) {
				if (temporal_shape_ok) {
					Vector3 L_new = build_light_dir.normalized();
					Vector3 L_old = CE->value().light_dir_objspace.normalized();
					CE->value().temporal_cumulative_delta += (float)(L_new - L_old).length();
				} else {
					// Mesh swap, first use, or a shape mismatch -- start
					// every triangle fresh next.
					CE->value().temporal_last_dot.clear();
					CE->value().temporal_snapshot.clear();
					CE->value().temporal_last_dot.resize(shadow_mesh->surfaces.size());
					CE->value().temporal_snapshot.resize(shadow_mesh->surfaces.size());
					CE->value().temporal_cumulative_delta = 0.0f;
				}
				// Bound floating-point drift in the (cumulative_delta -
				// snapshot) subtraction over a long play session -- doesn't
				// affect the bound's correctness (proven exact regardless
				// of magnitude), only numerical precision. A reset just
				// costs one full bootstrap retest, same as a fresh entry.
				const float TEMPORAL_RESET_THRESHOLD = 50.0f;
				if (CE->value().temporal_cumulative_delta > TEMPORAL_RESET_THRESHOLD) {
					CE->value().temporal_cumulative_delta = 0.0f;
					for (int s = 0; s < CE->value().temporal_last_dot.size(); s++) {
						CE->value().temporal_last_dot.write[s].clear();
						CE->value().temporal_snapshot.write[s].clear();
					}
				}
				cumulative_delta = (real_t)CE->value().temporal_cumulative_delta;
			} else if (CE->value().temporal_last_dot.size() > 0) {
				// Switched away from TEMPORAL_COHERENCE -- drop stale state
				// rather than let it linger unused.
				CE->value().temporal_last_dot.clear();
				CE->value().temporal_snapshot.clear();
			}

			// godot-ports#55: used to be `CE->value().vol_tris.resize(0);`
			// here, which for CowData means "free the buffer", not "keep
			// the allocation, reset the logical size" (see
			// _build_shadow_volume_triangles()'s own leading comment).
			// That forced every animating caster's persistent per-instance
			// vol_tris buffer to regrow FROM NULL every single frame via
			// ~14 reallocations (doubling from 0 up to ~8-16KB) instead of
			// settling into a stable buffer reused frame to frame. Now:
			// don't touch vol_tris' allocation at all here -- just reset
			// the write cursor, and let _build_shadow_volume_triangles's
			// own ensure-capacity check (grow-only, sized to that call's
			// real worst case) decide whether anything needs to grow.
			int write_idx = 0;
			// godot-ports#50 followup: billboard-disc geometry source.
			// See _build_billboard_disc_shadow_triangles()'s own comment
			// for why this is exact (not approximate) for a genuinely
			// spherical caster. shadow_billboard_disc_offset is in the
			// SAME local space _build_shadow_volume_triangles()'s meshes
			// already use -- the instance's own transform (applied later,
			// at draw time) still positions/rotates/scales everything as
			// usual, this is purely an additional local-space center shift
			// for content whose spherical part isn't centered on the
			// node's own origin.
			if (instance->shadow_geometry_source == VS::SHADOW_GEOMETRY_SOURCE_BILLBOARD_DISC) {
				_build_billboard_disc_shadow_triangles(instance->shadow_billboard_disc_radius, instance->shadow_billboard_disc_offset, build_light_dir, SHADOW_EXTRUDE_DISTANCE, 16, CE->value().vol_tris, &write_idx);
			} else {
				for (int s = 0; s < shadow_mesh->surfaces.size(); s++) {
					Vector<float> *p_ld = want_temporal ? &CE->value().temporal_last_dot.write[s] : nullptr;
					Vector<float> *p_sn = want_temporal ? &CE->value().temporal_snapshot.write[s] : nullptr;
					_build_shadow_volume_triangles(shadow_mesh->surfaces[s], build_light_dir, SHADOW_EXTRUDE_DISTANCE, instance->shadow_silhouette_algorithm, instance->shadow_ring_radial_segments, instance->shadow_ring_count, cumulative_delta, p_ld, p_sn, CE->value().vol_tris, &write_idx);
				}
			}
			CE->value().vol_tris_valid = write_idx;
			CE->value().mesh = shadow_mesh;
			CE->value().transform = instance->transform;
			CE->value().light_dir_objspace = build_light_dir;
			CE->value().algorithm = instance->shadow_silhouette_algorithm;
			CE->value().ring_radial_segments = instance->shadow_ring_radial_segments;
			CE->value().ring_count = instance->shadow_ring_count;
			CE->value().bucket_index = bucket_idx;
		}
		const Vector<Vector3> &vol_tris = CE->value().vol_tris;
		int vol_tris_valid = CE->value().vol_tris_valid;
		if (vol_tris_valid == 0) {
			continue;
		}

		glPushMatrix();
		GLfloat gl_model[16];
		_load_transform_gl(instance->transform, gl_model);
		glMultMatrixf(gl_model);
		_set_front_face_for(instance->transform.basis);

		glVertexPointer(3, GL_FLOAT, 0, glff_client_ptr(vol_tris.ptr()));

		glEnable(GL_CULL_FACE);
		glCullFace(GL_BACK);
		glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
		glff_draw_arrays(GL_TRIANGLES, 0, vol_tris_valid);

		glCullFace(GL_FRONT);
		glStencilOp(GL_KEEP, GL_KEEP, GL_DECR);
		glff_draw_arrays(GL_TRIANGLES, 0, vol_tris_valid);

		glDisable(GL_CULL_FACE);
		_restore_front_face();
		glPopMatrix();
	}

	glDisable(GL_POLYGON_OFFSET_FILL);
	} // !p_shadow_map

	// godot-ports#55/#56: relight-culling AABB test. An earlier version
	// swept each caster's AABB by the full SHADOW_EXTRUDE_DISTANCE
	// (200 -- the distance the real shadow-volume geometry uses, chosen
	// there to guarantee correctness against a receiver arbitrarily far
	// away) and measured ZERO skips: Mob and Player kept "crossing" each
	// other's shadow reach despite standing only ~3 units apart. That
	// swept-AABB math was exact, not buggy -- merging a box with itself
	// translated by a vector IS the true Minkowski sum of the box and that
	// segment. The real problem was the 200-unit magnitude itself: this
	// scene's light comes from (3,6,4) looking at the origin, so its
	// travel direction has real X/Z components, not just straight down --
	// sweeping 200 units along a diagonal shifts the box tens of units
	// sideways too, dwarfing the 3-unit gap between the characters and
	// guaranteeing overlap almost regardless of where they actually stand.
	// Fix: don't use one global sweep distance at all. For each (caster,
	// receiver) PAIR, bound the sweep to roughly how far that specific
	// receiver actually is from that specific caster (plus the receiver's
	// own size as margin) -- a receiver can't be in a caster's shadow path
	// if the shadow doesn't need to travel anywhere near that far to reach
	// it. This is computed fresh per pair below (caster AABBs cached
	// unswept here; the receiver loop builds each pair's own swept box).
	bool subtractive = p_subtractive;
	AABB caster_world_aabb[ABSOLUTE_MAX_PRIORITY_CASTERS + ABSOLUTE_MAX_DISTANCE_CASTERS];
	Vector3 light_travel_dir; // unit vector, the direction light actually travels (away from the light)
	if (subtractive && caster_count > 0) {
		light_travel_dir = -p_light_dir_world.normalized();
		for (int ci = 0; ci < caster_count; ci++) {
			RasterizerScene::InstanceBase *cinst = p_cull_result[caster_idx[ci]];
			// godot-ports#55: shadow_relight_aabb, when enabled on this
			// instance, replaces the real mesh AABB as the shape this
			// caster's shadow reach is built from -- an explicit override
			// for content where the automatic mesh bounds are a poor
			// stand-in (e.g. deliberately larger/smaller than the render
			// mesh itself).
			AABB local_aabb = cinst->shadow_relight_aabb_enabled ? cinst->shadow_relight_aabb : p_storage->mesh_get_aabb(cinst->base, RID());
			caster_world_aabb[ci] = cinst->transform.xform(local_aabb);
		}
	}

	// Additive relight: only this one light, only where the stencil buffer
	// is still exactly 0 (never net-entered a shadow volume), only onto
	// fragments that already exist at this exact depth (the opaque pass's
	// own fragments).
	//
	// godot-ports#26 flicker fix: this used to be glDepthFunc(GL_EQUAL),
	// requiring this redraw's fragment depth to bit-exactly match what the
	// base pass wrote. Confirmed via instrumentation that the CPU-side
	// state driving this pass (which light, which casters, frame timing)
	// is 100% stable frame to frame -- so the visible flicker has to be
	// happening at the GL rasterization level, and GL_EQUAL depth matching
	// across two separate draw calls is exactly the kind of thing that
	// isn't guaranteed bit-exact on real hardware, especially with
	// different GL state active in between (GL_LIGHTING/GL_TEXTURE_2D
	// toggled off for the stencil-build sub-pass, back on here) on an old,
	// quirky driver (see `ati-x1900-driver-quirks` for the sibling GPU's
	// own catalog of similar precision surprises -- RV250 is a different
	// chip, not yet cataloged, but the category of bug is the same
	// class). Fix: GL_LEQUAL (this codebase's own established pattern
	// elsewhere for "redraw this surface again without z-fighting", see
	// the two GL_LEQUAL restores after this file's other GL_EQUAL-gated
	// sub-passes) plus a small camera-ward polygon-offset bias, so the
	// redraw's depth is reliably <= the stored depth regardless of FP
	// noise -- deterministic instead of a per-pixel coin flip.
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	if (p_shadow_map) {
		glDisable(GL_STENCIL_TEST);
		_shadow_lookup_begin(p_shadow_map, subtractive);
	} else {
		if (subtractive) {
			glStencilFunc(GL_NOTEQUAL, 0, 0xFF);
		} else {
			glStencilFunc(GL_EQUAL, 0, 0xFF);
		}
		glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	}
	glDepthFunc(GL_LEQUAL);
	glDepthMask(GL_FALSE);
	glEnable(GL_POLYGON_OFFSET_FILL);
	glPolygonOffset(-1.0f, -4.0f);
	glEnable(GL_LIGHTING);

	// godot-ports#58: SUBTRACTIVE mode's shadowed-side draw does NOT try to
	// compute this light's contribution and subtract it back out (that's
	// what #57 attempted, and it's provably unsafe: specular is a sharp,
	// non-linear term, and two SEPARATE draw calls computing it can't be
	// relied on to match closely enough for a subtraction to land on
	// exactly zero -- confirmed live, a highlight that didn't cancel
	// cleanly clamped to solid black on a shadowed region). Instead,
	// shadowed fragments are OVERWRITTEN with the exact correct value
	// directly: this light disabled, real scene ambient restored (it's
	// no longer "already accounted for" here -- this draw isn't adding on
	// top of the base pass's own contribution, it's replacing it
	// outright) -- precisely the same computation ADDITIVE mode's base
	// pass already does for every fragment, just gated to the shadowed
	// side instead of drawn everywhere. No subtraction anywhere, so no
	// cancellation risk, and still exactly one extra draw -- the existing
	// correction pass just does a different thing now, not a new one.
	// Subtractive: every light affecting the instance except this one,
	// applied per instance below. Additive: this light only (the base pass
	// already drew the others).
	const int primary_slot = p_gl_light - GL_LIGHT0;
	// Additive mode draws the sun itself here, so normal-mapped surfaces
	// get it bumped (Dot3, sun only) instead of per vertex.
	RasterizerSceneGLFF *scene = p_light_setup->scene;
	Color sun_color;
	{
		const RasterizerSceneGLFF::LightInstance *li = p_light_setup->slot_light[primary_slot];
		const RasterizerStorageGLFF::Light *light = li ? p_storage->light_owner.getornull(li->light) : nullptr;
		if (light) {
			float energy = light->param[VS::LIGHT_PARAM_ENERGY] * (light->negative ? -1.0f : 1.0f);
			sun_color = Color(light->color.r * energy, light->color.g * energy, light->color.b * energy);
		}
	}
	if (subtractive) {
		p_light_setup->suppressed_slot = primary_slot;
		glDisable(GL_BLEND);
		GLfloat real_amb[4] = { p_ambient_color.r, p_ambient_color.g, p_ambient_color.b, 1.0f };
		glLightModelfv(GL_LIGHT_MODEL_AMBIENT, real_amb);
	} else {
		p_light_setup->apply_only(primary_slot);
		_fog_set_color(GLFF_FOG_COLOR_BLACK);
		glEnable(GL_BLEND);
		glBlendEquation(GL_FUNC_ADD);
		glBlendFunc(GL_ONE, GL_ONE);
		GLfloat zero_amb[4] = { 0, 0, 0, 1 };
		glLightModelfv(GL_LIGHT_MODEL_AMBIENT, zero_amb); // ambient already accounted for in the base pass
	}

	for (int i = 0; i < p_cull_count; i++) {
		RasterizerScene::InstanceBase *instance = p_cull_result[i];
		if (!instance->visible || instance->base_type != VS::INSTANCE_MESH) {
			continue;
		}
		RasterizerStorageGLFF::Mesh *mesh = p_storage->mesh_owner.getornull(instance->base);
		if (!mesh) {
			continue;
		}
		if (subtractive) {
			// godot-ports#55: per-instance override, checked before the
			// automatic test even runs -- ALWAYS/NEVER are a hard escape
			// hatch for content where the bounding-volume heuristic below
			// gets the wrong answer for this specific mesh.
			if (instance->shadow_relight_inclusion == VS::SHADOW_RELIGHT_INCLUSION_ALWAYS) {
				// falls through to the draw below
			} else if (instance->shadow_relight_inclusion == VS::SHADOW_RELIGHT_INCLUSION_NEVER) {
				continue;
			} else if (p_shadow_map) {
				// Every receiver: the shadow map decides per pixel.
			} else if (caster_count == 0) {
				continue; // no real casters this frame -- nothing anywhere needs correcting
			} else {
				// godot-ports#55: shadow_relight_aabb, when enabled, replaces
				// the real mesh AABB as the shape this instance presents in
				// its RECEIVER role too -- see the caster-side use above for
				// the same override on the other side of the pair test.
				AABB local_aabb = instance->shadow_relight_aabb_enabled ? instance->shadow_relight_aabb : p_storage->mesh_get_aabb(instance->base, RID());
				AABB world_aabb = instance->transform.xform(local_aabb);
				// Receiver's own size, used as margin below -- a receiver isn't
				// a point, its own extent counts toward "close enough".
				real_t receiver_radius = world_aabb.get_longest_axis_size() * 0.5f;
				bool touched = false;
				for (int ci = 0; ci < caster_count; ci++) {
					// godot-ports#55: an instance's own AABB is checked
					// against OTHER casters only by default -- comparing it
					// against ITSELF is a tautology (a box always contains
					// itself, and the swept version only ever grows the
					// box, so self-vs-self would intersect unconditionally
					// regardless of geometry, light direction, or sweep
					// length). Counting that as "touched" meant every
					// caster always qualified for correction no matter
					// what, defeating the entire point of this filter.
					// shadow_relight_self opts a specific instance back
					// into being checked against its own shadow reach too
					// (still just this same coarse AABB test, so it can't
					// truly detect self-shadowing -- it's a blunt "always
					// include" for this instance when enabled, not a real
					// self-shadow test).
					bool is_self = p_cull_result[caster_idx[ci]] == instance;
					if (is_self && !instance->shadow_relight_self) {
						continue;
					}
					// Bound this PAIR's sweep to how far the shadow actually
					// needs to travel to plausibly reach this receiver, not the
					// full (and here, wildly oversized) real extrude distance --
					// see this function's own leading comment on why a fixed
					// global sweep length defeated lateral separation for a
					// diagonal light in a small scene.
					Vector3 caster_center = caster_world_aabb[ci].position + caster_world_aabb[ci].size * 0.5f;
					Vector3 receiver_center = world_aabb.position + world_aabb.size * 0.5f;
					real_t pair_sweep_len = MIN((real_t)SHADOW_EXTRUDE_DISTANCE, caster_center.distance_to(receiver_center) + receiver_radius);
					Vector3 extrude_vec = light_travel_dir * pair_sweep_len;
					AABB swept = caster_world_aabb[ci];
					AABB translated = swept;
					translated.position += extrude_vec;
					swept.merge_with(translated);
					if (world_aabb.intersects(swept)) {
						touched = true;
						break;
					}
				}
				if (!touched) {
					continue;
				}
			}
		}

		// Not lit by this light at all (cull mask): nothing to correct.
		if (!(p_light_setup->dir_cull_mask[primary_slot] & instance->layer_mask)) {
			continue;
		}
		if (subtractive) {
			p_light_setup->apply(instance);
		}

		bool matrix_pushed = false;
		Transform fog_xform;
		int matrix_key = 0;
		for (int s = 0; s < mesh->surfaces.size(); s++) {
			RasterizerStorageGLFF::Surface *surface = mesh->surfaces[s];
			if (surface->vertex_count == 0 || !surface->has_normals) {
				continue;
			}

			RID mat_rid = instance->material_override.is_valid() ? instance->material_override : ((s < instance->materials.size() && instance->materials[s].is_valid()) ? instance->materials[s] : surface->material);
			RasterizerStorageGLFF::Material *mat = p_storage->material_owner.getornull(mat_rid);
			RasterizerStorageGLFF::Shader *shader = (mat && mat->shader.is_valid()) ? p_storage->shader_owner.getornull(mat->shader) : nullptr;
			bool surface_on_top = shader && shader->depth_test_disabled;
			bool surface_unshaded = (mat && mat->ff_active) ? mat->ff_unshaded : (shader && shader->unshaded);
			if (surface_on_top || surface_unshaded || _surface_is_translucent(mat, shader, surface)) {
				continue; // matches the base pass's own pass==0/!surface_unshaded gating
			}
			if (shader && !(mat && mat->ff_active) && shader->shadows_disabled) {
				continue; // fully lit in the base pass already
			}

			// godot-ports#26 bugfix: this pass used to hardcode
			// glCullFace(GL_BACK) for every surface regardless of its real
			// cull_mode, while the base pass (further down in this same
			// function) correctly honors each material's own setting. For
			// any double-sided surface (cull_mode == GLFF_CULL_DISABLED --
			// e.g. every material in this project's own mob.glb/player.glb,
			// confirmed via their glTF source: all `"doubleSided":true`),
			// this meant a real, camera/rotation-dependent subset of the
			// base pass's own visible fragments (whichever triangles are
			// currently back-facing on a double-sided mesh) got silently
			// skipped here -- present in the base pass, absent from the
			// relight pass -- so those fragments permanently lost the
			// primary light's contribution for however long that triangle
			// stayed back-facing. As an animated/rotating character (the
			// idle float/bob AnimationPlayer both Player and Mob use)
			// slowly turns, which triangles are back-facing keeps changing,
			// which reads as exactly the reported symptom: the moving
			// characters flickering in brightness while the static,
			// single-sided Ground does not.
			RasterizerStorageGLFF::GLFFCullMode effective_cull_mode = (mat && mat->ff_active) ? mat->ff_cull_mode : (shader ? shader->cull_mode : RasterizerStorageGLFF::GLFF_CULL_BACK);
			if (effective_cull_mode == RasterizerStorageGLFF::GLFF_CULL_FRONT) {
				glEnable(GL_CULL_FACE);
				glCullFace(GL_FRONT);
			} else if (effective_cull_mode == RasterizerStorageGLFF::GLFF_CULL_DISABLED) {
				glDisable(GL_CULL_FACE);
			} else {
				glEnable(GL_CULL_FACE);
				glCullFace(GL_BACK);
			}

			// Same transform as the base pass, billboards included.
			int xform_key = _transform_override_key(shader);
			if (matrix_pushed && xform_key != matrix_key) {
				glPopMatrix();
				matrix_pushed = false;
			}
			if (!matrix_pushed) {
				Transform draw_xform = _billboard_transform(instance->transform, shader, p_cam_transform, p_cam_projection);
				fog_xform = draw_xform;
				glPushMatrix();
				GLfloat gl_model[16];
				_load_transform_gl(draw_xform, gl_model);
				glMultMatrixf(gl_model);
				_set_front_face_for(draw_xform.basis);
				matrix_pushed = true;
				matrix_key = xform_key;
			}

			Color albedo = mat ? mat->albedo : Color(1, 1, 1, 1);
			GLfloat mat_diffuse[4];
			_material_diffuse_ambient(p_storage, mat, Color(albedo.r, albedo.g, albedo.b, 1.0f), mat_diffuse);
			glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, mat_diffuse);
			glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, mat_diffuse);
			// godot-ports#26 bugfix (original): GL_SPECULAR/GL_SHININESS
			// were never reset per-surface here, so this pass silently
			// inherited whatever the BASE pass's own specular
			// approximation (godot-ports#24) last left active -- a real,
			// order-dependent state leak, fixed at the time by zeroing
			// both explicitly.
			//
			// godot-ports#58: the zero VALUE from that fix is no longer
			// needed at all, in EITHER mode. Real GL_SPECULAR/GL_SHININESS
			// (mirroring godot-ports#24's own SPECULAR_PHONG
			// approximation exactly) is always safe to set here now,
			// because the LIGHT's own enabled/disabled state (toggled
			// above, per mode) is what actually gates whether it
			// contributes: ADDITIVE enables it (this draw only ever adds,
			// on the unshadowed side, so real specular is pure upside);
			// SUBTRACTIVE disables it (this draw overwrites the shadowed
			// side with "everything except this light," so a disabled
			// light naturally contributes zero specular from it, no
			// subtraction or cancellation involved). See godot-ports#57
			// for why actually SUBTRACTING a computed specular value
			// (the first attempt) was unsafe -- confirmed live to clamp
			// to solid black under real content.
			bool effective_specular_disabled = (mat && mat->ff_active) ? true : (shader && shader->specular_disabled);
			if (!effective_specular_disabled && mat) {
				GLfloat spec = mat->specular;
				GLfloat mat_specular[4] = { spec, spec, spec, 1.0f };
				glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, mat_specular);
				GLfloat shininess = CLAMP((1.0f - mat->roughness) * 128.0f, 0.0f, 128.0f);
				glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, shininess);
			} else {
				GLfloat zero_specular[4] = { 0, 0, 0, 1 };
				glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, zero_specular);
				glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);
			}
			// godot-ports#26 (original): zeroed unconditionally here to
			// avoid double-counting against the base pass's own emission
			// -- correct for ADDITIVE (this draw adds on top of a base
			// pass that already drew the surface's real emission once).
			// godot-ports#58: SUBTRACTIVE's draw OVERWRITES the shadowed
			// fragment rather than adding to it, so zeroing emission there
			// would erase it from shadowed regions instead of leaving it
			// -- emission isn't light-dependent at all, so it must
			// survive being in shadow. Real value for SUBTRACTIVE, zero
			// (unchanged) for ADDITIVE.
			if (subtractive) {
				bool effective_emission_enabled = (mat && mat->ff_active) ? false : (shader && shader->emission_enabled);
				if (effective_emission_enabled && mat) {
					GLfloat mat_emission[4] = { mat->emission.r * mat->emission_energy, mat->emission.g * mat->emission_energy, mat->emission.b * mat->emission_energy, 1.0f };
					glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, mat_emission);
				} else {
					GLfloat zero_emission[4] = { 0, 0, 0, 1 };
					glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, zero_emission);
				}
			} else {
				GLfloat zero_emission[4] = { 0, 0, 0, 1 };
				glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, zero_emission);
			}
			// Same leak, same fix, for GL_COLOR_MATERIAL: any surface
			// using FLAG_ALBEDO_FROM_VERTEX_COLOR (common on imported
			// glTF meshes like this project's own mob.glb/player.glb)
			// enables GL_COLOR_MATERIAL(GL_AMBIENT_AND_DIFFUSE) in the
			// base pass. If that's still enabled here, it makes OpenGL
			// track ambient+diffuse from the "current color" instead of
			// the explicit glMaterialfv() calls just above, silently
			// overriding them with whatever color happened to be active
			// -- worse, this backend's asset-dependent (only triggers on
			// vertex-colored meshes, absent from a plain CubeMesh repro).
			// GL_ALPHA_TEST has the identical latent-leak shape (base
			// pass enables/disables it per-surface, relight never
			// touches it) -- fixed alongside for the same reason, even
			// without a confirmed repro for it specifically.
			if (p_shadow_map && subtractive) {
				// Only where the shadow map says "in shadow" (alpha 1).
				glEnable(GL_ALPHA_TEST);
				glAlphaFunc(GL_GREATER, 0.5f);
			} else {
				glDisable(GL_ALPHA_TEST);
			}

			// Same albedo as the base pass: vertex colour and albedo
			// texture (triplanar excepted), or the added/overwritten light
			// comes out untextured.
			bool from_vertex_color = !(mat && mat->ff_active) && shader && shader->albedo_from_vertex_color && surface->has_colors;
			if (from_vertex_color) {
				glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
				glEnable(GL_COLOR_MATERIAL);
				glEnableClientState(GL_COLOR_ARRAY);
				glColorPointer(4, GL_UNSIGNED_BYTE, 0, glff_client_ptr(_surface_tinted_colors(surface, Color(albedo.r, albedo.g, albedo.b, 1.0f))));
			} else {
				glDisable(GL_COLOR_MATERIAL);
				glDisableClientState(GL_COLOR_ARRAY);
			}

			RasterizerStorageGLFF::Texture *tex = (mat && !mat->ff_active && mat->albedo_texture.is_valid()) ? p_storage->texture_owner.getornull(mat->albedo_texture) : nullptr;
			if (tex) {
				tex = tex->get_ptr();
			}
			PoolVector<Vector2>::Read ur;
			bool textured = tex && surface->has_uvs && !(shader && shader->uv1_triplanar);
			if (textured) {
				glEnable(GL_TEXTURE_2D);
				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
				glff_bind_texture(tex);
				Vector2 uv_scale, uv_offset;
				_material_uv_transform(mat, false, uv_scale, uv_offset);
				_set_tex_matrix_uv(tex, uv_scale, uv_offset);
				ur = surface->uvs.read();
				glEnableClientState(GL_TEXTURE_COORD_ARRAY);
				glTexCoordPointer(2, GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV, ur.ptr()));
			} else {
				glDisable(GL_TEXTURE_2D);
				glDisableClientState(GL_TEXTURE_COORD_ARRAY);
			}

			PoolVector<Vector3>::Read vr = surface->vertices.read();
			PoolVector<Vector3>::Read nr = surface->normals.read();
			glVertexPointer(3, GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_VERTEX), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_VERTEX, vr.ptr()));
			_fog_bind_coords(vr.ptr(), surface->vertex_count, fog_xform);
			glEnableClientState(GL_NORMAL_ARRAY);
			glNormalPointer(GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_NORMAL), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_NORMAL, nr.ptr()));

			RasterizerStorageGLFF::Texture *normal_tex = nullptr;
			Vector3 light_obj;
			if (!subtractive && scene->normal_maps_enabled && (!p_shadow_map || p_shadow_map->unit >= 5) && mat && !mat->ff_active && shader && shader->normal_map && !shader->uv1_triplanar && p_storage->surface_ensure_tangents(surface) && surface->has_uvs) {
				light_obj = _dot3_light_object_space(instance->transform, p_light_dir_world);
				if (light_obj != Vector3()) {
					normal_tex = _material_normal_texture(p_storage, mat);
				}
			}
			if (normal_tex) {
				glDisable(GL_LIGHTING);
				glDisable(GL_COLOR_MATERIAL);
				glDisableClientState(GL_COLOR_ARRAY);
				glColor4f(1, 1, 1, 1);
				Vector2 uv_scale, uv_offset;
				_material_uv_transform(mat, false, uv_scale, uv_offset);
				PoolVector<Vector2>::Read dur = surface->uvs.read();
				Color sun_albedo(sun_color.r * albedo.r, sun_color.g * albedo.g, sun_color.b * albedo.b);
				_setup_dot3_units(scene, surface, normal_tex, textured ? tex : nullptr, sun_albedo, false, uv_scale, uv_offset, light_obj, _material_normal_scale(mat), dur.ptr());
			}

			PoolVector<uint8_t>::Read ir;
			if (surface->index_count > 0) {
				ir = surface->index_array.read();
			}
			glff_draw_surface(surface, _primitive_to_gl(surface->primitive), ir.ptr());

			if (normal_tex) {
				_reset_dot3_units();
				glEnable(GL_LIGHTING);
			}
		}
		if (matrix_pushed) {
			_restore_front_face();
			glPopMatrix();
		}
	}
	_fog_unbind_coords();
	if (p_shadow_map) {
		_shadow_lookup_end(p_shadow_map);
		glDisable(GL_ALPHA_TEST);
	}
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_TEXTURE_2D);
	glDisable(GL_COLOR_MATERIAL);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	_set_tex_matrix_scale(nullptr);
	p_light_setup->suppressed_slot = -1;
	p_light_setup->disable_all();
	_fog_set_color(GLFF_FOG_COLOR_ENV);
	glDisable(GL_POLYGON_OFFSET_FILL);
	glDepthFunc(GL_LEQUAL);
	glDepthMask(GL_TRUE);
	glDisable(GL_BLEND);
	// godot-ports#58: SUBTRACTIVE's shadowed-side draw temporarily set
	// GL_LIGHT_MODEL_AMBIENT to the real scene ambient (see above) --
	// explicit reset here rather than relying on next frame's base pass
	// to overwrite it, matching this function's own established
	// no-assumed-state discipline (the same class of bug godot-ports#26
	// fixed for specular/emission leaking to whatever runs next).
	GLfloat cleanup_zero_amb[4] = { 0, 0, 0, 1 };
	glLightModelfv(GL_LIGHT_MODEL_AMBIENT, cleanup_zero_amb);
	glDisableClientState(GL_NORMAL_ARRAY);
}

// MultiMesh (MultiMeshInstance, CPUParticles): drawn from the pass loop like
// a mesh, per surface and in the pass of that surface's material (opaque,
// translucent or on top), so additive and transparent particles don't
// write depth. Material state follows the mesh path; billboard modes and
// the particle flipbook (INSTANCE_CUSTOM) are done on the CPU. As in
// Godot, the instance colour (and mesh vertex colour) only reaches the
// albedo when the material uses vertex colour as albedo.
//
// Small triangle meshes (particle quads, foliage cards) are batched: every
// instance is transformed on the CPU into one set of world-space arrays,
// drawn with one call per MM_BATCH_MAX_VERTICES. Larger meshes are drawn
// per instance with the arrays bound once per surface.
//
// Not applied to MultiMesh: FixedFunctionMaterial combiners, next_pass,
// Grow, emission textures, lightmaps and stencil shadows.
static const int MM_BATCH_MAX_MESH_VERTICES = 64;
// rendering/quality/gl_fixed_function/multimesh_batching, resolved at init.
static bool _mm_batching_enabled = true;
static const int MM_BATCH_MAX_VERTICES = 16384;
static LocalVector<Vector3> _mm_vertices;
static LocalVector<Vector3> _mm_normals;
static LocalVector<Color> _mm_colors;
static LocalVector<Vector2> _mm_uvs;
static LocalVector<GLuint> _mm_indices;

static _FORCE_INLINE_ Color _mm_instance_color(const RasterizerStorageGLFF::MultiMesh *p_mm, const float *p_data) {
	if (p_mm->color_floats == 0) {
		return Color(1, 1, 1, 1);
	}
	const float *cd = p_data + p_mm->xform_floats;
	if (p_mm->color_format == VS::MULTIMESH_COLOR_8BIT) {
		const uint8_t *c8 = (const uint8_t *)cd;
		return Color(c8[0] / 255.0f, c8[1] / 255.0f, c8[2] / 255.0f, c8[3] / 255.0f);
	}
	return Color(cd[0], cd[1], cd[2], cd[3]);
}

static _FORCE_INLINE_ Color _mm_instance_custom(const RasterizerStorageGLFF::MultiMesh *p_mm, const float *p_data) {
	if (p_mm->custom_data_floats == 0) {
		return Color(0, 0, 0, 0);
	}
	const float *cd = p_data + p_mm->xform_floats + p_mm->color_floats;
	if (p_mm->custom_data_format == VS::MULTIMESH_CUSTOM_DATA_8BIT) {
		const uint8_t *c8 = (const uint8_t *)cd;
		return Color(c8[0] / 255.0f, c8[1] / 255.0f, c8[2] / 255.0f, c8[3] / 255.0f);
	}
	return Color(cd[0], cd[1], cd[2], cd[3]);
}

static void _flush_mm_batch(GLenum p_primitive, bool p_normals, bool p_colors, bool p_uvs) {
	if (_mm_indices.size() == 0) {
		return;
	}
	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, glff_client_ptr(_mm_vertices.ptr()));
	_fog_bind_coords(_mm_vertices.ptr(), (int)_mm_vertices.size(), Transform());
	if (p_normals) {
		glEnableClientState(GL_NORMAL_ARRAY);
		glNormalPointer(GL_FLOAT, 0, glff_client_ptr(_mm_normals.ptr()));
	} else {
		glDisableClientState(GL_NORMAL_ARRAY);
	}
	if (p_colors) {
		glEnableClientState(GL_COLOR_ARRAY);
		glColorPointer(4, GL_FLOAT, 0, glff_client_ptr(_mm_colors.ptr()));
	} else {
		glDisableClientState(GL_COLOR_ARRAY);
	}
	if (p_uvs) {
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, 0, glff_client_ptr(_mm_uvs.ptr()));
	} else {
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	}
	glff_draw_elements(p_primitive, _mm_indices.size(), GL_UNSIGNED_INT, _mm_indices.ptr());
	_mm_vertices.clear();
	_mm_normals.clear();
	_mm_colors.clear();
	_mm_uvs.clear();
	_mm_indices.clear();
}

static void _render_multimesh_instance(RasterizerStorageGLFF *p_storage, _GLFFLightSetup *p_light_setup, const Transform &p_cam_transform, const CameraMatrix &p_cam_projection, RasterizerScene::InstanceBase *p_instance, int p_pass, bool p_scene_lit, bool p_has_multitexture) {
	RasterizerStorageGLFF::MultiMesh *mm = p_storage->multimesh_owner.getornull(p_instance->base);
	if (!mm || !mm->mesh.is_valid() || mm->transform_format != VS::MULTIMESH_TRANSFORM_3D) {
		return;
	}
	RasterizerStorageGLFF::Mesh *mesh = p_storage->mesh_owner.getornull(mm->mesh);
	if (!mesh) {
		return;
	}
	int visible = (mm->visible_instances >= 0) ? MIN(mm->visible_instances, mm->instance_count) : mm->instance_count;
	if (visible <= 0) {
		return;
	}
	int stride = mm->stride();
	const float *data = mm->data.ptr();

	for (int s = 0; s < mesh->surfaces.size(); s++) {
		RasterizerStorageGLFF::Surface *surface = mesh->surfaces[s];
		if (surface->vertex_count == 0) {
			continue;
		}

		RID mat_rid = p_instance->material_override.is_valid() ? p_instance->material_override : ((s < p_instance->materials.size() && p_instance->materials[s].is_valid()) ? p_instance->materials[s] : surface->material);
		RasterizerStorageGLFF::Material *mat = p_storage->material_owner.getornull(mat_rid);
		RasterizerStorageGLFF::Shader *shader = (mat && mat->shader.is_valid()) ? p_storage->shader_owner.getornull(mat->shader) : nullptr;
		bool ff = mat && mat->ff_active;
		const RasterizerStorageGLFF::Shader *sp = ff ? nullptr : shader; // SpatialMaterial flags only

		bool on_top = ff ? mat->ff_depth_test_disabled : (shader && shader->depth_test_disabled);
		bool translucent = _surface_is_translucent(mat, shader, surface);
		if ((on_top ? 2 : (translucent ? 1 : 0)) != p_pass) {
			continue;
		}

		bool unshaded = ff ? mat->ff_unshaded : (shader && shader->unshaded);
		bool lit = p_scene_lit && !unshaded;
		if (lit) {
			p_light_setup->apply(p_instance);
			glEnable(GL_LIGHTING);
		} else {
			glDisable(GL_LIGHTING);
		}

		Color albedo = mat ? mat->albedo : Color(1, 1, 1, 1);
		bool use_colors = sp && sp->albedo_from_vertex_color && (mm->color_floats > 0 || surface->has_colors);
		bool ambient_disabled = sp && sp->ambient_light_disabled;

		GLfloat diffuse[4];
		_material_diffuse_ambient(p_storage, mat, albedo, diffuse);
		GLfloat zero[4] = { 0, 0, 0, 1 };
		glColor4f(albedo.r, albedo.g, albedo.b, albedo.a);
		glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, diffuse);
		glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, ambient_disabled ? zero : diffuse);
		if (sp && !sp->specular_disabled && mat) {
			GLfloat spec[4] = { mat->specular, mat->specular, mat->specular, 1.0f };
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, spec);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, CLAMP((1.0f - mat->roughness) * 128.0f, 0.0f, 128.0f));
		} else {
			glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, zero);
			glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);
		}
		if (sp && sp->emission_enabled && mat && !(sp->emission_texture && sp->emission_op_mul)) {
			GLfloat emission[4] = { mat->emission.r * mat->emission_energy, mat->emission.g * mat->emission_energy, mat->emission.b * mat->emission_energy, 1.0f };
			glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, emission);
		} else {
			glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, zero);
		}
		if (use_colors) {
			glColorMaterial(GL_FRONT_AND_BACK, ambient_disabled ? GL_DIFFUSE : GL_AMBIENT_AND_DIFFUSE);
			glEnable(GL_COLOR_MATERIAL);
		} else {
			glDisable(GL_COLOR_MATERIAL);
		}

		if (sp && sp->use_alpha_scissor && mat) {
			glEnable(GL_ALPHA_TEST);
			glAlphaFunc(GL_GREATER, mat->alpha_scissor_threshold);
		} else {
			glDisable(GL_ALPHA_TEST);
		}

		RasterizerStorageGLFF::GLFFBlendMode blend_mode = ff ? mat->ff_blend_mode : (shader ? shader->blend_mode : RasterizerStorageGLFF::GLFF_BLEND_MIX);
		glBlendEquation(GL_FUNC_ADD);
		if (blend_mode == RasterizerStorageGLFF::GLFF_BLEND_ADD) {
			glEnable(GL_BLEND);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE);
		} else if (blend_mode == RasterizerStorageGLFF::GLFF_BLEND_MUL) {
			glEnable(GL_BLEND);
			glBlendFunc(GL_DST_COLOR, GL_ZERO);
		} else if (blend_mode == RasterizerStorageGLFF::GLFF_BLEND_SUB) {
			glEnable(GL_BLEND);
			glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE);
		} else if (translucent || (use_colors && mm->color_floats > 0 && sp->alpha_blend)) {
			glEnable(GL_BLEND);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		} else {
			glDisable(GL_BLEND);
		}
		glDepthMask(_surface_writes_depth(sp, translucent) ? GL_TRUE : GL_FALSE);
		if (on_top) {
			glDisable(GL_DEPTH_TEST);
		} else {
			glEnable(GL_DEPTH_TEST);
		}

		RasterizerStorageGLFF::GLFFCullMode cull_mode = ff ? mat->ff_cull_mode : (shader ? shader->cull_mode : RasterizerStorageGLFF::GLFF_CULL_BACK);
		if (cull_mode == RasterizerStorageGLFF::GLFF_CULL_FRONT) {
			glEnable(GL_CULL_FACE);
			glCullFace(GL_FRONT);
		} else if (cull_mode == RasterizerStorageGLFF::GLFF_CULL_DISABLED || unshaded) {
			glDisable(GL_CULL_FACE);
		} else {
			glEnable(GL_CULL_FACE);
			glCullFace(GL_BACK);
		}
		if (surface->primitive == VS::PRIMITIVE_POINTS) {
			glPointSize((mat && !ff) ? MAX(1.0f, mat->point_size) : 1.0f);
		}
		if (surface->primitive == VS::PRIMITIVE_LINES || surface->primitive == VS::PRIMITIVE_LINE_STRIP || surface->primitive == VS::PRIMITIVE_LINE_LOOP) {
			glLineWidth((mat && !ff) ? MAX(1.0f, mat->line_width) : 1.0f);
		}

		// Albedo texture, UV1 transform and the particle flipbook.
		RasterizerStorageGLFF::Texture *tex = (mat && mat->albedo_texture.is_valid()) ? p_storage->texture_owner.getornull(mat->albedo_texture) : nullptr;
		if (tex) {
			tex = tex->get_ptr();
		}
		bool textured = tex && surface->has_uvs;
		if (p_has_multitexture) {
			glActiveTexture(GL_TEXTURE0);
			glClientActiveTexture(GL_TEXTURE0);
		}
		Vector2 uv_scale, uv_offset;
		_material_uv_transform(mat, false, uv_scale, uv_offset);
		if (textured) {
			glEnable(GL_TEXTURE_2D);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			glff_bind_texture(tex);
		} else {
			glDisable(GL_TEXTURE_2D);
		}

		int anim_h = 1, anim_v = 1;
		bool anim_loop = false;
		if (sp && sp->billboard_mode == RasterizerStorageGLFF::Shader::BILLBOARD_PARTICLES) {
			const Map<StringName, Variant>::Element *E = mat->params.find("particles_anim_h_frames");
			if (E) {
				anim_h = MAX(1, (int)E->get());
			}
			E = mat->params.find("particles_anim_v_frames");
			if (E) {
				anim_v = MAX(1, (int)E->get());
			}
			E = mat->params.find("particles_anim_loop");
			if (E) {
				anim_loop = E->get();
			}
		}
		bool use_anim = textured && (anim_h > 1 || anim_v > 1) && mm->custom_data_floats > 0;
		bool transform_override = _shader_overrides_transform(sp);

		GLenum gl_primitive = _primitive_to_gl(surface->primitive);
		PoolVector<Vector3>::Read vr = surface->vertices.read();
		PoolVector<Vector3>::Read nr;
		if (surface->has_normals) {
			nr = surface->normals.read();
		}
		PoolVector<uint32_t>::Read cr;
		if (surface->has_colors) {
			cr = surface->colors.read();
		}
		PoolVector<Vector2>::Read ur;
		if (surface->has_uvs) {
			ur = surface->uvs.read();
		}
		PoolVector<uint8_t>::Read ir;
		if (surface->index_count > 0) {
			ir = surface->index_array.read();
		}
		bool index32 = surface->vertex_count >= (1 << 16);

		bool batch = _mm_batching_enabled && surface->primitive == VS::PRIMITIVE_TRIANGLES && surface->vertex_count <= MM_BATCH_MAX_MESH_VERTICES && visible > 1;

		if (batch) {
			// World-space arrays, modelview stays the view matrix.
			_set_tex_matrix_scale(textured ? tex : nullptr);
			glFrontFace(GL_CW);
			int vcount = surface->vertex_count;
			int icount = surface->index_count > 0 ? surface->index_count : vcount;
			bool want_colors = use_colors;
			bool want_normals = surface->has_normals;

			for (int p = 0; p < visible; p++) {
				const float *d = data + p * stride;
				if (d[0] == 0 && d[1] == 0 && d[2] == 0 && d[4] == 0 && d[5] == 0 && d[6] == 0 && d[8] == 0 && d[9] == 0 && d[10] == 0) {
					continue; // zeroed slot: inactive particle
				}
				if ((int)_mm_vertices.size() + vcount > MM_BATCH_MAX_VERTICES) {
					_flush_mm_batch(gl_primitive, want_normals, want_colors, textured);
				}

				Basis inst_basis;
				inst_basis.elements[0] = Vector3(d[0], d[1], d[2]);
				inst_basis.elements[1] = Vector3(d[4], d[5], d[6]);
				inst_basis.elements[2] = Vector3(d[8], d[9], d[10]);
				Transform xform = p_instance->transform * Transform(inst_basis, Vector3(d[3], d[7], d[11]));
				Color custom = _mm_instance_custom(mm, d);
				if (transform_override) {
					xform = _billboard_transform(xform, sp, p_cam_transform, p_cam_projection, custom.r);
				}
				real_t det = xform.basis.determinant();
				// Inverse-transpose for normals; a degenerate (zero-scale)
				// basis has none, and Basis::inverse() would print an error.
				Basis normal_basis = Math::is_zero_approx(det) ? xform.basis : xform.basis.inverse().transposed();
				bool mirrored = det < 0;

				Color inst_color = albedo;
				if (want_colors) {
					inst_color = albedo * _mm_instance_color(mm, d);
				}

				Vector2 cell_scale(1, 1), cell_ofs;
				if (use_anim) {
					float total = (float)(anim_h * anim_v);
					float frame = Math::floor(custom.b * total);
					frame = anim_loop ? Math::fposmod(frame, total) : CLAMP(frame, 0.0f, total - 1.0f);
					cell_scale = Vector2(1.0f / anim_h, 1.0f / anim_v);
					cell_ofs = Vector2(Math::fposmod(frame, (float)anim_h) / anim_h, Math::floor((frame + 0.5f) / anim_h) / anim_v);
				}

				uint32_t base = _mm_vertices.size();
				for (int v = 0; v < vcount; v++) {
					_mm_vertices.push_back(xform.xform(vr[v]));
					if (want_normals) {
						_mm_normals.push_back(normal_basis.xform(nr[v]));
					}
					if (want_colors) {
						_mm_colors.push_back(surface->has_colors ? glff_unpack_rgba8(cr[v]) * inst_color : inst_color);
					}
					if (textured) {
						Vector2 uv = ur[v] * uv_scale + uv_offset;
						_mm_uvs.push_back(uv * cell_scale + cell_ofs);
					}
				}
				for (int k = 0; k + 2 < icount; k += 3) {
					uint32_t a, b, c;
					if (surface->index_count > 0) {
						if (index32) {
							const uint32_t *ix = (const uint32_t *)ir.ptr();
							a = ix[k];
							b = ix[k + 1];
							c = ix[k + 2];
						} else {
							const uint16_t *ix = (const uint16_t *)ir.ptr();
							a = ix[k];
							b = ix[k + 1];
							c = ix[k + 2];
						}
					} else {
						a = k;
						b = k + 1;
						c = k + 2;
					}
					// Mirrored instances: reverse the winding instead of the
					// front face, since the whole batch shares one.
					_mm_indices.push_back(base + a);
					_mm_indices.push_back(base + (mirrored ? c : b));
					_mm_indices.push_back(base + (mirrored ? b : c));
				}
			}
			_flush_mm_batch(gl_primitive, want_normals, want_colors, textured);
		} else {
			// Per instance, arrays bound once.
			glEnableClientState(GL_VERTEX_ARRAY);
			glVertexPointer(3, GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_VERTEX), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_VERTEX, vr.ptr()));
			if (surface->has_normals) {
				glEnableClientState(GL_NORMAL_ARRAY);
				glNormalPointer(GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_NORMAL), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_NORMAL, nr.ptr()));
			} else {
				glDisableClientState(GL_NORMAL_ARRAY);
			}
			if (textured) {
				glEnableClientState(GL_TEXTURE_COORD_ARRAY);
				glTexCoordPointer(2, GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV, ur.ptr()));
				_set_tex_matrix_uv(tex, uv_scale, uv_offset);
			} else {
				glDisableClientState(GL_TEXTURE_COORD_ARRAY);
			}
			glDisableClientState(GL_COLOR_ARRAY);

			for (int p = 0; p < visible; p++) {
				const float *d = data + p * stride;
				if (d[0] == 0 && d[1] == 0 && d[2] == 0 && d[4] == 0 && d[5] == 0 && d[6] == 0 && d[8] == 0 && d[9] == 0 && d[10] == 0) {
					continue; // zeroed slot: inactive particle
				}

				Basis inst_basis;
				inst_basis.elements[0] = Vector3(d[0], d[1], d[2]);
				inst_basis.elements[1] = Vector3(d[4], d[5], d[6]);
				inst_basis.elements[2] = Vector3(d[8], d[9], d[10]);
				Transform xform = p_instance->transform * Transform(inst_basis, Vector3(d[3], d[7], d[11]));
				Color custom = _mm_instance_custom(mm, d);
				if (transform_override) {
					xform = _billboard_transform(xform, sp, p_cam_transform, p_cam_projection, custom.r);
				}

				if (use_colors) {
					Color c = albedo * _mm_instance_color(mm, d);
					if (surface->has_colors) {
						glEnableClientState(GL_COLOR_ARRAY);
						glColorPointer(4, GL_UNSIGNED_BYTE, 0, glff_client_ptr(_surface_tinted_colors(surface, c)));
					} else {
						glColor4f(c.r, c.g, c.b, c.a);
					}
				}

				if (use_anim) {
					float total = (float)(anim_h * anim_v);
					float frame = Math::floor(custom.b * total);
					frame = anim_loop ? Math::fposmod(frame, total) : CLAMP(frame, 0.0f, total - 1.0f);
					_set_tex_matrix_scale(tex);
					glMatrixMode(GL_TEXTURE);
					glTranslatef(Math::fposmod(frame, (float)anim_h) / anim_h, Math::floor((frame + 0.5f) / anim_h) / anim_v, 0.0f);
					glScalef(1.0f / anim_h, 1.0f / anim_v, 1.0f);
					glTranslatef(uv_offset.x, uv_offset.y, 0.0f);
					glScalef(uv_scale.x, uv_scale.y, 1.0f);
					glMatrixMode(GL_MODELVIEW);
				}

				glPushMatrix();
				GLfloat gl_model[16];
				_load_transform_gl(xform, gl_model);
				glMultMatrixf(gl_model);
				_set_front_face_for(xform.basis);
				_fog_bind_coords(vr.ptr(), surface->vertex_count, xform);
				// The array pointers keep the buffer they were set with, so
				// they stay valid after the draw helper unbinds it.
				glff_draw_surface(surface, gl_primitive, ir.ptr());
				glPopMatrix();
			}
			_restore_front_face();
		}

		glDisableClientState(GL_COLOR_ARRAY);
		glDisable(GL_COLOR_MATERIAL);
	}

	glDisable(GL_BLEND);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_TEXTURE_2D);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glEnable(GL_DEPTH_TEST);
	glDepthMask(GL_TRUE);
	_set_tex_matrix_scale(nullptr);
}


// ImmediateGeometry: each chunk drawn with client arrays, in the same pass
// (opaque / translucent / on top) its material would put a mesh surface
// in. Plain SpatialMaterial state only, like MultiMesh; FixedFunctionMaterial
// combiners are not applied. Vertex colours follow the material's
// albedo-from-vertex-colour flag, as in Godot.
static void _render_immediate_instance(RasterizerStorageGLFF *p_storage, _GLFFLightSetup *p_light_setup, const Transform &p_cam_transform, const CameraMatrix &p_cam_projection, RasterizerScene::InstanceBase *p_instance, int p_pass, bool p_scene_lit) {
	RasterizerStorageGLFF::Immediate *im = p_storage->immediate_owner.getornull(p_instance->base);
	if (!im || im->chunks.empty() || im->building) {
		return;
	}

	RID mat_rid = p_instance->material_override.is_valid() ? p_instance->material_override : im->material;
	RasterizerStorageGLFF::Material *mat = p_storage->material_owner.getornull(mat_rid);
	RasterizerStorageGLFF::Shader *shader = (mat && mat->shader.is_valid()) ? p_storage->shader_owner.getornull(mat->shader) : nullptr;
	bool ff = mat && mat->ff_active;

	Color albedo = mat ? mat->albedo : Color(1, 1, 1, 1);
	bool use_colors = !ff && shader && (shader->albedo_from_vertex_color || shader->alpha_from_vertex_color);
	bool any_colors = false;
	for (const List<RasterizerStorageGLFF::Immediate::Chunk>::Element *E = im->chunks.front(); E; E = E->next()) {
		any_colors = any_colors || E->get().colors.size() > 0;
	}

	RasterizerStorageGLFF::GLFFBlendMode blend_mode = ff ? mat->ff_blend_mode : (shader ? shader->blend_mode : RasterizerStorageGLFF::GLFF_BLEND_MIX);
	bool on_top = ff ? mat->ff_depth_test_disabled : (shader && shader->depth_test_disabled);
	bool alpha_blend = albedo.a < 0.999f || (!ff && shader && shader->alpha_blend) || (use_colors && shader->alpha_from_vertex_color && any_colors);
	bool translucent = blend_mode != RasterizerStorageGLFF::GLFF_BLEND_MIX || alpha_blend;
	if ((on_top ? 2 : (translucent ? 1 : 0)) != p_pass) {
		return;
	}

	bool unshaded = ff ? mat->ff_unshaded : (shader && shader->unshaded);
	bool lit = p_scene_lit && !unshaded;
	if (lit) {
		p_light_setup->apply(p_instance);
		glEnable(GL_LIGHTING);
	} else {
		glDisable(GL_LIGHTING);
	}

	GLfloat diffuse[4];
	_material_diffuse_ambient(p_storage, mat, albedo, diffuse);
	GLfloat zero[4] = { 0, 0, 0, 1 };
	glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, diffuse);
	glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, (shader && shader->ambient_light_disabled) ? zero : diffuse);
	glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, zero);
	glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);
	if (!ff && shader && shader->emission_enabled && mat) {
		GLfloat emission[4] = { mat->emission.r * mat->emission_energy, mat->emission.g * mat->emission_energy, mat->emission.b * mat->emission_energy, 1.0f };
		glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, emission);
	} else {
		glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, zero);
	}
	glColor4f(albedo.r, albedo.g, albedo.b, albedo.a);

	if (!ff && shader && shader->use_alpha_scissor && mat) {
		glEnable(GL_ALPHA_TEST);
		glAlphaFunc(GL_GREATER, mat->alpha_scissor_threshold);
	} else {
		glDisable(GL_ALPHA_TEST);
	}

	glBlendEquation(GL_FUNC_ADD);
	if (blend_mode == RasterizerStorageGLFF::GLFF_BLEND_ADD) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE);
	} else if (blend_mode == RasterizerStorageGLFF::GLFF_BLEND_MUL) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_DST_COLOR, GL_ZERO);
	} else if (blend_mode == RasterizerStorageGLFF::GLFF_BLEND_SUB) {
		glEnable(GL_BLEND);
		glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE);
	} else if (alpha_blend) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	} else {
		glDisable(GL_BLEND);
	}
	glDepthMask(_surface_writes_depth(ff ? nullptr : shader, translucent) ? GL_TRUE : GL_FALSE);
	glLineWidth((mat && !ff) ? MAX(1.0f, mat->line_width) : 1.0f);
	if (on_top) {
		glDisable(GL_DEPTH_TEST);
	} else {
		glEnable(GL_DEPTH_TEST);
	}

	RasterizerStorageGLFF::GLFFCullMode cull_mode = ff ? mat->ff_cull_mode : (shader ? shader->cull_mode : RasterizerStorageGLFF::GLFF_CULL_BACK);
	if (cull_mode == RasterizerStorageGLFF::GLFF_CULL_FRONT) {
		glEnable(GL_CULL_FACE);
		glCullFace(GL_FRONT);
	} else if (cull_mode == RasterizerStorageGLFF::GLFF_CULL_DISABLED || unshaded) {
		glDisable(GL_CULL_FACE);
	} else {
		glEnable(GL_CULL_FACE);
		glCullFace(GL_BACK);
	}

	float point_size = (mat && !ff) ? MAX(1.0f, mat->point_size) : 1.0f;
	glPointSize(point_size);

	Transform draw_xform = _billboard_transform(p_instance->transform, shader, p_cam_transform, p_cam_projection);
	glPushMatrix();
	GLfloat gl_model[16];
	_load_transform_gl(draw_xform, gl_model);
	glMultMatrixf(gl_model);
	_set_front_face_for(draw_xform.basis);

	static Vector<Color> tinted;
	RasterizerStorageGLFF::Texture *mat_tex = (mat && !ff && mat->albedo_texture.is_valid()) ? p_storage->texture_owner.getornull(mat->albedo_texture) : nullptr;

	glEnableClientState(GL_VERTEX_ARRAY);
	for (const List<RasterizerStorageGLFF::Immediate::Chunk>::Element *E = im->chunks.front(); E; E = E->next()) {
		const RasterizerStorageGLFF::Immediate::Chunk &c = E->get();
		int count = c.vertices.size();
		if (count == 0) {
			continue;
		}
		glVertexPointer(3, GL_FLOAT, 0, glff_client_ptr(c.vertices.ptr()));
		_fog_bind_coords(c.vertices.ptr(), count, draw_xform);

		if (c.normals.size() == count) {
			glEnableClientState(GL_NORMAL_ARRAY);
			glNormalPointer(GL_FLOAT, 0, glff_client_ptr(c.normals.ptr()));
		} else {
			glDisableClientState(GL_NORMAL_ARRAY);
			glNormal3f(0, 0, 1);
		}

		if (use_colors && c.colors.size() == count) {
			tinted.resize(count);
			Color *w = tinted.ptrw();
			for (int i = 0; i < count; i++) {
				w[i] = c.colors[i] * albedo;
			}
			glColorMaterial(GL_FRONT_AND_BACK, (shader && shader->ambient_light_disabled) ? GL_DIFFUSE : GL_AMBIENT_AND_DIFFUSE);
			glEnable(GL_COLOR_MATERIAL);
			glEnableClientState(GL_COLOR_ARRAY);
			glColorPointer(4, GL_FLOAT, 0, glff_client_ptr(tinted.ptr()));
		} else {
			glDisable(GL_COLOR_MATERIAL);
			glDisableClientState(GL_COLOR_ARRAY);
			glColor4f(albedo.r, albedo.g, albedo.b, albedo.a);
		}

		RasterizerStorageGLFF::Texture *tex = c.texture.is_valid() ? p_storage->texture_owner.getornull(c.texture) : mat_tex;
		if (tex) {
			tex = tex->get_ptr();
		}
		if (tex && c.uvs.size() == count) {
			glEnable(GL_TEXTURE_2D);
			glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			glff_bind_texture(tex);
			Vector2 uv_scale, uv_offset;
			_material_uv_transform(c.texture.is_valid() ? nullptr : mat, false, uv_scale, uv_offset);
			_set_tex_matrix_uv(tex, uv_scale, uv_offset);
			glEnableClientState(GL_TEXTURE_COORD_ARRAY);
			glTexCoordPointer(2, GL_FLOAT, 0, glff_client_ptr(c.uvs.ptr()));
		} else {
			glDisable(GL_TEXTURE_2D);
			glDisableClientState(GL_TEXTURE_COORD_ARRAY);
			_set_tex_matrix_scale(nullptr);
		}

		glff_draw_arrays(_primitive_to_gl(c.primitive), 0, count);
	}

	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_NORMAL_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisable(GL_COLOR_MATERIAL);
	glDisable(GL_TEXTURE_2D);
	_set_tex_matrix_scale(nullptr);
	glDepthMask(GL_TRUE);
	glEnable(GL_DEPTH_TEST);
	_restore_front_face();
	glPopMatrix();
}

// Average colour of a sky panorama, weighted by solid angle (cos of the
// latitude), from a 64x32 sample grid of the kept image. Computed once per
// panorama.
static Color _sky_average(RasterizerStorageGLFF *p_storage, RasterizerStorageGLFF::Sky *p_sky) {
	if (p_sky->average_of == p_sky->panorama) {
		return p_sky->average;
	}
	p_sky->average_of = p_sky->panorama;
	p_sky->average = Color(0, 0, 0);
	RasterizerStorageGLFF::Texture *tex = p_storage->texture_owner.getornull(p_sky->panorama);
	if (tex) {
		tex = tex->get_ptr();
	}
	// As stored: an export-cut panorama scaled back up to its logical size
	// was an 8 MB image per copy (2048x1024 RGBA) for a few averages.
	Ref<Image> img = tex ? p_storage->texture_cpu_image(tex, false) : Ref<Image>();
	if (img.is_null() || img->empty()) {
		return p_sky->average;
	}
	if (img->is_compressed()) {
		img = img->duplicate();
		img->decompress();
		if (img->is_compressed()) {
			return p_sky->average;
		}
	}
	int w = img->get_width();
	int h = img->get_height();
	const int SX = 64, SY = 32;
	float r = 0, g = 0, b = 0, total = 0;
	img->lock();
	for (int y = 0; y < SY; y++) {
		float lat = Math_PI * ((y + 0.5f) / SY - 0.5f);
		float weight = Math::cos(lat);
		int py = MIN(h - 1, (int)((y + 0.5f) * h / SY));
		for (int x = 0; x < SX; x++) {
			int px = MIN(w - 1, (int)((x + 0.5f) * w / SX));
			Color c = img->get_pixel(px, py);
			r += c.r * weight;
			g += c.g * weight;
			b += c.b * weight;
			total += weight;
		}
	}
	img->unlock();
	if (total > 0.0f) {
		p_sky->average = Color(r / total, g / total, b / total);
	}
	return p_sky->average;
}

// Environment Adjustments brightness and contrast, after glow as in
// GLES2's tonemap pass (color *= brightness; color = mix(0.5, color,
// contrast)), as blended full-screen quads over the viewport. Both are
// per-channel multiply/add, so fixed-function blending can do them;
// the order of the steps keeps the framebuffer's 0..1 clamping equal to
// the formula's.
static void _fullscreen_quad() {
	static const GLfloat quad[8] = { -1, -1, 1, -1, 1, 1, -1, 1 };
	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, glff_client_ptr(quad));
	glff_draw_arrays(GL_TRIANGLE_FAN, 0, 4);
}

// dst *= p_factor (any factor >= 0).
static void _fullscreen_multiply(float p_factor) {
	glBlendEquation(GL_FUNC_ADD);
	if (p_factor <= 1.0f) {
		glBlendFunc(GL_DST_COLOR, GL_ZERO);
		glColor4f(p_factor, p_factor, p_factor, 1.0f);
		_fullscreen_quad();
		return;
	}
	// dst * (1 + f) per pass, f <= 1.
	glBlendFunc(GL_DST_COLOR, GL_ONE);
	float remaining = p_factor;
	while (remaining > 1.0001f) {
		float step = MIN(remaining, 2.0f);
		glColor4f(step - 1.0f, step - 1.0f, step - 1.0f, 1.0f);
		_fullscreen_quad();
		remaining /= step;
	}
}

// dst += p_value (negative subtracts).
static void _fullscreen_add(float p_value) {
	if (Math::abs(p_value) < 0.0001f) {
		return;
	}
	glBlendEquation(p_value > 0.0f ? GL_FUNC_ADD : GL_FUNC_REVERSE_SUBTRACT);
	glBlendFunc(GL_ONE, GL_ONE);
	float v = Math::abs(p_value);
	glColor4f(v, v, v, 1.0f);
	_fullscreen_quad();
	glBlendEquation(GL_FUNC_ADD);
}

void RasterizerSceneGLFF::_draw_adjustments(float p_brightness, float p_contrast, bool p_keep_alpha) {
	if (Math::is_equal_approx(p_brightness, 1.0f) && Math::is_equal_approx(p_contrast, 1.0f)) {
		return;
	}
	glMatrixMode(GL_PROJECTION);
	glPushMatrix();
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glPushMatrix();
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDepthMask(GL_FALSE);
	glDisable(GL_LIGHTING);
	glDisable(GL_TEXTURE_2D);
	glDisable(GL_CULL_FACE);
	glDisable(GL_ALPHA_TEST);
	glDisableClientState(GL_NORMAL_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, p_keep_alpha ? GL_FALSE : GL_TRUE);
	glEnable(GL_BLEND);

	_fullscreen_multiply(MAX(p_brightness, 0.0f));
	float c = MAX(p_contrast, 0.0f);
	if (c > 1.0f) {
		_fullscreen_add(-0.5f * (c - 1.0f) / c); // then *c: c*x - 0.5*(c-1)
		_fullscreen_multiply(c);
	} else if (c < 1.0f) {
		_fullscreen_multiply(c);
		_fullscreen_add(0.5f * (1.0f - c));
	}

	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glDisable(GL_BLEND);
	glEnable(GL_DEPTH_TEST);
	glDepthMask(GL_TRUE);
	glMatrixMode(GL_PROJECTION);
	glPopMatrix();
	glMatrixMode(GL_MODELVIEW);
	glPopMatrix();
}

// Direction for texel (p_sc, p_tc) in -1..1 on cube face p_face, as GL
// looks cube maps up (the inverse of its face selection).
static Vector3 _cube_face_direction(int p_face, float p_sc, float p_tc) {
	switch (p_face) {
		case 0:
			return Vector3(1, -p_tc, -p_sc); // +X
		case 1:
			return Vector3(-1, -p_tc, p_sc); // -X
		case 2:
			return Vector3(p_sc, 1, p_tc); // +Y
		case 3:
			return Vector3(p_sc, -1, -p_tc); // -Y
		case 4:
			return Vector3(p_sc, -p_tc, 1); // +Z
		default:
			return Vector3(-p_sc, -p_tc, -1); // -Z
	}
}

// Sky reflections: the panorama resampled into a 128x128-per-face cube map
// with mip levels (rougher surfaces read blurrier levels through LOD bias),
// once per panorama, with the skybox's own mapping (u = atan2(z, x) / 2pi,
// v = acos(y) / pi). Returns 0 without a usable panorama.
static GLuint _sky_reflection_cube(RasterizerStorageGLFF *p_storage, RasterizerStorageGLFF::Sky *p_sky) {
	if (p_sky->reflection_cube_of == p_sky->panorama) {
		return p_sky->reflection_cube;
	}
	p_sky->reflection_cube_of = p_sky->panorama;
	RasterizerStorageGLFF::Texture *tex = p_storage->texture_owner.getornull(p_sky->panorama);
	if (tex) {
		tex = tex->get_ptr();
	}
	Ref<Image> pano_src = tex ? p_storage->texture_cpu_image(tex, false) : Ref<Image>(); // as stored, see _sky_average()
	if (pano_src.is_null() || pano_src->empty()) {
		return p_sky->reflection_cube;
	}
	Ref<Image> pano = pano_src->duplicate();
	if (pano->is_compressed()) {
		pano->decompress();
		if (pano->is_compressed()) {
			return p_sky->reflection_cube;
		}
	}
	pano->clear_mipmaps();
	int pw = pano->get_width();
	int ph = pano->get_height();

	const int size = 128;
	if (!p_sky->reflection_cube) {
		glGenTextures(1, &p_sky->reflection_cube);
	}
	glBindTexture(GL_TEXTURE_CUBE_MAP, p_sky->reflection_cube);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	int levels = 0;
	uint64_t mem = 0;
	pano->lock();
	for (int f = 0; f < 6; f++) {
		PoolVector<uint8_t> data;
		data.resize(size * size * 3);
		{
			PoolVector<uint8_t>::Write w = data.write();
			for (int y = 0; y < size; y++) {
				for (int x = 0; x < size; x++) {
					// 2x2 samples per texel.
					Color sum(0, 0, 0);
					for (int sy = 0; sy < 2; sy++) {
						for (int sx = 0; sx < 2; sx++) {
							float sc = (x + 0.25f + 0.5f * sx) / size * 2.0f - 1.0f;
							float tc = (y + 0.25f + 0.5f * sy) / size * 2.0f - 1.0f;
							Vector3 d = _cube_face_direction(f, sc, tc).normalized();
							float u = Math::fposmod((float)(Math::atan2(d.z, d.x) / Math_TAU), 1.0f);
							float v = Math::acos(CLAMP(d.y, -1.0f, 1.0f)) / Math_PI;
							sum += pano->get_pixel(MIN(pw - 1, (int)(u * pw)), MIN(ph - 1, (int)(v * ph)));
						}
					}
					uint8_t *t = w.ptr() + (y * size + x) * 3;
					t[0] = (uint8_t)CLAMP(sum.r * 0.25f * 255.0f + 0.5f, 0.0f, 255.0f);
					t[1] = (uint8_t)CLAMP(sum.g * 0.25f * 255.0f + 0.5f, 0.0f, 255.0f);
					t[2] = (uint8_t)CLAMP(sum.b * 0.25f * 255.0f + 0.5f, 0.0f, 255.0f);
				}
			}
		}
		Ref<Image> face;
		face.instance();
		face->create(size, size, false, Image::FORMAT_RGB8, data);
		face->generate_mipmaps();
		levels = face->get_mipmap_count() + 1;
		PoolVector<uint8_t> fdata = face->get_data();
		PoolVector<uint8_t>::Read r = fdata.read();
		for (int i = 0; i < levels; i++) {
			int ofs, fsize, w, h;
			face->get_mipmap_offset_size_and_dimensions(i, ofs, fsize, w, h);
			glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, i, GL_RGB, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, r.ptr() + ofs);
		}
		mem += fdata.size();
	}
	pano->unlock();
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, levels - 1);
	p_sky->reflection_cube_levels = levels;
	RasterizerStorageGLFF::track_texture_mem(p_sky->reflection_cube_mem, mem);
	return p_sky->reflection_cube;
}

// Sky reflections without cube maps (Rage 128 class): a sphere map, the
// eye-space reflection lookup GL_SPHERE_MAP texgen gives, built on the CPU
// from a small copy of the panorama for the camera's current orientation.
// Rebuilt when the camera turns (64x64, one panorama sample per texel).
static GLuint _sky_reflection_sphere(RasterizerStorageGLFF *p_storage, RasterizerStorageGLFF::Sky *p_sky, const Basis &p_cam_basis) {
	if (p_sky->reflection_sphere_of != p_sky->panorama) {
		p_sky->reflection_sphere_of = p_sky->panorama;
		p_sky->reflection_sphere_source.unref();
		p_sky->reflection_sphere_valid = false;
		RasterizerStorageGLFF::Texture *tex = p_storage->texture_owner.getornull(p_sky->panorama);
		if (tex) {
			tex = tex->get_ptr();
		}
		// As stored (see _sky_average()): it's shrunk to 256x128 below anyway.
		Ref<Image> pano_src = tex ? p_storage->texture_cpu_image(tex, false) : Ref<Image>();
		if (pano_src.is_valid() && !pano_src->empty()) {
			Ref<Image> src = pano_src->duplicate();
			if (src->is_compressed()) {
				src->decompress();
			}
			if (!src->is_compressed()) {
				src->clear_mipmaps();
				src->convert(Image::FORMAT_RGB8);
				if (src->get_width() > 256 || src->get_height() > 128) {
					src->resize(MIN(src->get_width(), 256), MIN(src->get_height(), 128), Image::INTERPOLATE_BILINEAR);
				}
				p_sky->reflection_sphere_source = src;
			}
		}
	}
	if (p_sky->reflection_sphere_source.is_null()) {
		return 0;
	}
	if (p_sky->reflection_sphere_valid) {
		const Basis &b = p_sky->reflection_sphere_basis;
		bool same = true;
		for (int i = 0; i < 3 && same; i++) {
			same = b.get_axis(i).dot(p_cam_basis.get_axis(i)) > 0.9995f;
		}
		if (same) {
			return p_sky->reflection_sphere;
		}
	}
	p_sky->reflection_sphere_valid = true;
	p_sky->reflection_sphere_basis = p_cam_basis;

	const Ref<Image> &pano = p_sky->reflection_sphere_source;
	int pw = pano->get_width();
	int ph = pano->get_height();
	PoolVector<uint8_t> pdata = pano->get_data();
	PoolVector<uint8_t>::Read pr = pdata.read();

	const int size = 64;
	PoolVector<uint8_t> data;
	data.resize(size * size * 3);
	{
		PoolVector<uint8_t>::Write w = data.write();
		for (int y = 0; y < size; y++) {
			for (int x = 0; x < size; x++) {
				// Sphere normal at this texel; outside the circle, its edge.
				float nx = (x + 0.5f) / size * 2.0f - 1.0f;
				float ny = (y + 0.5f) / size * 2.0f - 1.0f;
				float r2 = nx * nx + ny * ny;
				if (r2 > 1.0f) {
					float l = Math::sqrt(r2);
					nx /= l;
					ny /= l;
					r2 = 1.0f;
				}
				float nz = Math::sqrt(MAX(0.0f, 1.0f - r2));
				// Eye ray (0, 0, -1) reflected about the normal, to world.
				Vector3 d = p_cam_basis.xform(Vector3(2.0f * nz * nx, 2.0f * nz * ny, 2.0f * nz * nz - 1.0f));
				d.normalize();
				float u = Math::fposmod((float)(Math::atan2(d.z, d.x) / Math_TAU), 1.0f);
				float v = Math::acos(CLAMP(d.y, -1.0f, 1.0f)) / Math_PI;
				const uint8_t *src = pr.ptr() + (MIN(ph - 1, (int)(v * ph)) * pw + MIN(pw - 1, (int)(u * pw))) * 3;
				uint8_t *t = w.ptr() + (y * size + x) * 3;
				t[0] = src[0];
				t[1] = src[1];
				t[2] = src[2];
			}
		}
	}
	Ref<Image> img;
	img.instance();
	img->create(size, size, false, Image::FORMAT_RGB8, data);
	img->generate_mipmaps();
	int levels = img->get_mipmap_count() + 1;

	if (!p_sky->reflection_sphere) {
		glGenTextures(1, &p_sky->reflection_sphere);
	}
	glBindTexture(GL_TEXTURE_2D, p_sky->reflection_sphere);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	PoolVector<uint8_t> idata = img->get_data();
	PoolVector<uint8_t>::Read r = idata.read();
	for (int i = 0; i < levels; i++) {
		int ofs, isize, w, h;
		img->get_mipmap_offset_size_and_dimensions(i, ofs, isize, w, h);
		glTexImage2D(GL_TEXTURE_2D, i, GL_RGB, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, r.ptr() + ofs);
	}
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, 0);
	p_sky->reflection_sphere_levels = levels;
	RasterizerStorageGLFF::track_texture_mem(p_sky->reflection_sphere_mem, idata.size());
	return p_sky->reflection_sphere;
}

// Reflection of a cube map (sky or reflection probe) as an additive pass
// over the surface just drawn: GL_REFLECTION_MAP texgen gives eye-space
// reflection vectors, the texture matrix turns them into world space,
// roughness picks blurrier mip levels through LOD bias, and the colour is
// the environment BRDF weight (_env_specular_weight()).
// p_sphere: p_cube is a 2D sphere map (_sky_reflection_sphere()) for the
// current camera; GL_SPHERE_MAP texgen, no texture matrix.
static void _draw_cube_reflection(RasterizerStorageGLFF::Surface *p_surface, GLenum p_primitive, GLuint p_cube, int p_levels, const Basis &p_view_to_world, const Color &p_weight, float p_alpha, float p_roughness, bool p_sphere = false) {
	glDisable(GL_LIGHTING);
	glDisable(GL_COLOR_MATERIAL);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glColor4f(MIN(p_weight.r, 1.0f), MIN(p_weight.g, 1.0f), MIN(p_weight.b, 1.0f), p_alpha);
	glDisable(GL_ALPHA_TEST);
	if (p_sphere) {
		glEnable(GL_TEXTURE_2D);
		glBindTexture(GL_TEXTURE_2D, p_cube);
	} else {
		glDisable(GL_TEXTURE_2D);
		glEnable(GL_TEXTURE_CUBE_MAP);
		glBindTexture(GL_TEXTURE_CUBE_MAP, p_cube);
	}
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glTexEnvf(GL_TEXTURE_FILTER_CONTROL, GL_TEXTURE_LOD_BIAS, p_roughness * (p_levels - 1));
	if (p_sphere) {
		glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
		glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
		glEnable(GL_TEXTURE_GEN_S);
		glEnable(GL_TEXTURE_GEN_T);
		_set_tex_matrix_scale(nullptr);
	} else {
		glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
		glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
		glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
		glEnable(GL_TEXTURE_GEN_S);
		glEnable(GL_TEXTURE_GEN_T);
		glEnable(GL_TEXTURE_GEN_R);
		GLfloat m[16];
		_load_transform_gl(Transform(p_view_to_world, Vector3()), m);
		glMatrixMode(GL_TEXTURE);
		glLoadMatrixf(m);
		glMatrixMode(GL_MODELVIEW);
	}

	glEnable(GL_BLEND);
	glBlendEquation(GL_FUNC_ADD);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE);
	glDepthMask(GL_FALSE);
	glDepthFunc(GL_LEQUAL);
	_fog_set_color(GLFF_FOG_COLOR_BLACK);

	PoolVector<uint8_t>::Read ir;
	if (p_surface->index_count > 0) {
		ir = p_surface->index_array.read();
	}
	glff_draw_surface(p_surface, p_primitive, ir.ptr());

	_fog_set_color(GLFF_FOG_COLOR_ENV);
	glDisable(GL_TEXTURE_GEN_S);
	glDisable(GL_TEXTURE_GEN_T);
	glTexEnvf(GL_TEXTURE_FILTER_CONTROL, GL_TEXTURE_LOD_BIAS, 0.0f);
	if (p_sphere) {
		glDisable(GL_TEXTURE_2D);
	} else {
		glDisable(GL_TEXTURE_GEN_R);
		glDisable(GL_TEXTURE_CUBE_MAP);
	}
	_set_tex_matrix_scale(nullptr);
}

// Shadow maps (primary directional light): where ARB_depth_texture,
// ARB_shadow and framebuffer objects exist, the stencil volumes are
// replaced by a depth texture rendered from the light. The orthographic
// light camera is fitted around a sphere enclosing the view frustum up to
// the light's Max Distance (stable while the camera turns), snapped to
// whole texels in light space (no shimmering while it moves), and
// extended towards the light to every caster. The relight pass then
// compares against it through ARB_shadow on its own texture unit.
#define GLFF_DEPTH_COMPONENT24_SM 0x81A6

bool RasterizerSceneGLFF::_shadow_map_prepare() {
	if (shadow_map_fbo) {
		return shadow_map_fbo_ok;
	}
	glGenTextures(1, &shadow_map_tex);
	glBindTexture(GL_TEXTURE_2D, shadow_map_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	// Outside the map: lit (border depth 1.0; GL 1.3 border clamp).
	const GLfloat border[4] = { 1, 1, 1, 1 };
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812D); // GL_CLAMP_TO_BORDER
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812D);
	glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
	glTexParameteri(GL_TEXTURE_2D, GLFF_TEXTURE_COMPARE_MODE, GLFF_COMPARE_R_TO_TEXTURE);
	glTexParameteri(GL_TEXTURE_2D, GLFF_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
	glTexImage2D(GL_TEXTURE_2D, 0, GLFF_DEPTH_COMPONENT24_SM, shadow_map_size, shadow_map_size, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
	glBindTexture(GL_TEXTURE_2D, 0);
	RasterizerStorageGLFF::track_texture_mem(shadow_map_mem, (uint64_t)shadow_map_size * shadow_map_size * 4);

	GLuint prev = RasterizerStorageGLFF::bound_framebuffer;
	glGenFramebuffersEXT(1, &shadow_map_fbo);
	RasterizerStorageGLFF::bind_framebuffer(shadow_map_fbo);
	glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_DEPTH_ATTACHMENT_EXT, GL_TEXTURE_2D, shadow_map_tex, 0);
	glDrawBuffer(GL_NONE);
	glReadBuffer(GL_NONE);
	GLenum status = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
	if (status != GL_FRAMEBUFFER_COMPLETE_EXT) {
		// Some drivers want a colour attachment even if it's never drawn.
		glGenRenderbuffersEXT(1, &shadow_map_dummy_rb);
		glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, shadow_map_dummy_rb);
		glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA, shadow_map_size, shadow_map_size);
		glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, 0);
		glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_RENDERBUFFER_EXT, shadow_map_dummy_rb);
		glDrawBuffer(GL_COLOR_ATTACHMENT0_EXT);
		glReadBuffer(GL_COLOR_ATTACHMENT0_EXT);
		status = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
	}
	shadow_map_fbo_ok = status == GL_FRAMEBUFFER_COMPLETE_EXT;
	RasterizerStorageGLFF::bind_framebuffer(prev);
	print_verbose(vformat("GLFF: %dx%d shadow map %s.", shadow_map_size, shadow_map_size, shadow_map_fbo_ok ? "ready" : "framebuffer incomplete, using stencil shadows"));
	return shadow_map_fbo_ok;
}

void RasterizerSceneGLFF::render_shadow(RID p_light, RID p_shadow_atlas, int p_pass, InstanceBase **p_cull_result, int p_cull_count) {
	LightInstance *li = light_instance_owner.getornull(p_light);
	if (!li || !shadow_maps_enabled) {
		return;
	}
	if (li->shadow_casters_tag != render_scene_tag) {
		li->shadow_casters_tag = render_scene_tag;
		li->shadow_casters.clear();
	}
	// Splits overlap; keep each instance once.
	for (int i = 0; i < p_cull_count; i++) {
		InstanceBase *inst = p_cull_result[i];
		if (inst->base_type != VS::INSTANCE_MESH || li->shadow_casters.find(inst) >= 0) {
			continue;
		}
		li->shadow_casters.push_back(inst);
	}
}

bool RasterizerSceneGLFF::_render_shadow_map(const Transform &p_light_xform, float p_max_distance, const Transform &p_cam_transform, const CameraMatrix &p_cam_projection, InstanceBase *const *p_cull_result, int p_cull_count, CameraMatrix &r_world_to_shadow) {
	if (!_shadow_map_prepare()) {
		return false;
	}

	// View frustum slice [near, max distance] in world space.
	CameraMatrix inv_proj = p_cam_projection.inverse();
	float max_dist = p_max_distance > 0.0f ? MIN(p_max_distance, (float)p_cam_projection.get_z_far()) : (float)p_cam_projection.get_z_far();
	Vector3 corners[8];
	int ci = 0;
	for (int x = -1; x <= 1; x += 2) {
		for (int y = -1; y <= 1; y += 2) {
			Vector3 pn = inv_proj.xform(Vector3(x, y, -1));
			Vector3 pf = inv_proj.xform(Vector3(x, y, 1));
			float dn = -pn.z;
			float df = -pf.z;
			if (df > max_dist && df > dn) {
				pf = pn + (pf - pn) * ((max_dist - dn) / (df - dn));
			}
			corners[ci++] = p_cam_transform.xform(pn);
			corners[ci++] = p_cam_transform.xform(pf);
		}
	}
	Vector3 center;
	for (int i = 0; i < 8; i++) {
		center += corners[i];
	}
	center /= 8.0f;
	float radius = 0.0f;
	for (int i = 0; i < 8; i++) {
		radius = MAX(radius, corners[i].distance_to(center));
	}
	radius = Math::ceil(radius * 16.0f) / 16.0f; // stable size
	if (radius <= 0.0f) {
		return false;
	}

	// Light space: the light looks down its -Z. Snap the centre to texels.
	Basis light_basis = p_light_xform.basis.orthonormalized();
	Transform light_rot(light_basis, Vector3());
	Transform world_to_light_rot = light_rot.affine_inverse();
	Vector3 c_ls = world_to_light_rot.xform(center);
	float texel = 2.0f * radius / shadow_map_size;
	c_ls.x = Math::floor(c_ls.x / texel) * texel;
	c_ls.y = Math::floor(c_ls.y / texel) * texel;

	// Depth range: the sphere, extended towards the light to the casters.
	float z_near_ls = c_ls.z + radius; // closest to the light (largest z)
	float z_far_ls = c_ls.z - radius;
	for (int i = 0; i < p_cull_count; i++) {
		InstanceBase *inst = p_cull_result[i];
		if (!inst->visible || inst->base_type != VS::INSTANCE_MESH || inst->cast_shadows == VS::SHADOW_CASTING_SETTING_OFF) {
			continue;
		}
		AABB box = world_to_light_rot.xform(inst->transform.xform(storage->mesh_get_aabb(inst->base, RID())));
		if (box.position.x > c_ls.x + radius || box.position.x + box.size.x < c_ls.x - radius || box.position.y > c_ls.y + radius || box.position.y + box.size.y < c_ls.y - radius) {
			continue;
		}
		z_near_ls = MAX(z_near_ls, box.position.z + box.size.z);
	}
	z_near_ls += 1.0f;

	Transform light_view_inv = Transform(light_basis, light_rot.xform(Vector3(c_ls.x, c_ls.y, z_near_ls)));
	Transform world_to_light = light_view_inv.affine_inverse();
	CameraMatrix light_proj;
	light_proj.set_orthogonal(-radius, radius, -radius, radius, 0.0f, z_near_ls - z_far_ls);

	// Render the casters' depth.
	GLuint prev_fbo = RasterizerStorageGLFF::bound_framebuffer;
	GLint prev_viewport[4];
	glGetIntegerv(GL_VIEWPORT, prev_viewport);
	RasterizerStorageGLFF::bind_framebuffer(shadow_map_fbo);
	glViewport(0, 0, shadow_map_size, shadow_map_size);
	glDisable(GL_SCISSOR_TEST);
	glDepthMask(GL_TRUE);
	glClear(GL_DEPTH_BUFFER_BIT);
	glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	glDisable(GL_LIGHTING);
	glDisable(GL_BLEND);
	bool fog_was_on = _fog_active;
	glDisable(GL_FOG);
	glDisable(GL_CULL_FACE);
	glDisable(GL_TEXTURE_2D);
	glDisable(GL_ALPHA_TEST);
	glDisableClientState(GL_NORMAL_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnable(GL_POLYGON_OFFSET_FILL);
	glPolygonOffset(1.1f, 4.0f);

	glMatrixMode(GL_PROJECTION);
	glPushMatrix();
	GLfloat m[16];
	for (int i = 0; i < 4; i++) {
		for (int j = 0; j < 4; j++) {
			m[i * 4 + j] = light_proj.matrix[i][j];
		}
	}
	glLoadMatrixf(m);
	glMatrixMode(GL_MODELVIEW);
	glPushMatrix();
	_load_transform_gl(world_to_light, m);
	glLoadMatrixf(m);

	for (int i = 0; i < p_cull_count; i++) {
		InstanceBase *inst = p_cull_result[i];
		if (!inst->visible || inst->base_type != VS::INSTANCE_MESH || inst->cast_shadows == VS::SHADOW_CASTING_SETTING_OFF) {
			continue;
		}
		RasterizerStorageGLFF::Mesh *mesh = storage->mesh_owner.getornull(inst->base);
		if (!mesh || _shader_overrides_transform(_instance_first_shader(storage, inst, mesh))) {
			continue;
		}
		glPushMatrix();
		_load_transform_gl(inst->transform, m);
		glMultMatrixf(m);
		for (int s = 0; s < mesh->surfaces.size(); s++) {
			RasterizerStorageGLFF::Surface *surface = mesh->surfaces[s];
			if (surface->vertex_count == 0 || surface->primitive < VS::PRIMITIVE_TRIANGLES) {
				continue;
			}
			RID mat_rid = inst->material_override.is_valid() ? inst->material_override : ((s < inst->materials.size() && inst->materials[s].is_valid()) ? inst->materials[s] : surface->material);
			RasterizerStorageGLFF::Material *mat = storage->material_owner.getornull(mat_rid);
			RasterizerStorageGLFF::Shader *shader = (mat && mat->shader.is_valid()) ? storage->shader_owner.getornull(mat->shader) : nullptr;
			if (_surface_is_translucent(mat, shader, surface) || (shader && shader->depth_test_disabled)) {
				continue; // GLES2 doesn't cast shadows from these either
			}
			// Alpha scissor (leaves, fences): cut out with the albedo alpha.
			bool cutout = false;
			PoolVector<Vector2>::Read ur;
			if (mat && !mat->ff_active && shader && shader->use_alpha_scissor && surface->has_uvs && mat->albedo_texture.is_valid()) {
				RasterizerStorageGLFF::Texture *tex = storage->texture_owner.getornull(mat->albedo_texture);
				if (tex) {
					tex = tex->get_ptr();
				}
				if (tex) {
					cutout = true;
					glEnable(GL_TEXTURE_2D);
					glff_bind_texture(tex);
					Vector2 uv_scale, uv_offset;
					_material_uv_transform(mat, false, uv_scale, uv_offset);
					_set_tex_matrix_uv(tex, uv_scale, uv_offset);
					ur = surface->uvs.read();
					glEnableClientState(GL_TEXTURE_COORD_ARRAY);
					glTexCoordPointer(2, GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV, ur.ptr()));
					glEnable(GL_ALPHA_TEST);
					glAlphaFunc(GL_GREATER, mat->alpha_scissor_threshold);
					glColor4f(1, 1, 1, 1);
				}
			}
			PoolVector<Vector3>::Read vr = surface->vertices.read();
			glVertexPointer(3, GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_VERTEX), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_VERTEX, vr.ptr()));
			PoolVector<uint8_t>::Read ir;
			if (surface->index_count > 0) {
				ir = surface->index_array.read();
			}
			glff_draw_surface(surface, _primitive_to_gl(surface->primitive), ir.ptr());
			if (cutout) {
				glDisable(GL_ALPHA_TEST);
				glDisableClientState(GL_TEXTURE_COORD_ARRAY);
				glDisable(GL_TEXTURE_2D);
				_set_tex_matrix_scale(nullptr);
			}
		}
		glPopMatrix();
	}

	glPopMatrix();
	glMatrixMode(GL_PROJECTION);
	glPopMatrix();
	glMatrixMode(GL_MODELVIEW);
	glDisable(GL_POLYGON_OFFSET_FILL);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glDepthFunc(GL_LEQUAL);
	if (fog_was_on) {
		glEnable(GL_FOG);
	}
	RasterizerStorageGLFF::bind_framebuffer(prev_fbo);
	glViewport(prev_viewport[0], prev_viewport[1], prev_viewport[2], prev_viewport[3]);

	// World -> [0,1] shadow texture coordinates and depth.
	CameraMatrix bias;
	bias.set_identity();
	for (int i = 0; i < 3; i++) {
		bias.matrix[i][i] = 0.5f;
		bias.matrix[3][i] = 0.5f;
	}
	r_world_to_shadow = bias * light_proj * CameraMatrix(world_to_light);
	return true;
}

// Instance batching (opaque pass): visible mesh instances of the same small
// mesh with the same materials, layer mask and lights are drawn as one
// world-space draw per surface, built on the CPU like a MultiMesh batch.
// The first instance (in opaque order) runs the normal per-surface state
// setup with an identity model matrix; at its draw, every member's
// geometry goes out at once and the others are skipped. Only plain
// opaque SpatialMaterials qualify: anything needing per-instance passes or
// state (lightmaps, probes, reflections, Dot3, emission textures,
// next_pass, grow, billboards, distance fade, vertex colours, ...) is
// drawn per instance as before. Stencil shadows and their relight still
// go per instance.
static const int BATCH_MAX_SURFACE_VERTICES = 128;
struct _GLFFInstanceBatch {
	int head;
	LocalVector<int> members; // cull indices, head first
};
static LocalVector<int> _batch_group_of; // per cull index, -1 = none
static LocalVector<_GLFFInstanceBatch> _batch_groups;

static bool _batch_material_ok(RasterizerStorageGLFF *p_storage, RID p_material, const RasterizerStorageGLFF::Surface *p_surface, bool p_reflections, bool p_normal_maps) {
	if (p_surface->primitive != VS::PRIMITIVE_TRIANGLES || p_surface->vertex_count > BATCH_MAX_SURFACE_VERTICES || !p_surface->has_normals) {
		return false;
	}
	const RasterizerStorageGLFF::Material *mat = p_storage->material_owner.getornull(p_material);
	if (!mat) {
		return true;
	}
	if (mat->ff_active || mat->next_pass.is_valid()) {
		return false;
	}
	const RasterizerStorageGLFF::Shader *sh = mat->shader.is_valid() ? p_storage->shader_owner.getornull(mat->shader) : nullptr;
	if (_surface_is_translucent(mat, sh, p_surface)) {
		return false;
	}
	if (!sh) {
		return true;
	}
	if (sh->depth_test_disabled || sh->alpha_blend || sh->depth_draw_mode != RasterizerStorageGLFF::Shader::DEPTH_DRAW_OPAQUE || sh->blend_mode != RasterizerStorageGLFF::GLFF_BLEND_MIX) {
		return false;
	}
	if (sh->grow_enabled || sh->emission_texture || sh->uv1_triplanar || sh->distance_fade_alpha || sh->shadows_disabled || sh->albedo_from_vertex_color || sh->alpha_from_vertex_color || _shader_overrides_transform(sh)) {
		return false;
	}
	if ((p_normal_maps && sh->normal_map) || (p_reflections && !sh->specular_disabled)) {
		return false;
	}
	return true;
}

static uint64_t _batch_key(RasterizerStorageGLFF *p_storage, const RasterizerScene::InstanceBase *p_instance, const RasterizerStorageGLFF::Mesh *p_mesh) {
	uint64_t h = hash_djb2_one_64(p_instance->base.get_id());
	h = hash_djb2_one_64(p_instance->layer_mask, h);
	for (int s = 0; s < p_mesh->surfaces.size(); s++) {
		RID m = p_instance->material_override.is_valid() ? p_instance->material_override : ((s < p_instance->materials.size() && p_instance->materials[s].is_valid()) ? p_instance->materials[s] : p_mesh->surfaces[s]->material);
		h = hash_djb2_one_64(m.get_id(), h);
	}
	h = hash_djb2_one_64(p_instance->light_instances.size(), h);
	for (int l = 0; l < p_instance->light_instances.size(); l++) {
		h = hash_djb2_one_64(p_instance->light_instances[l].get_id(), h);
	}
	return h;
}

// Same key, checked field by field (the hash may collide).
static bool _batch_same(const RasterizerScene::InstanceBase *p_a, const RasterizerScene::InstanceBase *p_b, const RasterizerStorageGLFF::Mesh *p_mesh) {
	if (p_a->base != p_b->base || p_a->layer_mask != p_b->layer_mask || p_a->material_override != p_b->material_override || p_a->light_instances.size() != p_b->light_instances.size()) {
		return false;
	}
	for (int l = 0; l < p_a->light_instances.size(); l++) {
		if (p_a->light_instances[l] != p_b->light_instances[l]) {
			return false;
		}
	}
	for (int s = 0; s < p_mesh->surfaces.size(); s++) {
		RID ma = (s < p_a->materials.size()) ? p_a->materials[s] : RID();
		RID mb = (s < p_b->materials.size()) ? p_b->materials[s] : RID();
		if (ma != mb) {
			return false;
		}
	}
	return true;
}

// Groups the opaque-order instances; groups of one are dropped.
static void _build_instance_batches(RasterizerStorageGLFF *p_storage, RasterizerScene::InstanceBase **p_cull_result, int p_cull_count, const Vector<int> &p_order, bool p_reflections, bool p_normal_maps, bool p_rendering_probe) {
	_batch_group_of.resize(p_cull_count);
	for (int i = 0; i < p_cull_count; i++) {
		_batch_group_of[i] = -1;
	}
	_batch_groups.clear();
	HashMap<uint64_t, int> group_by_key;
	for (int o = 0; o < p_order.size(); o++) {
		int ci = p_order[o];
		const RasterizerScene::InstanceBase *inst = p_cull_result[ci];
		if (!inst->visible || inst->base_type != VS::INSTANCE_MESH || inst->skeleton.is_valid() || inst->material_overlay.is_valid() || inst->lightmap.is_valid() || inst->lightmap_capture_data.size() == 12 || (!p_rendering_probe && inst->reflection_probe_instances.size() > 0)) {
			continue;
		}
		const RasterizerStorageGLFF::Mesh *mesh = p_storage->mesh_owner.getornull(inst->base);
		if (!mesh || mesh->surfaces.size() == 0) {
			continue;
		}
		bool ok = true;
		for (int s = 0; s < mesh->surfaces.size() && ok; s++) {
			const RasterizerStorageGLFF::Surface *surface = mesh->surfaces[s];
			if (surface->vertex_count == 0) {
				continue;
			}
			RID m = inst->material_override.is_valid() ? inst->material_override : ((s < inst->materials.size() && inst->materials[s].is_valid()) ? inst->materials[s] : surface->material);
			ok = _batch_material_ok(p_storage, m, surface, p_reflections, p_normal_maps);
		}
		if (!ok) {
			continue;
		}
		uint64_t key = _batch_key(p_storage, inst, mesh);
		const int *g = group_by_key.getptr(key);
		if (g) {
			_GLFFInstanceBatch &group = _batch_groups[*g];
			if (_batch_same(p_cull_result[group.head], inst, mesh)) {
				group.members.push_back(ci);
				_batch_group_of[ci] = *g;
			}
		} else {
			_GLFFInstanceBatch group;
			group.head = ci;
			group.members.push_back(ci);
			_batch_group_of[ci] = _batch_groups.size();
			group_by_key.set(key, _batch_groups.size());
			_batch_groups.push_back(group);
		}
	}
	for (uint32_t g = 0; g < _batch_groups.size(); g++) {
		if (_batch_groups[g].members.size() < 2) {
			_batch_group_of[_batch_groups[g].head] = -1;
		}
	}
}

// Draws surface p_surface_index of every member in world space (the
// modelview is the view matrix), reusing the MultiMesh batch arrays.
static void _draw_instance_batch(RasterizerStorageGLFF *p_storage, RasterizerScene::InstanceBase **p_cull_result, const LocalVector<int> &p_members, int p_surface_index, GLenum p_primitive) {
	const RasterizerStorageGLFF::Mesh *mesh = p_storage->mesh_owner.getornull(p_cull_result[p_members[0]]->base);
	RasterizerStorageGLFF::Surface *surface = mesh->surfaces[p_surface_index];
	int vcount = surface->vertex_count;
	int icount = surface->index_count > 0 ? surface->index_count : vcount;
	bool want_uvs = surface->has_uvs;
	PoolVector<Vector3>::Read vr = surface->vertices.read();
	PoolVector<Vector3>::Read nr = surface->normals.read();
	PoolVector<Vector2>::Read ur;
	if (want_uvs) {
		ur = surface->uvs.read();
	}
	PoolVector<uint8_t>::Read ir;
	if (surface->index_count > 0) {
		ir = surface->index_array.read();
	}
	bool index32 = surface->vertex_count >= (1 << 16);

	for (uint32_t m = 0; m < p_members.size(); m++) {
		const Transform &xform = p_cull_result[p_members[m]]->transform;
		if ((int)_mm_vertices.size() + vcount > MM_BATCH_MAX_VERTICES) {
			_flush_mm_batch(p_primitive, true, false, want_uvs);
		}
		real_t det = xform.basis.determinant();
		Basis normal_basis = Math::is_zero_approx(det) ? xform.basis : xform.basis.inverse().transposed();
		bool mirrored = det < 0;
		uint32_t base = _mm_vertices.size();
		for (int v = 0; v < vcount; v++) {
			_mm_vertices.push_back(xform.xform(vr[v]));
			_mm_normals.push_back(normal_basis.xform(nr[v]).normalized());
			if (want_uvs) {
				_mm_uvs.push_back(ur[v]);
			}
		}
		for (int k = 0; k + 2 < icount; k += 3) {
			uint32_t a, b, c;
			if (surface->index_count > 0) {
				if (index32) {
					const uint32_t *ix = (const uint32_t *)ir.ptr();
					a = ix[k];
					b = ix[k + 1];
					c = ix[k + 2];
				} else {
					const uint16_t *ix = (const uint16_t *)ir.ptr();
					a = ix[k];
					b = ix[k + 1];
					c = ix[k + 2];
				}
			} else {
				a = k;
				b = k + 1;
				c = k + 2;
			}
			_mm_indices.push_back(base + a);
			_mm_indices.push_back(base + (mirrored ? c : b));
			_mm_indices.push_back(base + (mirrored ? b : c));
		}
	}
	_flush_mm_batch(p_primitive, true, false, want_uvs);
}

// Phase 3 (godot-ports#14 proposal): real mesh/material rendering, walking
// p_cull_result instead of Phase 1's hardcoded test triangle. Scope
// deliberately excludes (see rasterizer_storage_glff.h's Surface/Material
// comments): normal-mapping (no tangents), lightmaps (no UV2), skinning (no
// bones/weights -- fine for this driver's Phase 5 acceptance test, whose
// player/mob animation is pure Pivot-node transform, not skeletal), and the
// rest of SpatialMaterial's PBR params beyond albedo color/texture. Real
// stencil shadow volumes for one primary DirectionalLight (godot-ports#26)
// ARE implemented -- see _render_primary_shadow_and_relight() above and
// this function's own call site further down.
// Lighting is per-vertex GL_LIGHT0-7 (up to 8, the GL 1.2 floor's
// guaranteed minimum) driven directly off RasterizerStorageGLFF::Light's
// already-real color/type/param storage.
void RasterizerSceneGLFF::render_scene(const Transform &p_cam_transform, const CameraMatrix &p_cam_projection, const int p_eye, bool p_cam_ortogonal, InstanceBase **p_cull_result, int p_cull_count, RID *p_light_cull_result, int p_light_cull_count, RID *p_reflection_probe_cull_result, int p_reflection_probe_cull_count, RID p_environment, RID p_shadow_atlas, RID p_reflection_atlas, RID p_reflection_probe, int p_reflection_probe_pass) {
	_GLFFStateCacheScope state_cache_scope;
	// render_shadow() calls after this belong to the next render_scene().
	struct TagBump {
		uint64_t &tag;
		~TagBump() { tag++; }
	} tag_bump{ render_scene_tag };
	// Rendering one face of a reflection probe: into the window's corner,
	// scissored, copied into the probe's cube map at the end.
	ReflectionProbeInstance *probe_render = nullptr;
	GLuint probe_prev_fbo = 0;
	bool probe_in_fbo = false;
	if (p_reflection_probe.is_valid()) {
		probe_render = reflection_probe_instance_owner.getornull(p_reflection_probe);
		if (!probe_render || !probe_render->cube || p_reflection_probe_pass < 0 || p_reflection_probe_pass >= 6) {
			return;
		}
		// Straight into the cube face where framebuffer objects exist,
		// else in the window's corner (size capped to the window) and
		// copied at the end.
		probe_prev_fbo = RasterizerStorageGLFF::bound_framebuffer;
		static const int face_of_step[6] = { 1, 0, 3, 2, 5, 4 };
		probe_in_fbo = _probe_fbo_bind(probe_render, face_of_step[p_reflection_probe_pass]);
		if (!probe_in_fbo) {
			RasterizerStorageGLFF::bind_framebuffer(0);
		}
		glViewport(0, 0, probe_render->size, probe_render->size);
		glEnable(GL_SCISSOR_TEST);
		glScissor(0, 0, probe_render->size, probe_render->size);
	}

	Color ambient_color(0, 0, 0, 1);
	Environment *env = p_environment.is_valid() ? environment_owner.getornull(p_environment) : nullptr;
	if (env) {
		// GLES2: mix(ambient_color, sky irradiance * bg_energy,
		// sky_contribution) * ambient_energy. The sky term is constant here
		// (per-vertex lighting has no per-normal sky lookup): the
		// panorama's average.
		Color amb = env->ambient_color;
		bool sky_bg = env->bg_mode == VS::ENV_BG_SKY || env->bg_mode == VS::ENV_BG_COLOR_SKY;
		RasterizerStorageGLFF::Sky *sky = (sky_bg && env->sky.is_valid()) ? storage->sky_owner.getornull(env->sky) : nullptr;
		if (sky && env->ambient_sky_contribution > 0.0f) {
			Color s = _sky_average(storage, sky) * env->bg_energy;
			amb = amb.linear_interpolate(s, CLAMP(env->ambient_sky_contribution, 0.0f, 1.0f));
		}
		ambient_color = Color(amb.r * env->ambient_energy, amb.g * env->ambient_energy, amb.b * env->ambient_energy, 1.0);
	}

	// GLES2 without a sky (no radiance map): ambient is exactly
	// ambient_color, and the background colour is reflected as specular.
	// Shade with GL lighting even when the scene has no lights so both
	// apply, as GLES2 does. Sky modes keep the old behaviour (unlit when
	// there are no lights) until sky ambient is approximated.
	bool env_without_sky = env && env->bg_mode != VS::ENV_BG_SKY && env->bg_mode != VS::ENV_BG_COLOR_SKY;

	// Sky reflections (cube map of the panorama), where cube maps and
	// reflection-map texgen exist.
	GLuint sky_reflection_cube = 0;
	int sky_reflection_levels = 0;
	if (env && !env_without_sky && env->sky.is_valid() && has_cube_map && has_texgen_reflection_map && sky_reflections_enabled) {
		RasterizerStorageGLFF::Sky *sky = storage->sky_owner.getornull(env->sky);
		if (sky) {
			sky_reflection_cube = _sky_reflection_cube(storage, sky);
			sky_reflection_levels = sky->reflection_cube_levels;
		}
	}
	GLuint sky_reflection_sphere = 0;
	if (env && !env_without_sky && env->sky.is_valid() && !(has_cube_map && has_texgen_reflection_map) && sky_reflections_enabled) {
		RasterizerStorageGLFF::Sky *sky = storage->sky_owner.getornull(env->sky);
		if (sky) {
			sky_reflection_sphere = _sky_reflection_sphere(storage, sky, p_cam_transform.basis);
			sky_reflection_levels = sky->reflection_sphere_levels;
		}
	}
	Color env_specular_color(0, 0, 0, 1);
	if (env_without_sky) {
		env_specular_color = Color(env->bg_color.r * env->bg_energy, env->bg_color.g * env->bg_energy, env->bg_color.b * env->bg_energy, 1.0);
	}

	// Only explicitly re-clear the color buffer here when a real Environment
	// requests a specific solid background (ENV_BG_COLOR/CANVAS/COLOR_SKY).
	// Every other case (no Environment at all -- true for the editor's own
	// 3D viewport camera and any scene without a WorldEnvironment node, and
	// also VS::ENV_BG_CLEAR_COLOR) must NOT touch the color buffer:
	// VisualServerViewport::_draw_viewport() (servers/visual/
	// visual_server_viewport.cpp:99) already called clear_render_target()
	// with the correct default (the "rendering/environment/default_clear_color"
	// project setting, a light grey, not black) before this function runs.
	// An earlier version of this code unconditionally re-cleared to a
	// hardcoded Color(0,0,0,1) fallback whenever no Environment was set,
	// stomping that correct clear with solid black -- exactly the case hit
	// by the editor's own camera, which has no Environment (godot-ports#28).
	// Matches GLES2's identical precedence (rasterizer_scene_gles2.cpp,
	// around its own "clear color" comment).
	// godot-ports#26 bugfix: GL_STENCIL_BUFFER_BIT is folded into this
	// same top-of-frame clear (was a separate, later glClear(GL_STENCIL_
	// BUFFER_BIT) call inside _render_primary_shadow_and_relight()).
	// Confirmed via a minimal isolated repro (a single-mesh scene,
	// stepped one discrete transform change at a time) that the visible
	// per-object brightness was toggling between two states on EVERY
	// distinct transform-change event regardless of the actual resulting
	// orientation -- e.g. resetting to the exact same zero rotation twice
	// in a row still flipped the visible state each time -- which rules
	// out anything keyed off geometry/orientation and points at a
	// stateful clear/buffer issue instead. A stencil-only glClear issued
	// well after, and separately from, the frame's main color+depth
	// clear is exactly the kind of thing that isn't guaranteed to behave
	// consistently on an old driver -- folding it into one combined
	// clear at the top of the frame removes that separation entirely.
	// A transparent_bg Viewport was already cleared to (0,0,0,0) by
	// clear_render_target(); like GLES2, ignore the environment background
	// (colour and sky) there so it stays transparent.
	bool transparent_target = !probe_render && storage->is_current_target_transparent();
	if (!transparent_target && env && (env->bg_mode == VS::ENV_BG_COLOR || env->bg_mode == VS::ENV_BG_CANVAS || env->bg_mode == VS::ENV_BG_COLOR_SKY)) {
		glClearColor(env->bg_color.r, env->bg_color.g, env->bg_color.b, 1.0);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
	} else {
		glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
	}

	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LEQUAL);
	glDepthMask(GL_TRUE);
	glEnable(GL_CULL_FACE);
	glCullFace(GL_BACK);
	glDisable(GL_BLEND);

	GLfloat gl_proj[16];
	_load_camera_matrix_gl(p_cam_projection, gl_proj);
	glMatrixMode(GL_PROJECTION);
	glLoadMatrixf(gl_proj);

	Transform view_transform = p_cam_transform.affine_inverse();
	GLfloat gl_view[16];
	_load_transform_gl(view_transform, gl_view);
	glMatrixMode(GL_MODELVIEW);
	glLoadMatrixf(gl_view);

	// godot-ports#30: real panorama sky, drawn as an ordinary textured
	// skydome -- see _draw_skybox()'s own comment for why this isn't a
	// fixed-function capability question at all. Drawn right after the
	// view/projection matrices are set (it needs them, like any other
	// geometry) and before the main opaque pass, with its own internal
	// depth test/write override so it never occludes or is occluded by
	// real content regardless of draw order after this point.
	if (!transparent_target && env && env->sky.is_valid() && (env->bg_mode == VS::ENV_BG_SKY || env->bg_mode == VS::ENV_BG_COLOR_SKY)) {
		RasterizerStorageGLFF::Sky *sky = storage->sky_owner.getornull(env->sky);
		if (sky && sky->panorama.is_valid()) {
			_draw_skybox(storage, p_cam_transform, sky->panorama);
		}
	}

	// godot-ports#38: dynamic Dot3 light tracking. The scene's first/
	// primary DirectionalLight's world-space "toward the light" unit
	// vector (Godot directional lights shine along -Z, so this is +Z of
	// their transform -- same convention already used for GL_POSITION
	// below), captured once here and reused per-instance further down
	// for any FixedFunctionMaterial opting into ff_dot3_dynamic_light.
	// Deliberately just the first directional light found (matching this
	// backend's existing single-primary-light treatment elsewhere), not
	// a full multi-light Dot3 blend -- see #38's own success criteria.
	bool has_primary_directional_light = false;
	Vector3 primary_directional_light_dir_world;
	// godot-ports#26: which GL_LIGHTn (if any) is the primary shadow-
	// casting directional light this frame, and whether it actually wants
	// shadows (Light::shadow_enabled, wired for real by this issue --
	// previously always false, a no-op stub). -1 means "no shadow pass
	// this frame" -- the common case renders exactly as before.
	GLenum primary_shadow_gl_light = 0;
	bool primary_light_casts_shadow = false;
	// godot-ports#56: additive (default) vs subtractive relight, read off
	// the same primary directional light shadow_enabled comes from.
	bool primary_light_relight_subtractive = false;
	// godot-ports#47: per-light shadow-caster budget override, read off
	// the same primary directional light. Defaults match the values that
	// used to be hardcoded (3 distance-budget, 8 priority-budget).
	int primary_light_max_distance_casters = 3;
	int primary_light_max_priority_casters = 8;

	// Lights are assigned to GL_LIGHT0-7 per instance (_GLFFLightSetup);
	// directional lights take the first slots for the whole frame.
	_GLFFLightSetup light_setup(this, storage);
	const LightInstance *primary_li = light_setup.begin(p_light_cull_result, p_light_cull_count);
	Color primary_light_color;
	if (primary_li) {
		const RasterizerStorageGLFF::Light *light = storage->light_owner.getornull(primary_li->light);
		has_primary_directional_light = true;
		primary_directional_light_dir_world = primary_li->transform.basis.xform(Vector3(0, 0, 1)).normalized();
		primary_shadow_gl_light = GL_LIGHT0; // begin() puts it in slot 0
		// A Viewport framebuffer object without stencil can't take
		// stencil shadows.
		// (Shadow maps don't need stencil.)
		primary_light_casts_shadow = light->shadow_enabled && (shadow_maps_enabled || (stencil_shadows_enabled && (probe_render ? (!probe_in_fbo || probe_fbo_stencil) : storage->current_target_has_stencil())));
		primary_light_relight_subtractive = light->shadow_relight_mode == VS::SHADOW_RELIGHT_MODE_SUBTRACTIVE;
		primary_light_max_distance_casters = light->shadow_max_distance_casters;
		primary_light_max_priority_casters = light->shadow_max_priority_casters;
		float energy = light->param[VS::LIGHT_PARAM_ENERGY] * (light->negative ? -1.0f : 1.0f);
		primary_light_color = Color(light->color.r * energy, light->color.g * energy, light->color.b * energy);
	}

	// With an Environment, surfaces are lit by its ambient light even
	// without lights (sky backgrounds included, now that the sky gives
	// ambient), as in GLES2.
	bool scene_lit = light_setup.has_lights() || env;

	// Fog for everything after the sky.
	_fog_begin(env, p_cam_projection, p_cam_transform, has_primary_directional_light, primary_directional_light_dir_world);
	if (scene_lit) {
		glEnable(GL_LIGHTING);
		glEnable(GL_NORMALIZE);
		GLfloat amb[4] = { ambient_color.r, ambient_color.g, ambient_color.b, 1.0f };
		glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
	} else {
		glDisable(GL_LIGHTING);
	}

	// godot-ports#26: the base pass below must NOT include the shadow-
	// casting light's own contribution -- it gets added back in
	// separately by _render_primary_shadow_and_relight(), masked to only
	// the unshadowed fragments. Its GL_POSITION/GL_DIFFUSE/etc are already
	// set above; disabling it here only turns off its CONTRIBUTION for
	// this base pass, it stays fully configured for later re-enabling.
	// godot-ports#56: in SUBTRACTIVE mode the base pass keeps it enabled --
	// everything is drawn fully lit here, and the second pass subtracts
	// this light's contribution back out only where shadowed instead.
	if (primary_light_casts_shadow && !primary_light_relight_subtractive) {
		light_setup.suppressed_slot = primary_shadow_gl_light - GL_LIGHT0;
	}

	// Two passes: real (depth-tested) scene content first, then anything
	// whose material requests depth_test_disable (editor gizmos/handles,
	// "always on top" overlays) last. This backend has no FBO/depth
	// texture to give "on top" content real depth protection against
	// content drawn after it, so draw ORDER is the only thing that can
	// guarantee it -- p_cull_result's order comes straight from the
	// octree/frustum culling pass and is NOT guaranteed to already put
	// opaque content before on-top content (godot-ports#28: confirmed via
	// incremental isolation testing that the move-gizmo was reliably
	// getting overwritten by the Ground cube's opaque draw whenever the
	// cube happened to be culled/ordered after the gizmo for a given
	// frame -- exactly reproducing the user's "camera-angle-dependent,
	// abrupt disappearance" report, and explained by the octree's
	// traversal order changing with camera position/angle).
	// Performance monitors: same meaning as GLES2's counters.
	RasterizerStorageGLFF::render_info.object_count += p_cull_count;
	const RasterizerStorageGLFF::Material *info_last_material = nullptr;
	const RasterizerStorageGLFF::Surface *info_last_surface = nullptr;

	// Pass 0: opaque. Pass 1: translucent (see _surface_is_translucent()),
	// instances sorted back to front. Pass 2: depth-test-disabled
	// ("on top") surfaces. Drawing blended surfaces in octree order with
	// depth writes on made the result depend on traversal order, which
	// changes with the camera -- visible as flickering geometry.
	// Pass 0 (opaque) order: by the material of the instance's first
	// surface, so consecutive draws share material and texture state, then
	// front to back within a material, so early depth testing rejects
	// hidden pixels. Pass 1 (translucent): back to front.
	Vector<int> back_to_front;
	Vector<int> opaque_order;
	{
		struct OpaqueKey {
			uint64_t material;
			float depth;
			int index;
			bool operator<(const OpaqueKey &p_other) const {
				return material != p_other.material ? material < p_other.material : depth < p_other.depth;
			}
		};
		Vector<Pair<float, int>> by_depth;
		Vector<OpaqueKey> opaque_keys;
		Vector3 cam_pos = p_cam_transform.origin;
		Vector3 cam_fwd = -p_cam_transform.basis.get_axis(2);
		for (int i = 0; i < p_cull_count; i++) {
			const InstanceBase *inst = p_cull_result[i];
			Vector3 center = inst->transform.origin;
			RID first_material = inst->material_override;
			if (inst->base_type == VS::INSTANCE_MESH) {
				AABB aabb = storage->mesh_get_aabb(inst->base, RID());
				center = inst->transform.xform(aabb.position + aabb.size * 0.5f);
				if (!first_material.is_valid()) {
					const RasterizerStorageGLFF::Mesh *m = storage->mesh_owner.getornull(inst->base);
					first_material = (inst->materials.size() > 0 && inst->materials[0].is_valid()) ? inst->materials[0] : ((m && m->surfaces.size() > 0) ? m->surfaces[0]->material : RID());
				}
			} else if (inst->base_type == VS::INSTANCE_IMMEDIATE) {
				AABB aabb = storage->immediate_get_aabb(inst->base);
				center = inst->transform.xform(aabb.position + aabb.size * 0.5f);
				if (!first_material.is_valid()) {
					first_material = storage->immediate_get_material(inst->base);
				}
			} else if (inst->base_type == VS::INSTANCE_MULTIMESH) {
				AABB aabb = storage->multimesh_get_aabb(inst->base);
				center = inst->transform.xform(aabb.position + aabb.size * 0.5f);
			}
			float depth = cam_fwd.dot(center - cam_pos);
			// Negated so ascending sort = farthest first.
			by_depth.push_back(Pair<float, int>(-depth, i));
			OpaqueKey key;
			key.material = first_material.get_id();
			key.depth = depth;
			key.index = i;
			opaque_keys.push_back(key);
		}
		by_depth.sort_custom<PairSort<float, int>>();
		opaque_keys.sort();
		back_to_front.resize(p_cull_count);
		opaque_order.resize(p_cull_count);
		for (int i = 0; i < p_cull_count; i++) {
			back_to_front.write[i] = by_depth[i].second;
			opaque_order.write[i] = opaque_keys[i].index;
		}
	}

	// Instance batches for the opaque pass (see _draw_instance_batch()).
	_batch_groups.clear();
	if (instance_batching_enabled && opaque_order.size() == p_cull_count) {
		_build_instance_batches(storage, p_cull_result, p_cull_count, opaque_order, sky_reflection_cube || sky_reflection_sphere, normal_maps_enabled, probe_render != nullptr);
	}

	for (int pass = 0; pass < 3; pass++) {
		for (int i = 0; i < p_cull_count; i++) {
			InstanceBase *instance = p_cull_result[pass == 0 ? opaque_order[i] : (pass == 1 ? back_to_front[i] : i)];
			const LocalVector<int> *batch_members = nullptr;
			if (pass == 0 && _batch_groups.size()) {
				int g = _batch_group_of[opaque_order[i]];
				if (g >= 0) {
					if (_batch_groups[g].head != opaque_order[i]) {
						continue; // drawn with its batch's first instance
					}
					batch_members = &_batch_groups[g].members;
				}
			}
			if (instance->visible && instance->base_type == VS::INSTANCE_IMMEDIATE) {
				_render_immediate_instance(storage, &light_setup, p_cam_transform, p_cam_projection, instance, pass, scene_lit);
				continue;
			}
			if (instance->visible && instance->base_type == VS::INSTANCE_MULTIMESH) {
				_render_multimesh_instance(storage, &light_setup, p_cam_transform, p_cam_projection, instance, pass, scene_lit, has_multitexture);
				continue;
			}
			if (!instance->visible || instance->base_type != VS::INSTANCE_MESH) {
				continue;
			}

			RasterizerStorageGLFF::Mesh *mesh = storage->mesh_owner.getornull(instance->base);
			if (!mesh) {
				continue;
			}

			bool matrix_pushed = false;
			Transform fog_xform;
			int matrix_key = 0;

			// Lights for this instance; the modelview is the view matrix here.
			if (scene_lit) {
				light_setup.apply(instance);
			}

			// godot-ports#34: real LightmapCapture ambient. lightmap_capture_data
			// is 12 real captured colors (one per fixed cone-trace direction,
			// baked by existing backend-independent engine code, see
			// servers/visual/visual_server_scene.cpp's
			// _update_instance_lightmap_captures) -- no per-pixel directional
			// reconstruction here (that needs real per-fragment math this
			// backend doesn't have), just their flat average as this
			// instance's own GL_LIGHT_MODEL_AMBIENT override, restored back
			// to the scene's own ambient_color once this instance's surfaces
			// are done (see the matching restore at this loop's matrix_pushed
			// cleanup below).
			// Reflection probe for this instance: the first rendered one the
			// engine paired with it (not while rendering a probe).
			ReflectionProbeInstance *instance_probe = nullptr;
			const RasterizerStorageGLFF::ReflectionProbe *instance_probe_data = nullptr;
			// The probe the engine paired with this instance, rendered or
			// not (no cube maps, not rendered yet): its interior ambient
			// applies, and it replaces the sky reflection as in GLES2/3
			// even when its own reflection can't be drawn.
			const RasterizerStorageGLFF::ReflectionProbe *paired_probe_data = nullptr;
			if (!probe_render) {
				for (int p = 0; p < instance->reflection_probe_instances.size(); p++) {
					ReflectionProbeInstance *rpi = reflection_probe_instance_owner.getornull(instance->reflection_probe_instances[p]);
					if (!rpi) {
						continue;
					}
					if (!paired_probe_data) {
						paired_probe_data = storage->reflection_probe_owner.getornull(rpi->probe);
					}
					if (rpi->rendered && rpi->cube) {
						instance_probe = rpi;
						instance_probe_data = storage->reflection_probe_owner.getornull(rpi->probe);
						paired_probe_data = instance_probe_data;
						break;
					}
				}
			}

			Color instance_ambient = ambient_color;
			// Interior probes replace the environment's ambient light.
			if (paired_probe_data && paired_probe_data->interior) {
				float e = paired_probe_data->interior_ambient_energy;
				instance_ambient = Color(paired_probe_data->interior_ambient.r * e, paired_probe_data->interior_ambient.g * e, paired_probe_data->interior_ambient.b * e, 1.0f);
			}
			if (instance->lightmap_capture_data.size() == 12) {
				float r = 0, g = 0, b = 0;
				for (int c = 0; c < 12; c++) {
					r += instance->lightmap_capture_data[c].r;
					g += instance->lightmap_capture_data[c].g;
					b += instance->lightmap_capture_data[c].b;
				}
				instance_ambient = Color(r / 12.0f, g / 12.0f, b / 12.0f, 1.0f);
			}

			// godot-ports#38: the primary directional light's world-space
			// direction, re-expressed in THIS instance's own object space
			// (orthonormalized -- scale doesn't apply to a direction --
			// then transposed, i.e. inverted, since it's already
			// orthonormal). Computed once per instance, not per-unit:
			// every Dot3-combine unit on every surface of this instance
			// that opts into ff_dot3_dynamic_light shares the same value.
			Vector3 instance_dot3_dynamic_dir;
			if (has_primary_directional_light) {
				Basis inv_rot = instance->transform.basis.orthonormalized().transposed();
				instance_dot3_dynamic_dir = inv_rot.xform(primary_directional_light_dir_world).normalized();
			}

			// Each surface with its material, then the material's
			// next_pass chain, each drawn as its own element.
			_surface_elements.clear();
			for (int s = 0; s < mesh->surfaces.size(); s++) {
				if (mesh->surfaces[s]->vertex_count == 0) {
					continue;
				}
				RID m = instance->material_override.is_valid() ? instance->material_override : ((s < instance->materials.size() && instance->materials[s].is_valid()) ? instance->materials[s] : mesh->surfaces[s]->material);
				for (int depth = 0; depth < MAX_NEXT_PASS_DEPTH; depth++) {
					_GLFFSurfaceElement el;
					el.surface = s;
					el.material = m;
					el.base = depth == 0;
					_surface_elements.push_back(el);
					const RasterizerStorageGLFF::Material *mm = storage->material_owner.getornull(m);
					if (!mm || !mm->next_pass.is_valid()) {
						break;
					}
					m = mm->next_pass;
				}
			}

			for (uint32_t e = 0; e < _surface_elements.size(); e++) {
				RasterizerStorageGLFF::Surface *surface = mesh->surfaces[_surface_elements[e].surface];
				const bool base_element = _surface_elements[e].base;

				RID mat_rid = _surface_elements[e].material;
				RasterizerStorageGLFF::Material *mat = storage->material_owner.getornull(mat_rid);
				RasterizerStorageGLFF::Shader *shader = (mat && mat->shader.is_valid()) ? storage->shader_owner.getornull(mat->shader) : nullptr;

				bool surface_on_top = shader && shader->depth_test_disabled;
				bool surface_translucent = _surface_is_translucent(mat, shader, surface);
				int surface_pass = surface_on_top ? 2 : (surface_translucent ? 1 : 0);
				if (surface_pass == pass) {
					if (mat != info_last_material) {
						RasterizerStorageGLFF::render_info.material_switch_count++;
						info_last_material = mat;
					}
					if (surface != info_last_surface) {
						RasterizerStorageGLFF::render_info.surface_switch_count++;
						info_last_surface = surface;
					}
				}
				if (surface_pass != pass) {
					continue;
				}

				// Billboard / fixed-size surfaces get a camera-dependent
				// transform; reload only when the rule changes between
				// surfaces of the same instance.
				int xform_key = _transform_override_key(shader);
				if (matrix_pushed && xform_key != matrix_key) {
					glPopMatrix();
					matrix_pushed = false;
				}
				if (!matrix_pushed) {
					Transform draw_xform = batch_members ? Transform() : _billboard_transform(instance->transform, shader, p_cam_transform, p_cam_projection);
					fog_xform = draw_xform;
					glPushMatrix();
					GLfloat gl_model[16];
					_load_transform_gl(draw_xform, gl_model);
					glMultMatrixf(gl_model);
					_set_front_face_for(draw_xform.basis);
					matrix_pushed = true;
					matrix_key = xform_key;

					GLfloat inst_amb[4] = { instance_ambient.r, instance_ambient.g, instance_ambient.b, 1.0f };
					glLightModelfv(GL_LIGHT_MODEL_AMBIENT, inst_amb);
				}

				Color albedo = mat ? mat->albedo : Color(1, 1, 1, 1);
				if (shader && shader->distance_fade_alpha) {
					AABB aabb = storage->mesh_get_aabb(instance->base, RID());
					albedo.a *= _distance_fade_alpha(mat, shader, instance->transform.xform(aabb.position + aabb.size * 0.5f), p_cam_transform.origin);
				}
				RasterizerStorageGLFF::Texture *tex = (mat && mat->albedo_texture.is_valid()) ? storage->texture_owner.getornull(mat->albedo_texture) : nullptr;
				if (tex) {
					// resolve ViewportTexture proxies (e.g. a SubViewport used as
					// a material's albedo texture) -- see the Texture::proxy
					// comment in rasterizer_storage_glff.h (godot-ports#28).
					tex = tex->get_ptr();
				}

				glColor4f(albedo.r, albedo.g, albedo.b, albedo.a);
				GLfloat mat_diffuse[4];
				_material_diffuse_ambient(storage, mat, albedo, mat_diffuse);
				glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, mat_diffuse);
				glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, mat_diffuse);

				// godot-ports#24 (Phase 4 remainder): FLAG_DISABLE_AMBIENT_LIGHT.
				// GL's own lighting equation is
				// ambient_contrib = GL_LIGHT_MODEL_AMBIENT * GL_AMBIENT(material),
				// computed independently of GL_DIFFUSE -- overriding just the
				// material's own GL_AMBIENT to black zeroes the scene-ambient
				// contribution for this surface while direct-light diffuse/
				// specular continue normally, a real (not approximated) match
				// for what this flag means. Not exposed on FixedFunctionMaterial
				// (godot-ports#35 didn't request it), always explicitly set
				// either way to avoid leaking a previous surface's state.
				bool effective_ambient_disabled = (mat && mat->ff_active) ? false : (shader && shader->ambient_light_disabled);
				if (effective_ambient_disabled) {
					GLfloat zero_ambient[4] = { 0, 0, 0, 1 };
					glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, zero_ambient);
				}

				// godot-ports#24: FEATURE_EMISSION -> GL_EMISSION (core GL 1.0,
				// a genuine direct map, not an approximation). Always set
				// explicitly (including the disabled/black case) since
				// GL_EMISSION is sticky material state that would otherwise
				// leak into a following surface with no emission at all.
				bool effective_emission_enabled = (mat && mat->ff_active) ? false : (shader && shader->emission_enabled);
				Color total_emission(0, 0, 0, 1);
				// With a Multiply-operator emission texture all emission
				// comes from the emission pass below.
				if (effective_emission_enabled && mat && !(shader->emission_texture && shader->emission_op_mul)) {
					total_emission = Color(mat->emission.r * mat->emission_energy, mat->emission.g * mat->emission_energy, mat->emission.b * mat->emission_energy, 1.0f);
				}
				// Background colour reflection (see _env_specular_weight()).
				if (env_without_sky && !(mat && mat->ff_active) && !(shader && shader->specular_disabled)) {
					Color w = _env_specular_weight(storage, mat, albedo);
					total_emission.r += env_specular_color.r * w.r;
					total_emission.g += env_specular_color.g * w.g;
					total_emission.b += env_specular_color.b * w.b;
				}
				GLfloat mat_emission[4] = { total_emission.r, total_emission.g, total_emission.b, 1.0f };
				glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, mat_emission);

				// godot-ports#24: SPECULAR_PHONG approximation. Fixed-function
				// GL_LIGHTING's built-in specular term is itself a Blinn-Phong
				// model (not true Phong), the natural fixed-function
				// equivalent -- SpatialMaterial's "specular" (0..1 intensity)
				// and "roughness" (0..1, inverted here into a GL_SHININESS
				// exponent) drive it directly. specular_disabled (a
				// render_mode token alongside specular_schlick_ggx/toon --
				// none of which have a further fixed-function equivalent
				// beyond this same Blinn-Phong approximation) zeroes it
				// instead, a real, not approximated, "no specular" result.
				bool effective_specular_disabled = (mat && mat->ff_active) ? true : (shader && shader->specular_disabled);
				if (!effective_specular_disabled && mat) {
					GLfloat spec = mat->specular;
					GLfloat mat_specular[4] = { spec, spec, spec, 1.0f };
					glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, mat_specular);
					GLfloat shininess = CLAMP((1.0f - mat->roughness) * 128.0f, 0.0f, 128.0f);
					glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, shininess);
				} else {
					GLfloat zero_specular[4] = { 0, 0, 0, 1 };
					glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, zero_specular);
					glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);
				}

				// godot-ports#24: FLAG_USE_ALPHA_SCISSOR -> glAlphaFunc, a real
				// direct map (core GL 1.0). Always explicitly enabled/disabled
				// per surface to avoid leaking into unrelated draws.
				bool effective_use_alpha_scissor = (mat && mat->ff_active) ? false : (shader && shader->use_alpha_scissor);
				if (effective_use_alpha_scissor && mat) {
					glEnable(GL_ALPHA_TEST);
					glAlphaFunc(GL_GREATER, mat->alpha_scissor_threshold);
				} else {
					glDisable(GL_ALPHA_TEST);
				}

				// Per-material blend mode (godot-ports#24/#17): MIX is the
				// default alpha-blend-if-transparent behavior already in
				// place; ADD/MUL/SUB are real GL blend-equation/-func direct
				// maps, not approximations (SUB needs glBlendEquation, core
				// GL 1.4 -- a real finding from the proposal's material
				// research, not an oversight of the strict-1.2 floor).
				// FixedFunctionMaterial (godot-ports#35) exposes this same
				// blend_mode directly as its own property (criterion 4) --
				// mat->ff_blend_mode, not a Shader/render_mode string, since
				// this material type never has a Shader at all.
				RasterizerStorageGLFF::GLFFBlendMode effective_blend_mode = (mat && mat->ff_active) ? mat->ff_blend_mode : (shader ? shader->blend_mode : RasterizerStorageGLFF::GLFF_BLEND_MIX);
				glBlendEquation(GL_FUNC_ADD);
				if (effective_blend_mode == RasterizerStorageGLFF::GLFF_BLEND_ADD) {
					glEnable(GL_BLEND);
					glBlendFunc(GL_SRC_ALPHA, GL_ONE);
				} else if (effective_blend_mode == RasterizerStorageGLFF::GLFF_BLEND_MUL) {
					glEnable(GL_BLEND);
					glBlendFunc(GL_DST_COLOR, GL_ZERO);
				} else if (effective_blend_mode == RasterizerStorageGLFF::GLFF_BLEND_SUB) {
					glEnable(GL_BLEND);
					glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
					glBlendFunc(GL_SRC_ALPHA, GL_ONE);
				} else if (albedo.a < 0.999f || (shader && !(mat && mat->ff_active) && (shader->alpha_blend || (shader->alpha_from_vertex_color && surface->has_colors)))) {
					glEnable(GL_BLEND);
					glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
				} else {
					glDisable(GL_BLEND);
				}
				bool surface_writes_depth = _surface_writes_depth(mat && mat->ff_active ? nullptr : shader, surface_translucent);
				glDepthMask(surface_writes_depth ? GL_TRUE : GL_FALSE);

				// Per-material cull mode override (default is the GL_BACK set
				// once per-frame above). Unshaded surfaces (editor gizmos,
				// axis lines -- always unshaded, see surface_unshaded below)
				// also skip backface culling by default, regardless of
				// cull_mode: this fixed-function backend has NO CHOICE but to
				// rely on hardware glFrontFace/glCullFace for culling (unlike
				// GLES2/GLES3, which compute front/back-facing per-fragment
				// in a shader, decoupled from hardware winding state) -- so
				// GLFF is the first backend where a real winding mismatch
				// between imported glTF content (reordered to match Godot's
				// CW-front convention at import time) and procedurally-
				// authored SurfaceTool geometry (gizmos, never reordered,
				// possibly GL's native CCW-front) actually matters. This
				// exactly matches the reported symptom (godot-ports#28): the
				// move-gizmo's per-axis cone abruptly vanishing/reappearing
				// as the camera rotates, with no visible size change --
				// classic binary backface-cull behavior, not a scale/culling-
				// frustum/depth issue (all independently ruled out first).
				RasterizerStorageGLFF::GLFFCullMode effective_cull_mode = (mat && mat->ff_active) ? mat->ff_cull_mode : (shader ? shader->cull_mode : RasterizerStorageGLFF::GLFF_CULL_BACK);
				bool effective_unshaded_for_cull = (mat && mat->ff_active) ? mat->ff_unshaded : (shader && shader->unshaded);
				if (effective_cull_mode == RasterizerStorageGLFF::GLFF_CULL_FRONT) {
					glEnable(GL_CULL_FACE);
					glCullFace(GL_FRONT);
				} else if (effective_cull_mode == RasterizerStorageGLFF::GLFF_CULL_DISABLED || effective_unshaded_for_cull) {
					glDisable(GL_CULL_FACE);
				} else {
					glEnable(GL_CULL_FACE);
					glCullFace(GL_BACK);
				}

				bool effective_depth_test_disabled = (mat && mat->ff_active) ? mat->ff_depth_test_disabled : (shader && shader->depth_test_disabled);
				if (effective_depth_test_disabled) {
					glDisable(GL_DEPTH_TEST);
				} else {
					glEnable(GL_DEPTH_TEST);
				}

				// FLAG_UNSHADED: this surface ignores GL_LIGHT0-7 regardless
				// of whether lighting is on for the rest of the scene.
				// FixedFunctionMaterial (godot-ports#35) exposes this
				// directly too (mat->ff_unshaded), same reasoning as
				// blend/cull above.
				bool surface_unshaded = (mat && mat->ff_active) ? mat->ff_unshaded : (shader && shader->unshaded);
				if (surface_unshaded) {
					glDisable(GL_LIGHTING);
				} else if (scene_lit) {
					glEnable(GL_LIGHTING);
				}
				// Normal map (Dot3): the primary light is drawn per pixel by
				// the combiners, so its per-vertex GL light is off for this
				// surface. With additive stencil shadows the sun comes from
				// the relight pass instead (bumped there), so not here.
				RasterizerStorageGLFF::Texture *dot3_normal_tex = nullptr;
				Vector3 dot3_light_obj;
				bool primary_in_base = !(primary_light_casts_shadow && !primary_light_relight_subtractive);
				if (normal_maps_enabled && has_primary_directional_light && primary_in_base && scene_lit && !surface_unshaded && mat && !mat->ff_active && shader && shader->normal_map && !shader->uv1_triplanar && storage->surface_ensure_tangents(surface) && surface->has_uvs && (light_setup.dir_cull_mask[0] & instance->layer_mask)) {
					dot3_light_obj = _dot3_light_object_space(instance->transform, primary_directional_light_dir_world);
					if (dot3_light_obj != Vector3()) {
						dot3_normal_tex = _material_normal_texture(storage, mat);
					}
				}
				bool dot3_surface = dot3_normal_tex != nullptr;

				// Per-surface state of the primary light's slot (slot 0):
				// render_mode shadows_disabled keeps the stencil-shadowed light
				// here instead of leaving it to the relight pass; Dot3 surfaces
				// draw it with the combiners.
				if (has_primary_directional_light && !surface_unshaded) {
					bool in_mask = light_setup.dir_cull_mask[0] & instance->layer_mask;
					bool want = in_mask && !dot3_surface;
					if (light_setup.suppressed_slot == 0) {
						want = want && shader && !(mat && mat->ff_active) && shader->shadows_disabled;
					}
					light_setup._set_slot_enabled(0, want);
				}

				glEnableClientState(GL_VERTEX_ARRAY);
				PoolVector<Vector3>::Read vr = surface->vertices.read();
				bool grown = shader && !(mat && mat->ff_active) && shader->grow_enabled && mat;
				if (grown) {
					const Map<StringName, Variant>::Element *G = mat->params.find("grow");
					float grow = G ? (float)G->get() : 0.0f;
					glVertexPointer(3, GL_FLOAT, grow != 0.0f ? 0 : glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_VERTEX), grow != 0.0f ? glff_client_ptr(_surface_grown_vertices(surface, grow)) : glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_VERTEX, vr.ptr()));
				} else {
					glVertexPointer(3, GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_VERTEX), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_VERTEX, vr.ptr()));
				}
				_fog_bind_coords(vr.ptr(), surface->vertex_count, fog_xform);

				PoolVector<Vector3>::Read nr;
				if (surface->has_normals) {
					nr = surface->normals.read();
					glEnableClientState(GL_NORMAL_ARRAY);
					glNormalPointer(GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_NORMAL), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_NORMAL, nr.ptr()));
				} else {
					glDisableClientState(GL_NORMAL_ARRAY);
				}

				// godot-ports#24: FLAG_ALBEDO_FROM_VERTEX_COLOR. A *shaded*
				// surface requesting this needs GL_COLOR_MATERIAL enabled so
				// the bound per-vertex color array actually feeds the
				// GL_LIGHTING equation's ambient+diffuse material term,
				// instead of glColor4f()'s single flat "current color" above
				// -- the real fixed-function equivalent of this flag (a
				// genuine direct map, not an approximation). Always
				// explicitly enabled/disabled per surface to avoid leaking
				// into unrelated draws. Not exposed on FixedFunctionMaterial
				// (godot-ports#35 didn't request it).
				bool effective_albedo_from_vertex_color = (mat && mat->ff_active) ? false : (shader && shader->albedo_from_vertex_color);
				if (effective_albedo_from_vertex_color && surface->has_colors) {
					// Ambient-disabled surfaces keep their black GL_AMBIENT.
					glColorMaterial(GL_FRONT_AND_BACK, effective_ambient_disabled ? GL_DIFFUSE : GL_AMBIENT_AND_DIFFUSE);
					glEnable(GL_COLOR_MATERIAL);
				} else {
					glDisable(GL_COLOR_MATERIAL);
				}

				// Per-vertex color arrays: the unshaded/max_lights==0 cases
				// (editor gizmos -- axis lines, move/rotate/scale handles,
				// always-unshaded per-vertex-colored geometry, godot-ports#28)
				// draw via glColor4f()'s "current color" directly, no
				// GL_COLOR_MATERIAL needed since lighting is off entirely.
				// effective_albedo_from_vertex_color (just above) is the
				// separate *shaded*-surface case, needing both the array
				// AND GL_COLOR_MATERIAL together.
				if (surface->has_colors && effective_albedo_from_vertex_color) {
					glEnableClientState(GL_COLOR_ARRAY);
					glColorPointer(4, GL_UNSIGNED_BYTE, 0, glff_client_ptr(_surface_tinted_colors(surface, albedo)));
				} else {
					glDisableClientState(GL_COLOR_ARRAY);
				}

				PoolVector<Vector2>::Read ur;
				int highest_unit_used = -1;
				if (mat && mat->ff_active) {
					// godot-ports#35: FixedFunctionMaterial's real
					// multi-texture-unit path. Every unit (when usable --
					// unit 0 always, units 1+ only when has_multitexture)
					// samples the SAME uv set -- this authoring surface
					// targets the classic multi-stage compositing layout
					// (base color feeding a normal-map/detail unit in
					// Combine+Dot3 mode, etc.), not independent UV2-style
					// per-unit coordinates. How many of
					// RasterizerStorageGLFF::FF_TEXTURE_UNIT_MAX units are
					// actually iterated is capped by max_texture_units --
					// real detected hardware capability, regardless of
					// what the material or its project target-GPU tier
					// declare (see rasterizer_storage_glff.h's
					// FF_TEXTURE_UNIT_MAX comment).
					if (surface->has_uvs) {
						ur = surface->uvs.read();
					}

					int unit_cap = MIN(RasterizerStorageGLFF::FF_TEXTURE_UNIT_MAX, max_texture_units);
					for (int u = 0; u < unit_cap; u++) {
						if (u > 0 && !has_multitexture) {
							break;
						}
						RasterizerStorageGLFF::Texture *ff_tex = mat->ff_tex[u].is_valid() ? storage->texture_owner.getornull(mat->ff_tex[u]) : nullptr;
						if (ff_tex) {
							ff_tex = ff_tex->get_ptr();
						}
						GLenum second_operand_source = (u == 0) ? GL_PRIMARY_COLOR : GL_PREVIOUS;
						// godot-ports#38: a material opting into dynamic
						// light tracking gets the real primary directional
						// light's direction (already converted to this
						// instance's object space above) instead of its
						// own authored static ff_dot3_light_direction --
						// falls back to the static value when the scene has
						// no directional light at all, rather than an
						// undefined/zero direction.
						const Vector3 &effective_dot3_dir = (mat->ff_dot3_dynamic_light && has_primary_directional_light) ? instance_dot3_dynamic_dir : mat->ff_dot3_light_direction;
						bool wants_uv_array = _ff_setup_texture_unit(this, GL_TEXTURE0 + u, second_operand_source, ff_tex, mat->ff_env_mode[u], mat->ff_combine_func[u], mat->ff_texgen_mode[u], effective_dot3_dir);
						if (ff_tex && wants_uv_array && surface->has_uvs) {
							glTexCoordPointer(2, GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV, ur.ptr()));
						} else if (ff_tex && wants_uv_array) {
							glDisableClientState(GL_TEXTURE_COORD_ARRAY);
						}
						if (ff_tex) {
							highest_unit_used = u;
						}
					}
				} else if (dot3_surface) {
					Vector2 uv_scale, uv_offset;
					_material_uv_transform(mat, false, uv_scale, uv_offset);
					ur = surface->uvs.read();
					Color sun_albedo(primary_light_color.r * albedo.r, primary_light_color.g * albedo.g, primary_light_color.b * albedo.b);
					_setup_dot3_units(this, surface, dot3_normal_tex, (tex && surface->has_uvs) ? tex : nullptr, sun_albedo, true, uv_scale, uv_offset, dot3_light_obj, _material_normal_scale(mat), ur.ptr());
				} else if (tex && shader && shader->uv1_triplanar) {
					glEnable(GL_TEXTURE_2D);
					glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
					glff_bind_texture(tex);
					_set_tex_matrix_scale(tex); // godot-ports#42
					_build_triplanar_uvs(triplanar_uvs, surface, mat, shader->world_vertex_coords, instance->transform);
					ur = triplanar_uvs.read();
					glEnableClientState(GL_TEXTURE_COORD_ARRAY);
					glTexCoordPointer(2, GL_FLOAT, 0, glff_client_ptr(ur.ptr()));
				} else if (surface->has_uvs && tex) {
					glEnable(GL_TEXTURE_2D);
					glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
					glff_bind_texture(tex);
					{
						Vector2 uv_scale, uv_offset;
						_material_uv_transform(mat, false, uv_scale, uv_offset);
						_set_tex_matrix_uv(tex, uv_scale, uv_offset); // godot-ports#42 + uv1_scale/offset
					}
					ur = surface->uvs.read();
					glEnableClientState(GL_TEXTURE_COORD_ARRAY);
					glTexCoordPointer(2, GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV, ur.ptr()));
				} else {
					glDisable(GL_TEXTURE_2D);
					glDisableClientState(GL_TEXTURE_COORD_ARRAY);
					_set_tex_matrix_scale(nullptr); // godot-ports#42: reset GL_TEXTURE0, the unit this branch's sibling above uses
				}

				// Single-pass lightmap and emission texture (see
				// _fold_unit_begin()); otherwise they're extra draws below.
				bool lightmap_folded = false;
				bool emission_folded = false;
				int fold_end = 1;
				PoolVector<Vector2>::Read fold_uv2;
				PoolVector<Vector2>::Read fold_euv;
				if (single_pass_combine && !(mat && mat->ff_active) && !dot3_surface) {
					if (pass == 0 && base_element && !surface_unshaded && surface->has_uv2 && instance->lightmap.is_valid() && fold_end < max_texture_units) {
						RasterizerStorageGLFF::Texture *lm = storage->texture_owner.getornull(instance->lightmap);
						if (lm) {
							lm = lm->get_ptr();
						}
						if (lm) {
							fold_uv2 = surface->uv2.read();
							_fold_lightmap_unit(fold_end, lm, glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV2, fold_uv2.ptr()), instance->lightmap_uv_rect);
							lightmap_folded = true;
							fold_end++;
						}
					}
					if (has_texture_env_combine3 && effective_emission_enabled && mat && shader->emission_texture && (shader->emission_on_uv2 ? surface->has_uv2 : surface->has_uvs) && fold_end < max_texture_units) {
						const Map<StringName, Variant>::Element *ET = mat->params.find("texture_emission");
						RasterizerStorageGLFF::Texture *etex = ET ? storage->texture_owner.getornull(RID(ET->get())) : nullptr;
						if (etex) {
							etex = etex->get_ptr();
						}
						float energy = mat->emission_energy;
						Color c = shader->emission_op_mul ? Color(mat->emission.r * energy, mat->emission.g * energy, mat->emission.b * energy) : Color(energy, energy, energy);
						if (etex && c.r <= 1.0f && c.g <= 1.0f && c.b <= 1.0f) {
							Vector2 uv_scale, uv_offset;
							_material_uv_transform(mat, shader->emission_on_uv2, uv_scale, uv_offset);
							fold_euv = shader->emission_on_uv2 ? surface->uv2.read() : surface->uvs.read();
							_fold_emission_unit(fold_end, etex, glff_surface_ptr(surface, shader->emission_on_uv2 ? RasterizerStorageGLFF::GLFF_ARRAY_UV2 : RasterizerStorageGLFF::GLFF_ARRAY_UV, fold_euv.ptr()), glff_surface_stride(surface, shader->emission_on_uv2 ? RasterizerStorageGLFF::GLFF_ARRAY_UV2 : RasterizerStorageGLFF::GLFF_ARRAY_UV), c, uv_scale, uv_offset);
							emission_folded = true;
							fold_end++;
						}
					}
					if (fold_end > 1) {
						glActiveTexture(GL_TEXTURE0);
						glClientActiveTexture(GL_TEXTURE0);
					}
				}

				GLenum gl_primitive = _primitive_to_gl(surface->primitive);

				// godot-ports#45: real point-primitive size. A real, core
				// GL 1.0 fixed-function state -- GL_POINTS geometry (e.g.
				// editor gizmo handle markers) is inherently always
				// screen-facing already, no billboard trick needed, but
				// was rendering at OpenGL's own default (1px) since
				// nothing here ever called glPointSize() before now.
				if (surface->primitive == VS::PRIMITIVE_POINTS) {
					glPointSize((mat && !mat->ff_active) ? MAX(1.0f, mat->point_size) : 1.0f);
				}
				if (surface->primitive == VS::PRIMITIVE_LINES || surface->primitive == VS::PRIMITIVE_LINE_STRIP || surface->primitive == VS::PRIMITIVE_LINE_LOOP) {
					glLineWidth((mat && !mat->ff_active) ? MAX(1.0f, mat->line_width) : 1.0f);
				}

				{
					PoolVector<uint8_t>::Read ir;
					if (surface->index_count > 0) {
						ir = surface->index_array.read();
					}

					// depth_draw_alpha_prepass: depth for the opaque parts
					// first (alpha >= 0.99, as GLES2), so the blended draw
					// sorts against itself.
					if (pass == 1 && shader && !(mat && mat->ff_active) && shader->depth_draw_mode == RasterizerStorageGLFF::Shader::DEPTH_DRAW_ALPHA_PREPASS) {
						glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
						glDepthMask(GL_TRUE);
						glEnable(GL_ALPHA_TEST);
						glAlphaFunc(GL_GEQUAL, 0.99f);
						glff_draw_surface(surface, gl_primitive, ir.ptr());
						glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
						glDepthMask(surface_writes_depth ? GL_TRUE : GL_FALSE);
						if (effective_use_alpha_scissor && mat) {
							glAlphaFunc(GL_GREATER, mat->alpha_scissor_threshold);
						} else {
							glDisable(GL_ALPHA_TEST);
						}
					}

					if (batch_members) {
						_draw_instance_batch(storage, p_cull_result, *batch_members, _surface_elements[e].surface, gl_primitive);
					} else {
						glff_draw_surface(surface, gl_primitive, ir.ptr());
					}
				}
				if (dot3_surface) {
					_reset_dot3_units();
				}
				if (fold_end > 1) {
					_fold_units_end(fold_end);
				}

	// godot-ports#23: baked lightmap modulation, a second draw
				// pass over the SAME geometry (not a single-pass multitexture
				// combine, per godot-ports#16's design -- strict GL 1.2 can't
				// assume GL_ARB_multitexture, but a second pass works on any
				// GL 1.0+ implementation). instance->lightmap/lightmap_uv_rect
				// are set by VisualServerScene::instance_set_use_lightmap()
				// (core, unrelated to LightmapCapture -- see the Surface
				// struct's uv2 comment) for a *static* baked-lightmap mesh.
				// glDepthFunc(GL_EQUAL) + a fresh GL_DST_COLOR/GL_ZERO
				// multiply blend means this pass only darkens/tints exactly
				// the fragments the opaque pass just drew, by exactly the
				// lightmap's own baked color -- gated on pass==0 (opaque
				// only, never the on-top/gizmo pass) and !surface_unshaded
				// (matches GLES2's own gating: an unshaded surface ignores
				// all lighting, lightmap included).
				if (!lightmap_folded && pass == 0 && base_element && !surface_unshaded && surface->has_uv2 && instance->lightmap.is_valid()) {
					RasterizerStorageGLFF::Texture *lightmap_tex = storage->texture_owner.getornull(instance->lightmap);
					if (lightmap_tex) {
						lightmap_tex = lightmap_tex->get_ptr();
					}
					if (lightmap_tex) {
						PoolVector<Vector2>::Read u2r = surface->uv2.read();

						glActiveTexture(GL_TEXTURE0);
						glClientActiveTexture(GL_TEXTURE0);
						glEnable(GL_TEXTURE_2D);
						glff_bind_texture(lightmap_tex);
						glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
						glEnableClientState(GL_TEXTURE_COORD_ARRAY);
						glTexCoordPointer(2, GL_FLOAT, glff_surface_stride(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV2), glff_surface_ptr(surface, RasterizerStorageGLFF::GLFF_ARRAY_UV2, u2r.ptr()));

						// lightmap_uv_rect remaps UV2 for atlas-packed
						// lightmap textures (a plain scale+offset) -- the
						// fixed-function texture matrix does this for free,
						// no need to touch the vertex array itself.
						// godot-ports#42: composed with the lightmap
						// texture's own POT-padding scale (godot-ports#40),
						// since lightmap_uv_rect is normalized against its
						// LOGICAL size, not the real (possibly POT-padded)
						// GL storage -- applied outermost so it maps the
						// atlas-remapped coordinate into the real texture's
						// populated sub-rect.
						float lm_scale_u, lm_scale_v;
						_get_tex_uv_scale_3d(lightmap_tex, lm_scale_u, lm_scale_v);
						glMatrixMode(GL_TEXTURE);
						glPushMatrix();
						glLoadIdentity();
						if (lm_scale_u != 1.0f || lm_scale_v != 1.0f) {
							glScalef(lm_scale_u, lm_scale_v, 1.0f);
						}
						const Rect2 &uv_rect = instance->lightmap_uv_rect;
						glTranslatef(uv_rect.position.x, uv_rect.position.y, 0.0f);
						glScalef(uv_rect.size.x, uv_rect.size.y, 1.0f);
						glMatrixMode(GL_MODELVIEW);

						glDisableClientState(GL_COLOR_ARRAY);
						glColor4f(1, 1, 1, 1);
						glDisable(GL_LIGHTING);

						glDepthFunc(GL_EQUAL);
						glDepthMask(GL_FALSE);
						glEnable(GL_BLEND);
						glBlendEquation(GL_FUNC_ADD);
						glBlendFunc(GL_DST_COLOR, GL_ZERO);
						_fog_set_color(GLFF_FOG_COLOR_WHITE);

						{
							PoolVector<uint8_t>::Read ir;
							if (surface->index_count > 0) {
								ir = surface->index_array.read();
							}
							glff_draw_surface(surface, gl_primitive, ir.ptr());
						}

						_fog_set_color(GLFF_FOG_COLOR_ENV);
						glDepthFunc(GL_LEQUAL);
						glDepthMask(GL_TRUE);
						if (!surface_unshaded && scene_lit) {
							glEnable(GL_LIGHTING);
						}
						glMatrixMode(GL_TEXTURE);
						glPopMatrix();
						glMatrixMode(GL_MODELVIEW);

						// Restore this surface's own blend state -- the
						// lightmap pass forced GL_DST_COLOR/GL_ZERO above,
						// unconditionally enabled, regardless of what the
						// surface's own effective_blend_mode/albedo alpha
						// established earlier in this same iteration.
						glBlendEquation(GL_FUNC_ADD);
						if (effective_blend_mode == RasterizerStorageGLFF::GLFF_BLEND_ADD) {
							glEnable(GL_BLEND);
							glBlendFunc(GL_SRC_ALPHA, GL_ONE);
						} else if (effective_blend_mode == RasterizerStorageGLFF::GLFF_BLEND_MUL) {
							glEnable(GL_BLEND);
							glBlendFunc(GL_DST_COLOR, GL_ZERO);
						} else if (effective_blend_mode == RasterizerStorageGLFF::GLFF_BLEND_SUB) {
							glEnable(GL_BLEND);
							glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
							glBlendFunc(GL_SRC_ALPHA, GL_ONE);
						} else if (albedo.a < 0.999f) {
							glEnable(GL_BLEND);
							glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
						} else {
							glDisable(GL_BLEND);
						}
					}
				}

				// Emission texture: an extra additive draw (works on any GL),
				// since Godot adds emission after lighting, untinted by the
				// albedo. Add operator: the emission colour is already in
				// GL_EMISSION and this adds texture * energy. Multiply: all
				// of colour * texture * energy is drawn here.
				if (!emission_folded && effective_emission_enabled && mat && shader->emission_texture && (shader->emission_on_uv2 ? surface->has_uv2 : surface->has_uvs)) {
					const Map<StringName, Variant>::Element *ET = mat->params.find("texture_emission");
					RasterizerStorageGLFF::Texture *etex = ET ? storage->texture_owner.getornull(RID(ET->get())) : nullptr;
					if (etex) {
						etex = etex->get_ptr();
					}
					if (etex) {
						float energy = mat->emission_energy;
						Color c = shader->emission_op_mul ? Color(mat->emission.r * energy, mat->emission.g * energy, mat->emission.b * energy) : Color(energy, energy, energy);
						if (has_multitexture) {
							glActiveTexture(GL_TEXTURE0);
							glClientActiveTexture(GL_TEXTURE0);
						}
						glDisable(GL_LIGHTING);
						glDisable(GL_COLOR_MATERIAL);
						glDisableClientState(GL_COLOR_ARRAY);
						glColor4f(c.r, c.g, c.b, albedo.a);
						glDisable(GL_ALPHA_TEST);
						glEnable(GL_TEXTURE_2D);
						glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
						glff_bind_texture(etex);
						Vector2 uv_scale, uv_offset;
						_material_uv_transform(mat, shader->emission_on_uv2, uv_scale, uv_offset);
						_set_tex_matrix_uv(etex, uv_scale, uv_offset);
						PoolVector<Vector2>::Read eur = shader->emission_on_uv2 ? surface->uv2.read() : surface->uvs.read();
						glEnableClientState(GL_TEXTURE_COORD_ARRAY);
						glTexCoordPointer(2, GL_FLOAT, glff_surface_stride(surface, shader->emission_on_uv2 ? RasterizerStorageGLFF::GLFF_ARRAY_UV2 : RasterizerStorageGLFF::GLFF_ARRAY_UV), glff_surface_ptr(surface, shader->emission_on_uv2 ? RasterizerStorageGLFF::GLFF_ARRAY_UV2 : RasterizerStorageGLFF::GLFF_ARRAY_UV, eur.ptr()));

						glEnable(GL_BLEND);
						glBlendEquation(GL_FUNC_ADD);
						glBlendFunc(GL_SRC_ALPHA, GL_ONE);
						glDepthMask(GL_FALSE);
						glDepthFunc(GL_LEQUAL);
						_fog_set_color(GLFF_FOG_COLOR_BLACK);
						{
							PoolVector<uint8_t>::Read ir;
							if (surface->index_count > 0) {
								ir = surface->index_array.read();
							}
							glff_draw_surface(surface, gl_primitive, ir.ptr());
						}
						_fog_set_color(GLFF_FOG_COLOR_ENV);
						glDepthMask(surface_writes_depth ? GL_TRUE : GL_FALSE);
						_set_tex_matrix_scale(nullptr);
					}
				}

				// Sky reflection: an additive pass for surfaces whose
				// reflection is visible (environment BRDF weight above 5%).
				// A reflection probe replaces the sky (intensity instead of
				// background energy; lookups in the probe's local space).
				bool use_probe = instance_probe && instance_probe_data;
				bool use_sky = (sky_reflection_cube || sky_reflection_sphere) && !paired_probe_data;
				if ((use_probe || use_sky) && !surface_unshaded && surface->has_normals && mat && !mat->ff_active && shader && !shader->specular_disabled) {
					Color weight = _env_specular_weight(storage, mat, albedo) * (use_probe ? instance_probe_data->intensity : env->bg_energy);
					if (MAX(weight.r, MAX(weight.g, weight.b)) > 0.05f) {
						if (has_multitexture) {
							glActiveTexture(GL_TEXTURE0);
							glClientActiveTexture(GL_TEXTURE0);
						}
						if (use_probe) {
							Basis to_probe = instance_probe->transform.basis.orthonormalized().transposed() * p_cam_transform.basis;
							_draw_cube_reflection(surface, gl_primitive, instance_probe->cube, instance_probe->levels, to_probe, weight, albedo.a, mat->roughness);
						} else {
							_draw_cube_reflection(surface, gl_primitive, sky_reflection_cube ? sky_reflection_cube : sky_reflection_sphere, sky_reflection_levels, p_cam_transform.basis, weight, albedo.a, mat->roughness, !sky_reflection_cube);
						}
						glDepthMask(surface_writes_depth ? GL_TRUE : GL_FALSE);
					}
				}

				// Leave texture-unit state back at unit 0 for every other
				// code path (2D canvas rendering, other materials in this
				// same pass) that assumes GL_TEXTURE0 is always the active
				// unit and never touches multitexture at all.
				//
				// Switching which unit is ACTIVE is not enough on its own --
				// GL_TEXTURE_2D's enabled state is tracked independently
				// PER UNIT, not just on whichever unit is currently active.
				// _ff_setup_texture_unit() enables unit 1+ directly and
				// nothing else ever disables it again once this material's
				// draw is done, so it stayed permanently enabled/bound/
				// combining for the rest of the frame (and every frame
				// after) -- a real, confirmed bug: an FF material using 2+
				// units visibly tinted the ENTIRE editor (2D UI panels,
				// unrelated 3D geometry, the skydome) with its unit-1
				// texture, and is the likely trigger for a real ATI driver
				// hang seen switching Env Mode to Combine afterward (the
				// driver ending up evaluating an inconsistent multi-unit
				// combiner state across units the rest of the code never
				// expected to still be active). Explicitly disable every
				// unit above 0 here, not just re-select unit 0.
				if (has_multitexture && (highest_unit_used > 0 || (mat && mat->ff_active))) {
					for (int u = 1; u < RasterizerStorageGLFF::FF_TEXTURE_UNIT_MAX; u++) {
						glActiveTexture(GL_TEXTURE0 + u);
						glClientActiveTexture(GL_TEXTURE0 + u);
						glDisable(GL_TEXTURE_2D);
						glDisable(GL_TEXTURE_GEN_S);
						glDisable(GL_TEXTURE_GEN_T);
						glDisableClientState(GL_TEXTURE_COORD_ARRAY);
					}
					glClientActiveTexture(GL_TEXTURE0);
					glActiveTexture(GL_TEXTURE0);
				}
			}

			if (matrix_pushed) {
				GLfloat amb[4] = { ambient_color.r, ambient_color.g, ambient_color.b, 1.0f };
				glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
				_restore_front_face();
				glPopMatrix();
			}
		}
	}

	// godot-ports#26: real stencil-shadow-volume pass + additive relight
	// for the one primary shadow-casting DirectionalLight, if any. Must
	// run AFTER the two passes above (needs their real, already-populated
	// depth buffer to test shadow-volume fragments against) and BEFORE
	// the glow capture below (glow should see the fully shadow-relit
	// scene, matching how it already sees the lightmap pass's own
	// contribution from inside the loop above).
	// Translucent surfaces leave depth writes off.
	glDepthMask(GL_TRUE);
	_fog_unbind_coords(); // shadow volumes draw other arrays

	if (primary_light_casts_shadow) {
		_GLFFShadowMapLookup shadow_map;
		bool use_shadow_map = false;
		if (shadow_maps_enabled && primary_li) {
			const RasterizerStorageGLFF::Light *light = storage->light_owner.getornull(primary_li->light);
			shadow_map.texture = shadow_map_tex;
			shadow_map.unit = max_texture_units - 1;
			// The engine's light-space cull where it gave one, else the
			// camera's visible instances.
			LightInstance *pli = const_cast<LightInstance *>(primary_li);
			bool engine_casters = pli->shadow_casters_tag == render_scene_tag && pli->shadow_casters.size() > 0;
			use_shadow_map = light && _render_shadow_map(primary_li->transform, light->param[VS::LIGHT_PARAM_SHADOW_MAX_DISTANCE], p_cam_transform, p_cam_projection, engine_casters ? pli->shadow_casters.ptr() : p_cull_result, engine_casters ? (int)pli->shadow_casters.size() : p_cull_count, shadow_map.world_to_shadow);
			shadow_map.texture = shadow_map_tex;
		}
		_render_primary_shadow_and_relight(storage, &light_setup, primary_shadow_gl_light, primary_directional_light_dir_world, p_cam_transform, p_cam_projection, p_cull_result, p_cull_count, primary_light_relight_subtractive, ambient_color, primary_light_max_distance_casters, primary_light_max_priority_casters, use_shadow_map ? &shadow_map : nullptr);
	}

	// godot-ports#31: capture+blur+blend the fully-composited opaque/
	// blended scene built up above, before the cleanup below tears down
	// the client-state this function's own draws relied on. Must run
	// before that cleanup (glow re-establishes and then re-tears-down its
	// own subset of it) and, being a screen-space post-process, is
	// correctly placed after every real 3D draw call for this frame and
	// before the 2D canvas pass that runs after render_scene() returns.
	_fog_end();
	if (env && env->glow_enabled && !probe_render) {
		_draw_glow(_get_glow_amount(env), env->glow_blend_mode, env);
	}
	if (env && env->adjustments_enabled && !probe_render) {
		_draw_adjustments(env->adjustments_brightness, env->adjustments_contrast, storage->is_current_target_transparent());
	}
	if (probe_render) {
		// Steps are -X, +X, -Y, +Y, -Z, +Z (VisualServerScene), as GLES2.
		static const int face_of_step[6] = { 1, 0, 3, 2, 5, 4 };
		glBindTexture(GL_TEXTURE_CUBE_MAP, probe_render->cube);
		if (!probe_in_fbo) {
			glCopyTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face_of_step[p_reflection_probe_pass], 0, 0, 0, 0, 0, probe_render->size, probe_render->size);
		}
		probe_render->faces_done |= 1 << p_reflection_probe_pass;
		if (probe_in_fbo && probe_render->faces_done == 0x3F && probe_render->levels > 1) {
			// Rendering into level 0 doesn't trigger SGIS mipmap generation.
			glGenerateMipmapEXT(GL_TEXTURE_CUBE_MAP);
		}
		glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
		glDisable(GL_SCISSOR_TEST);
		RasterizerStorageGLFF::bind_framebuffer(probe_prev_fbo);
	}

	glDisableClientState(GL_VERTEX_ARRAY);
	glDisableClientState(GL_NORMAL_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	light_setup.disable_all();
	glDisable(GL_LIGHTING);
	glDisable(GL_TEXTURE_2D);
	glDisable(GL_BLEND);
	glDisable(GL_ALPHA_TEST);
	// A BLEND_MODE_SUB surface leaves GL_FUNC_REVERSE_SUBTRACT active --
	// canvas_begin() (2D pass, runs right after this) never touches the
	// blend equation itself, only glBlendFunc, so this must be reset here
	// or every subsequent 2D draw this frame silently blends with the
	// wrong arithmetic operator.
	glBlendEquation(GL_FUNC_ADD);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
}

bool RasterizerSceneGLFF::reflection_probe_instance_needs_redraw(RID p_instance) {
	ReflectionProbeInstance *rpi = reflection_probe_instance_owner.getornull(p_instance);
	const RasterizerStorageGLFF::ReflectionProbe *probe = rpi ? storage->reflection_probe_owner.getornull(rpi->probe) : nullptr;
	return probe && probe->update_mode == VS::REFLECTION_PROBE_UPDATE_ALWAYS;
}

// Cube map at the probe's resolution, capped to the window (faces are
// rendered into its corner) and 256, mipmapped by the driver
// (SGIS_generate_mipmap) when it can, for rough surfaces.
bool RasterizerSceneGLFF::reflection_probe_instance_begin_render(RID p_instance, RID p_reflection_atlas) {
	ReflectionProbeInstance *rpi = reflection_probe_instance_owner.getornull(p_instance);
	if (!rpi || !reflection_probes_enabled) {
		return false;
	}
	const RasterizerStorageGLFF::ReflectionProbe *probe = storage->reflection_probe_owner.getornull(rpi->probe);
	if (!probe) {
		return false;
	}
	Size2 window = OS::get_singleton()->get_window_size();
	int limit = RasterizerStorageGLFF::fbo_supported ? 256 : MIN(256, (int)MIN(window.width, window.height));
	int size = 16;
	while (size * 2 <= MIN(probe->resolution, limit)) {
		size *= 2;
	}
	if (size > limit) {
		return false;
	}

	if (!rpi->cube || rpi->size != size) {
		if (!rpi->cube) {
			glGenTextures(1, &rpi->cube);
		}
		rpi->size = size;
		glBindTexture(GL_TEXTURE_CUBE_MAP, rpi->cube);
		if (has_generate_mipmap) {
			glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_GENERATE_MIPMAP_SGIS, GL_TRUE);
		}
		for (int f = 0; f < 6; f++) {
			glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGB, size, size, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
		}
		rpi->levels = 1;
		if (has_generate_mipmap) {
			for (int s = size; s > 1; s >>= 1) {
				rpi->levels++;
			}
		}
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, rpi->levels > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
		RasterizerStorageGLFF::track_texture_mem(rpi->mem, RasterizerStorageGLFF::estimate_gl_mem(size, size, GL_RGB, rpi->levels > 1) * 6);
	}
	rpi->faces_done = 0;
	return true;
}

#define GLFF_DEPTH24_STENCIL8 0x88F0
#define GLFF_DEPTH_COMPONENT24 0x81A6

// Binds the shared probe framebuffer with face p_face of the probe's cube
// as colour. The depth (+ stencil) renderbuffer follows the probe's size
// (EXT_framebuffer_object wants equal attachment sizes). Returns false (nothing bound) when unsupported or incomplete.
bool RasterizerSceneGLFF::_probe_fbo_bind(ReflectionProbeInstance *p_probe, int p_face) {
	if (!RasterizerStorageGLFF::fbo_supported) {
		return false;
	}
	if (!probe_fbo) {
		glGenFramebuffersEXT(1, &probe_fbo);
		glGenRenderbuffersEXT(1, &probe_depth_rb);
	}
	RasterizerStorageGLFF::bind_framebuffer(probe_fbo);
	if (probe_fbo_size != p_probe->size) {
		probe_fbo_size = p_probe->size;
		glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, probe_depth_rb);
		probe_fbo_stencil = RasterizerStorageGLFF::fbo_packed_depth_stencil;
		glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, probe_fbo_stencil ? GLFF_DEPTH24_STENCIL8 : GLFF_DEPTH_COMPONENT24, probe_fbo_size, probe_fbo_size);
		glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, 0);
		glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_DEPTH_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, probe_depth_rb);
		glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_STENCIL_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, probe_fbo_stencil ? probe_depth_rb : 0);
	}
	glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_CUBE_MAP_POSITIVE_X + p_face, p_probe->cube, 0);
	GLenum status = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
	if (status != GL_FRAMEBUFFER_COMPLETE_EXT && probe_fbo_stencil) {
		// Packed depth-stencil refused here: depth only, no shadows.
		probe_fbo_stencil = false;
		glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_STENCIL_ATTACHMENT_EXT, GL_RENDERBUFFER_EXT, 0);
		glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, probe_depth_rb);
		glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GLFF_DEPTH_COMPONENT24, probe_fbo_size, probe_fbo_size);
		glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, 0);
		status = glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT);
	}
	if (status != GL_FRAMEBUFFER_COMPLETE_EXT) {
		glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_CUBE_MAP_POSITIVE_X + p_face, 0, 0);
		RasterizerStorageGLFF::bind_framebuffer(0);
		return false;
	}
	return true;
}

bool RasterizerSceneGLFF::free(RID p_rid) {
	if (shadow_atlas_owner.owns(p_rid)) {
		memdelete(shadow_atlas_owner.getornull(p_rid));
		shadow_atlas_owner.free(p_rid);
		return true;
	} else if (environment_owner.owns(p_rid)) {
		memdelete(environment_owner.getornull(p_rid));
		environment_owner.free(p_rid);
		return true;
	} else if (light_instance_owner.owns(p_rid)) {
		memdelete(light_instance_owner.getornull(p_rid));
		light_instance_owner.free(p_rid);
		return true;
	} else if (reflection_atlas_owner.owns(p_rid)) {
		memdelete(reflection_atlas_owner.getornull(p_rid));
		reflection_atlas_owner.free(p_rid);
		return true;
	} else if (reflection_probe_instance_owner.owns(p_rid)) {
		ReflectionProbeInstance *rpi = reflection_probe_instance_owner.getornull(p_rid);
		if (rpi->cube) {
			glDeleteTextures(1, &rpi->cube);
			RasterizerStorageGLFF::track_texture_mem(rpi->mem, 0);
		}
		memdelete(rpi);
		reflection_probe_instance_owner.free(p_rid);
		return true;
	} else if (gi_probe_instance_owner.owns(p_rid)) {
		memdelete(gi_probe_instance_owner.getornull(p_rid));
		gi_probe_instance_owner.free(p_rid);
		return true;
	}
	return false;
}

void RasterizerSceneGLFF::initialize() {
	// Godot's mesh winding convention is clockwise-front (matching GLES2/
	// GLES3's own glFrontFace(GL_CW) in their initialize()), not GL's
	// default CCW -- without this, render_scene()'s GL_CULL_FACE/GL_BACK
	// setup culls the real front faces and shows back faces instead.
	glFrontFace(GL_CW);

	// godot-ports#35: real capability check, not an assumption -- see the
	// has_multitexture/has_texture_env_combine/has_texture_env_dot3
	// comment in the header for why these specific three extensions.
	const char *ext = (const char *)glGetString(GL_EXTENSIONS);
	has_multitexture = ext && strstr(ext, "GL_ARB_multitexture") != nullptr;
	has_texture_env_combine = ext && (strstr(ext, "GL_ARB_texture_env_combine") != nullptr || strstr(ext, "GL_EXT_texture_env_combine") != nullptr);
	has_texture_env_dot3 = ext && (strstr(ext, "GL_ARB_texture_env_dot3") != nullptr || strstr(ext, "GL_EXT_texture_env_dot3") != nullptr);
	has_texture_env_combine3 = ext && strstr(ext, "GL_ATI_texture_env_combine3") != nullptr;

	max_texture_units = 1;
	if (has_multitexture) {
		GLint gl_max_texture_units = 1;
		glGetIntegerv(GL_MAX_TEXTURE_UNITS, &gl_max_texture_units);
		max_texture_units = MAX(1, (int)gl_max_texture_units);
	}

	{
		const char *ver = (const char *)glGetString(GL_VERSION);
		int major = 0, minor = 0;
		if (ver) {
			sscanf(ver, "%d.%d", &major, &minor);
		}
		has_cube_map = (ext && strstr(ext, "GL_ARB_texture_cube_map") != nullptr) || major > 1 || (major == 1 && minor >= 3);
	}
	normalization_cube_tex = 0;
	reflection_probes_enabled = GLOBAL_DEF("rendering/quality/gl_fixed_function/reflection_probes", true) && has_cube_map && has_texgen_reflection_map;
	sky_reflections_enabled = GLOBAL_DEF("rendering/quality/gl_fixed_function/sky_reflections", true);
	// Shadow maps where depth textures, ARB_shadow and FBOs exist.
	shadow_maps_supported = ext && strstr(ext, "GL_ARB_depth_texture") && strstr(ext, "GL_ARB_shadow") && RasterizerStorageGLFF::fbo_supported && has_multitexture && max_texture_units >= 2;
	bool shadow_maps_setting = GLOBAL_DEF("rendering/quality/gl_fixed_function/shadow_maps", true);
	shadow_maps_enabled = shadow_maps_supported && shadow_maps_setting;
	stencil_shadows_enabled = GLOBAL_DEF("rendering/quality/gl_fixed_function/stencil_shadows", true);
	shadow_map_size = GLOBAL_DEF("rendering/quality/gl_fixed_function/shadow_map_size", 1024);
	ProjectSettings::get_singleton()->set_custom_property_info("rendering/quality/gl_fixed_function/shadow_map_size", PropertyInfo(Variant::INT, "rendering/quality/gl_fixed_function/shadow_map_size", PROPERTY_HINT_ENUM, "512:512,1024:1024,2048:2048"));
	{
		GLint max_size = 0;
		glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_size);
		int size = 512;
		while (size * 2 <= shadow_map_size) {
			size *= 2;
		}
		shadow_map_size = MIN(size, MAX(512, (int)max_size));
	}
	// Opaque mesh instances sharing a small mesh drawn as one batch.
	instance_batching_enabled = GLOBAL_DEF("rendering/quality/gl_fixed_function/instance_batching", true);
	// MultiMesh batching (instances of a small mesh built into one
	// world-space draw on the CPU) saves draw calls, which are expensive on
	// PC drivers. Where draws are cheap and vertex buffers spare the CPU the
	// vertices (the PSP's GE: ~1250 GridMap draws beat batching by 25%),
	// drawing each instance from its buffer wins. Automatic: off with vertex
	// buffers at 8 MB of video memory or less.
	int mm_batching_setting = GLOBAL_DEF("rendering/quality/gl_fixed_function/multimesh_batching", 2);
	ProjectSettings::get_singleton()->set_custom_property_info("rendering/quality/gl_fixed_function/multimesh_batching", PropertyInfo(Variant::INT, "rendering/quality/gl_fixed_function/multimesh_batching", PROPERTY_HINT_ENUM, "Off,On,Automatic"));
	if (mm_batching_setting == 2) {
		int vram_mb = RasterizerStorageGLFF::video_memory_mb;
		_mm_batching_enabled = !(RasterizerStorageGLFF::vbo_enabled && vram_mb > 0 && vram_mb <= 8);
	} else {
		_mm_batching_enabled = mm_batching_setting != 0;
	}
	print_verbose(vformat("GLFF: MultiMesh batching %s%s.", _mm_batching_enabled ? "on" : "off", mm_batching_setting == 2 ? " (automatic)" : ""));
	// Blurred, thresholded glow levels through framebuffer objects.
	glow_fbo_enabled = GLOBAL_DEF("rendering/quality/gl_fixed_function/glow_framebuffers", true);
	// Height fog costs a CPU pass over every drawn vertex while enabled.
	_fog_height_fog_setting = GLOBAL_DEF("rendering/quality/gl_fixed_function/height_fog", true);
	// Lightmaps and emission textures on extra texture units instead of
	// extra draws (emission needs ATI_texture_env_combine3).
	single_pass_combine = GLOBAL_DEF("rendering/quality/gl_fixed_function/single_pass_lightmap_emission", true) && has_multitexture && has_texture_env_combine && max_texture_units >= 2;
	normal_maps_enabled = GLOBAL_DEF("rendering/quality/gl_fixed_function/normal_maps", true) && has_multitexture && has_texture_env_combine && has_texture_env_dot3 && has_cube_map && max_texture_units >= DOT3_UNITS;
	print_verbose(vformat("GLFF: normal maps %s.", normal_maps_enabled ? "on (Dot3)" : "off"));

	// GL_REFLECTION_MAP texgen mode is core since GL 1.3, or available via
	// GL_NV_texgen_reflection on older hardware -- parse the leading
	// "major.minor" out of GL_VERSION (format is "<major>.<minor> <vendor
	// string>", e.g. "1.3 ATI-1.4.18") rather than assuming a specific
	// driver's string layout beyond that leading version token.
	has_texgen_reflection_map = ext && strstr(ext, "GL_NV_texgen_reflection") != nullptr;
	if (!has_texgen_reflection_map) {
		const char *ver = (const char *)glGetString(GL_VERSION);
		int major = 0, minor = 0;
		if (ver && sscanf(ver, "%d.%d", &major, &minor) == 2) {
			if (major > 1 || (major == 1 && minor >= 3)) {
				has_texgen_reflection_map = true;
			}
		}
	}

	// godot-ports#31: GL_SGIS_generate_mipmap gives us real driver-generated
	// mip levels from a single glCopyTexImage2D capture, which is what makes
	// a cheap fixed-function-era blur (force-sample a small mip, let normal
	// bilinear magnification do the blur) possible at all.
	has_generate_mipmap = ext && strstr(ext, "GL_SGIS_generate_mipmap") != nullptr;
}

RasterizerSceneGLFF::RasterizerSceneGLFF() {
	storage = nullptr;
	glow_capture_tex = 0;
	glow_capture_pot_w = 0;
	glow_capture_pot_h = 0;
	glow_capture_mem = 0;
}

RasterizerSceneGLFF::~RasterizerSceneGLFF() {
}
