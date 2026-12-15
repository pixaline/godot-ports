#ifndef RASTERIZER_STORAGE_GLFF_H
#define RASTERIZER_STORAGE_GLFF_H

#include "core/local_vector.h"
#include "core/os/os.h"
#include "core/rid.h"
#include "servers/visual/rasterizer.h"
#include "servers/visual/shader_language.h"

// The platform's GLES2 GL header (platform_config.h's GLES2_INCLUDE_H), as
// in drivers/gles2/shader_gles2.h. GLFF only needs the GL 1.2 entry points
// (strict-GL-1.2 floor, see proposal §2).
#include "platform_config.h"
#include GLES2_INCLUDE_H

// Not declared by GLAD (same value as core GL 1.4 GL_GENERATE_MIPMAP).
#ifndef GL_GENERATE_MIPMAP_SGIS
#define GL_GENERATE_MIPMAP_SGIS 0x8191
#endif

// Storage backend for the GLFF (OpenGL 1.2 fixed-function) rendering
// driver. Only Texture and Mesh are real: everything else here exists
// purely so RasterizerStorage's interface (pure virtual) compiles and RID
// lifecycle (create/free/get_base_type) behaves correctly for node types
// this backend doesn't render -- see godot-ports#14's proposal doc, §8.1,
// for which of these are meant to grow real behavior in a later phase
// (materials in Phase 4, lights in Phase 3, etc.) versus permanently
// stay a no-op (particles, reflection probes, GI probes -- no fixed-function
// equivalent exists for any of those).

class RasterizerCanvasGLFF;
class RasterizerSceneGLFF;

class RasterizerStorageGLFF : public RasterizerStorage {
public:
	RasterizerCanvasGLFF *canvas;
	RasterizerSceneGLFF *scene;

	static GLuint system_fbo;

	/* TEXTURE */

	struct Texture : public RID_Data {
		uint32_t width, height, depth;
		uint32_t flags;
		Image::Format format;
		VS::TextureType type;
		GLuint tex_id;
		GLenum gl_format_cache;
		GLenum gl_internal_format_cache;
		GLenum gl_type_cache;
		int data_size;
		bool active;
		String path;
		// The image while the upload is pending (see upload_pending), or
		// always with TextureConfig::keep_original (the editor). Otherwise
		// released after the upload; see texture_cpu_image().
		Ref<Image> cached_image;
		// Average colour of level 0 at upload (uncompressed formats only):
		// stands in for per-texel lookups a single texture unit can't do
		// (a metallic texture's effect on diffuse light).
		Color average = Color(1, 1, 1, 1);
		bool average_valid = false;
		// True only for the Texture render_target_create() creates to back
		// a RenderTarget. glCopyTexSubImage2D pulls straight from the
		// screen framebuffer (GL's bottom-left-origin convention) into
		// texture row 0, which is the OPPOSITE of a normally-loaded image
		// texture's row 0 (top of the image, per how Image/PNG data is
		// uploaded) -- same as every FBO-based backend's render-target
		// textures. Godot itself already compensates for this universally
		// (ViewportContainer draws with a negative-height rect, which
		// canvas_item_add_texture_rect turns into CANVAS_RECT_FLIP_V), so
		// no GLFF-specific extra flip is applied on top of that -- see the
		// CANVAS_RECT_FLIP_V handling in rasterizer_canvas_glff.cpp
		// (godot-ports#28: an earlier version added a redundant extra
		// flip here, which canceled Godot's own compensation back out and
		// rendered SubViewport-as-texture content upside down).
		bool is_render_target;
		// Bytes of GL storage this texture currently holds (padded POT
		// size x bytes per texel), for the VRAM monitors.
		uint64_t gl_mem_size;
		// Root viewport: rendered straight to the window, never captured
		// into this texture, so texture_get_data() reads the window.
		bool rt_direct_to_screen;
		// Real GL texture storage dimensions when they differ from the
		// logical width/height above. This driver (ATI/Mesa GL 1.2, no
		// GL_ARB_texture_non_power_of_two) rejects glTexImage2D outright
		// (GL_INVALID_VALUE) for non-power-of-two sizes -- originally found
		// for render targets (a 716x822 editor viewport panel, the 1280x980
		// main window, etc.) via a standalone GL repro (godot-ports#28),
		// then confirmed to apply to ordinary image textures too
		// (godot-ports#40 -- most small UI icons and imported game textures
		// are routinely non-POT; every one of them was silently failing to
		// upload at all, leaving the GL texture object never populated,
		// which this driver happens to sample back as solid opaque white).
		// Fix, universal for every Texture now (texture_allocate()/
		// texture_set_data() in rasterizer_storage_glff.cpp): allocate the
		// real GL texture at the next POT size (gl_alloc_width/height) and
		// only ever populate its top-left width x height sub-rect (via
		// glTexSubImage2D for an ordinary upload, glCopyTexSubImage2D for a
		// render target); the logical width/height stays the real
		// requested size so the rest of the engine (UI layout, aspect-
		// ratio math) sees the correct value. Sampling code must scale UVs
		// by (width/gl_alloc_width, height/gl_alloc_height) to stay within
		// the populated sub-rect -- see rasterizer_canvas_glff.cpp's
		// TYPE_RECT handling and rasterizer_scene_glff.cpp's texture-unit
		// setup. Zero means "no padding" (any texture whose size already
		// happens to be POT).
		uint32_t gl_alloc_width, gl_alloc_height;
		// Repeating or mipmapped non-POT textures (and textures above
		// GL_MAX_TEXTURE_SIZE) are not padded: the image is resized to the
		// GL storage size instead, as GLES2 does without NPOT support, so
		// wrapping and mip levels cover the whole image. UVs then need no
		// scale.
		bool gl_resized_pot;
		// Upload on first use: texture_set_data() only keeps the image
		// (cached_image) and the GL upload happens at the first
		// glff_bind_texture(), so textures GLFF never samples (normal maps,
		// roughness maps, ...) take no video memory -- they stay in system
		// memory instead, until first use. gl_storage_allocated is false
		// until GL storage exists.
		bool upload_pending;
		bool gl_storage_allocated;
		// Mip levels uploaded (1 = base only). The mipmap min filter is
		// only used when the full chain is present.
		int gl_mipmap_levels;

		// Logical pixels spanned by UV 0..1 in the GL storage.
		_ALWAYS_INLINE_ float uv_span_width() const {
			return (gl_resized_pot || gl_alloc_width == 0) ? (float)MAX(width, 1) : (float)gl_alloc_width;
		}
		_ALWAYS_INLINE_ float uv_span_height() const {
			return (gl_resized_pot || gl_alloc_height == 0) ? (float)MAX(height, 1) : (float)gl_alloc_height;
		}
		// Scale that maps logical UV 0..1 onto the populated storage.
		_ALWAYS_INLINE_ void get_uv_scale(float &r_u, float &r_v) const {
			r_u = width > 0 ? (float)width / uv_span_width() : 1.0f;
			r_v = height > 0 ? (float)height / uv_span_height() : 1.0f;
		}

		// ViewportTexture (scene/main/viewport.cpp) never samples the
		// render target's own Texture directly -- it hands out a separate,
		// otherwise-empty "proxy" Texture (its own RID, from a bare
		// texture_create()) and calls texture_set_proxy(proxy, real_rid)
		// to link them. Every consumer (ViewportContainer included, the
		// direct cause of godot-ports#28's blank editor 3D viewport) reads
		// tex_id/width/height/is_render_target/etc. from that PROXY, never
		// the real texture, so this indirection must be resolved before
		// any of those fields are used for real rendering -- same
		// established pattern as drivers/gles2's Texture::get_ptr().
		Texture *proxy;
		Set<Texture *> proxy_owners;

		Texture() {
			width = height = depth = 0;
			flags = VS::TEXTURE_FLAGS_DEFAULT;
			format = Image::FORMAT_L8;
			type = VS::TEXTURE_TYPE_2D;
			tex_id = 0;
			data_size = 0;
			active = false;
			is_render_target = false;
			gl_mem_size = 0;
			rt_direct_to_screen = false;
			gl_alloc_width = gl_alloc_height = 0;
			gl_resized_pot = false;
			gl_mipmap_levels = 1;
			upload_pending = false;
			gl_storage_allocated = false;
			proxy = nullptr;
		}

		_ALWAYS_INLINE_ Texture *get_ptr() {
			if (proxy) {
				return proxy; // Only one level of indirection -- proxies never chain.
			}
			return this;
		}

		~Texture() {
			for (Set<Texture *>::Element *E = proxy_owners.front(); E; E = E->next()) {
				E->get()->proxy = nullptr;
			}
			if (proxy) {
				proxy->proxy_owners.erase(this);
			}
		}
	};

	mutable RID_Owner<Texture> texture_owner;

	// Texture sampling settings, read in initialize().
	struct TextureConfig {
		int max_texture_size;
		bool use_fast_texture_filter; // rendering/quality/filters/use_nearest_mipmap_filter
		bool has_anisotropic; // GL_EXT_texture_filter_anisotropic
		float anisotropic_level;
		bool has_s3tc; // GL_EXT_texture_compression_s3tc + GL 1.3 glCompressedTexImage2D
		// rendering/quality/gl_fixed_function/*: texture budget and upload.
		int size_limit; // max_texture_size, 0 = GPU limit
		bool use_16bit; // 16_bit_textures, for mipmapped (3D) textures
		bool use_16bit_all; // 16_bit_textures "All": 2D and UI too (not fonts or render targets)
		bool upload_on_first_use;
		// textures_keep_original() (the editor): keep each texture's image
		// after upload. Otherwise it's released once uploaded and read back
		// from GL when needed (_texture_cpu_image()), as GLES2 does.
		bool keep_original;
		// Effective size cap.
		int max_size() const { return size_limit > 0 ? MIN(size_limit, max_texture_size) : max_texture_size; }

		TextureConfig() {
			max_texture_size = 1024; // GL 1.2 minimum is 64; set from GL in initialize()
			use_fast_texture_filter = false;
			has_anisotropic = false;
			anisotropic_level = 1.0f;
			has_s3tc = false;
			size_limit = 0;
			use_16bit = false;
			use_16bit_all = false;
			upload_on_first_use = true;
			keep_original = false;
		}
	} texture_config;

	void _texture_apply_params(Texture *p_texture);
	bool _texture_upload_compressed(Texture *p_texture, const Ref<Image> &p_image, int p_level);
	Ref<Image> _texture_fit_to_limit(const Texture *p_texture, const Ref<Image> &p_image) const;
	void _texture_upload(Texture *p_texture, const Ref<Image> &p_image, int p_level);
	Ref<Image> _texture_read_back(Texture *p_texture, bool p_logical_size = true) const;
	// The texture's level 0 at its logical size: the kept image if there is
	// one (not uploaded yet, or keep_original), else read back from GL
	// (RGBA8; resized or 16-bit storage comes back at that quality).
	// p_logical_size false: as stored, no larger than the logical size
	// (a texture cut at export or by the size limit isn't scaled back up;
	// for callers that only need a small copy, like the sky's reflections).
	Ref<Image> texture_cpu_image(Texture *p_texture, bool p_logical_size = true) const;
	static RasterizerStorageGLFF *singleton;
	// GL_ARB_texture_non_power_of_two: textures and render targets are
	// stored at their real size, no padding or resizing.
	static bool npot_supported;
	// GL 1.4 glBlendFuncSeparate.
	// GL 1.4 or EXT_fog_coord glFogCoordPointer (height fog).
	static bool fog_coord_supported;
	// glBlendEquation with GL_MIN/MAX/(REVERSE_)SUBTRACT (GL 1.4 or
	// EXT_blend_minmax + EXT_blend_subtract): glow threshold.
	static bool blend_minmax_subtract_supported;
	static bool blend_func_separate_supported;
	// GL storage size for a texture dimension: the size itself with NPOT
	// support, else the next power of two.
	static uint32_t storage_size(uint32_t p_value) {
		if (npot_supported) {
			return MAX(p_value, 1u);
		}
		uint32_t p = 1;
		while (p < p_value) {
			p <<= 1;
		}
		return p;
	}
	// Called by glff_bind_texture() for a texture with upload_pending.
	void texture_upload_pending(Texture *p_texture);

	virtual RID texture_create();
	virtual void texture_allocate(RID p_texture, int p_width, int p_height, int p_depth_3d, Image::Format p_format, VS::TextureType p_type, uint32_t p_flags = VS::TEXTURE_FLAGS_DEFAULT);
	virtual void texture_set_data(RID p_texture, const Ref<Image> &p_image, int p_level = 0);
	virtual void texture_set_data_partial(RID p_texture, const Ref<Image> &p_image, int src_x, int src_y, int src_w, int src_h, int dst_x, int dst_y, int p_dst_mip, int p_level = 0);
	virtual Ref<Image> texture_get_data(RID p_texture, int p_level = 0) const;
	virtual void texture_set_flags(RID p_texture, uint32_t p_flags);
	virtual uint32_t texture_get_flags(RID p_texture) const;
	virtual Image::Format texture_get_format(RID p_texture) const;
	virtual VS::TextureType texture_get_type(RID p_texture) const;
	virtual uint32_t texture_get_texid(RID p_texture) const;
	virtual uint32_t texture_get_width(RID p_texture) const;
	virtual uint32_t texture_get_height(RID p_texture) const;
	virtual uint32_t texture_get_depth(RID p_texture) const;
	virtual void texture_set_size_override(RID p_texture, int p_width, int p_height, int p_depth_3d);
	virtual void texture_bind(RID p_texture, uint32_t p_texture_no);
	virtual void texture_set_path(RID p_texture, const String &p_path) {
		Texture *t = texture_owner.getornull(p_texture);
		ERR_FAIL_COND(!t);
		t->path = p_path;
	}
	virtual String texture_get_path(RID p_texture) const {
		Texture *t = texture_owner.getornull(p_texture);
		ERR_FAIL_COND_V(!t, String());
		return t->path;
	}
	virtual void texture_set_shrink_all_x2_on_set_data(bool p_enable) {}
	virtual void texture_debug_usage(List<VS::TextureInfo> *r_info) {}
	virtual RID texture_create_radiance_cubemap(RID p_source, int p_resolution = -1) const { return RID(); }
	virtual void texture_set_detect_3d_callback(RID p_texture, VisualServer::TextureDetectCallback p_callback, void *p_userdata) {}
	virtual void texture_set_detect_srgb_callback(RID p_texture, VisualServer::TextureDetectCallback p_callback, void *p_userdata) {}
	virtual void texture_set_detect_normal_callback(RID p_texture, VisualServer::TextureDetectCallback p_callback, void *p_userdata) {}
	virtual void textures_keep_original(bool p_enable) { texture_config.keep_original = p_enable; }
	// NOTE: despite the (p_proxy, p_base) parameter names inherited from
	// the base VisualServer API, the real semantics (matching every other
	// backend, see drivers/gles2/rasterizer_storage_gles2.cpp) are
	// "p_texture->proxy = p_base" -- i.e. whichever RID is p_proxy here IS
	// the proxy object being configured, not the thing to fetch. Callers
	// always pass their OWN proxy RID first (see
	// scene/main/viewport.cpp:80's texture_set_proxy(proxy, vp->texture_rid)).
	virtual void texture_set_proxy(RID p_proxy, RID p_base) {
		Texture *proxy_tex = texture_owner.getornull(p_proxy);
		ERR_FAIL_COND(!proxy_tex);
		if (proxy_tex->proxy) {
			proxy_tex->proxy->proxy_owners.erase(proxy_tex);
			proxy_tex->proxy = nullptr;
		}
		if (p_base.is_valid()) {
			Texture *base_tex = texture_owner.getornull(p_base);
			ERR_FAIL_COND(!base_tex);
			ERR_FAIL_COND(base_tex == proxy_tex);
			base_tex->proxy_owners.insert(proxy_tex);
			proxy_tex->proxy = base_tex;
		}
	}
	virtual Size2 texture_size_with_proxy(RID p_texture) const { return Size2(texture_get_width(p_texture), texture_get_height(p_texture)); }
	virtual void texture_set_force_redraw_if_visible(RID p_texture, bool p_enable) {}

	/* SKY -- godot-ports#30: a panorama sky is just an ordinary textured
	   skybox, not a shader-only feature (the earlier "dropped" call
	   confused the GLES2 *implementation* -- a fullscreen shader pass
	   sampling by view-ray direction -- with the *concept*, which needs
	   no fixed-function capability at all). PanoramaSky::_update_sky()
	   (scene/resources/sky.cpp) always sends a plain 2D equirectangular
	   texture RID here regardless of the "cube_map" parameter name (a
	   legacy name from when cubemap skies also existed) -- real cubemap
	   skies were never added to this fork's supported feature set, only
	   PanoramaSky is handled. */
	struct Sky : public RID_Data {
		RID panorama;
		// Average radiance of the panorama, weighted by solid angle: the
		// sky's ambient light (RasterizerSceneGLFF::_sky_average()).
		Color average;
		RID average_of; // panorama the average was taken from
		// Cube map of the panorama for reflections
		// (RasterizerSceneGLFF::_sky_reflection_cube()).
		GLuint reflection_cube = 0;
		RID reflection_cube_of;
		int reflection_cube_levels = 0;
		uint64_t reflection_cube_mem = 0;
		// Sphere map for reflections without cube maps, regenerated
		// for the camera's orientation when it turns
		// (RasterizerSceneGLFF::_sky_reflection_sphere()).
		GLuint reflection_sphere = 0;
		RID reflection_sphere_of;
		Ref<Image> reflection_sphere_source; // small RGB copy of the panorama
		Basis reflection_sphere_basis;
		bool reflection_sphere_valid = false;
		int reflection_sphere_levels = 0;
		uint64_t reflection_sphere_mem = 0;
	};
	mutable RID_Owner<Sky> sky_owner;

	virtual RID sky_create() { return sky_owner.make_rid(memnew(Sky)); }
	virtual void sky_set_texture(RID p_sky, RID p_cube_map, int p_radiance_size) {
		Sky *s = sky_owner.getornull(p_sky);
		ERR_FAIL_COND(!s);
		s->panorama = p_cube_map;
		s->average_of = RID();
	}

	/* SHADER -- real for Phase 4 (godot-ports#24), but only as a tiny
	   render_mode-flag parser plus a handful of exact-literal body-marker
	   checks, never a real shader compiler. SpatialMaterial communicates
	   cull_mode/blend_mode/unshaded/ambient_light_disabled/specular_mode/
	   etc. exclusively by generating a real GLSL source string with a
	   leading "render_mode a,b,c;" line and calling shader_set_code() with
	   it (scene/resources/material.cpp's Material3D::_update_shader()) --
	   there is no other path (these are NOT sent via material_set_param()).
	   A few flags (FLAG_ALBEDO_FROM_VERTEX_COLOR, FLAG_USE_ALPHA_SCISSOR,
	   FEATURE_EMISSION) aren't render_mode tokens at all -- they're baked
	   directly into the generated fragment body/uniform declarations, so
	   detecting them means searching the code string for the exact,
	   deterministic literal substrings this fork's OWN generator emits
	   ("albedo_tex *= COLOR;" etc, see the Shader struct's own comment)
	   -- still not a general GLSL parse or shader compiler, and safe for
	   the same reason the render_mode scan is: this is recognizing fixed,
	   known output from code we control on both ends, not interpreting
	   arbitrary developer-authored GLSL (which #35's design explicitly
	   ruled out for ShaderMaterial, a genuinely different problem). GLFF
	   never compiles or executes any of this as real GLSL either way. */
	enum GLFFCullMode {
		GLFF_CULL_BACK,
		GLFF_CULL_FRONT,
		GLFF_CULL_DISABLED,
	};
	enum GLFFBlendMode {
		GLFF_BLEND_MIX,
		GLFF_BLEND_ADD,
		GLFF_BLEND_SUB,
		GLFF_BLEND_MUL,
	};

	struct Shader : public RID_Data {
		GLFFCullMode cull_mode;
		GLFFBlendMode blend_mode;
		bool unshaded;
		bool depth_test_disabled;
		// godot-ports#24 (Phase 4 remainder): ambient_light_disabled and
		// specular_disabled are, like unshaded/depth_test_disable above,
		// plain render_mode tokens (Material3D::_update_shader() emits
		// ",ambient_light_disabled"/one of ",specular_*"). Reused the
		// same token-scan mechanism, no new plumbing needed.
		bool ambient_light_disabled;
		bool specular_disabled;
		// albedo_from_vertex_color/use_alpha_scissor are NOT render_mode
		// tokens -- SpatialMaterial bakes them straight into the
		// generated fragment shader BODY ("albedo_tex *= COLOR;" /
		// "ALPHA_SCISSOR=alpha_scissor_threshold;"). This is still safe
		// to detect via a plain substring search: unlike a hand-authored
		// ShaderMaterial's arbitrary GLSL (which #35's design explicitly
		// refuses to parse, no semantic anchor), this is OUR OWN
		// deterministic first-party generator's fixed, known output on
		// this exact fork -- there's nothing "arbitrary" being
		// interpreted, just recognizing two exact literal strings this
		// codebase's own code generator can produce.
		bool albedo_from_vertex_color;
		// Shader writes ALPHA from COLOR.a (e.g. the editor grid), so the
		// vertex colour alpha must be blended even when albedo.a is 1.
		bool alpha_from_vertex_color;
		// SpatialMaterial "UV1 Triplanar" (+ "world_vertex_coords" for
		// World Triplanar). Drawn as hard triplanar, see
		// RasterizerSceneGLFF::_build_triplanar_uvs().
		bool uv1_triplanar;
		bool world_vertex_coords;
		bool use_alpha_scissor;
		bool emission_enabled;
		// godot-ports#45: billboard_mode is the SAME "baked into the
		// generated vertex-shader BODY" category as
		// albedo_from_vertex_color/use_alpha_scissor above, not a
		// render_mode token -- Material3D::_update_shader() emits a real
		// MODELVIEW_MATRIX-overwrite statement per mode (see
		// scene/resources/material.cpp's own billboard_mode switch), a
		// genuine per-frame camera-relative vertex-shader computation
		// GLFF (no vertex shader stage at all) can never execute. Detected
		// via the same exact-literal-substring technique, each mode's own
		// distinguishing fragment of that fork's deterministic generated
		// code. GLFF's own real substitute (a CPU-computed equivalent
		// MODELVIEW_MATRIX, applied per-instance at draw time) is
		// _billboard_transform() in rasterizer_scene_glff.cpp, used by the
		// mesh, relight and MultiMesh paths.
		enum BillboardMode {
			BILLBOARD_DISABLED,
			BILLBOARD_ENABLED,
			BILLBOARD_FIXED_Y,
			BILLBOARD_PARTICLES,
		};
		BillboardMode billboard_mode;
		// SpatialMaterial "Billboard Keep Scale" and "Fixed Size", also
		// baked into the generated vertex code. Applied on the CPU by
		// RasterizerSceneGLFF's _billboard_transform().
		bool billboard_keep_scale;
		bool fixed_size;
		// render_mode depth_draw_*.
		enum DepthDrawMode {
			DEPTH_DRAW_OPAQUE,
			DEPTH_DRAW_ALWAYS,
			DEPTH_DRAW_NEVER,
			DEPTH_DRAW_ALPHA_PREPASS,
		};
		DepthDrawMode depth_draw_mode;
		// render_mode shadows_disabled: not darkened by the stencil shadow.
		bool shadows_disabled;
		// SpatialMaterial Distance Fade "Pixel Alpha", applied per object
		// (dither modes generate no code on low-end renderers, GLES2 included).
		bool distance_fade_alpha;
		// SpatialMaterial Grow ("VERTEX+=NORMAL*grow;"), applied on the CPU.
		bool grow_enabled;
		// SpatialMaterial emission texture (drawn as an additive pass),
		// its operator (Multiply instead of Add) and "On UV2".
		bool emission_texture;
		bool emission_op_mul;
		bool emission_on_uv2;
		// SpatialMaterial Transparent (writes ALPHA, no alpha scissor):
		// blended in the translucent pass whatever the albedo alpha, as
		// Godot puts every ALPHA-writing material there.
		bool alpha_blend;
		// SpatialMaterial normal map (drawn with Dot3, see
		// RasterizerSceneGLFF::_setup_dot3_units()).
		bool normal_map;
		// Canvas render_mode blend_premul_alpha.
		bool blend_premul_alpha;
		String code;
		// Uniform declarations, parsed with the engine's ShaderLanguage
		// only so ShaderMaterial can list/get/set its params. Never used
		// for rendering.
		Map<StringName, ShaderLanguage::ShaderNode::Uniform> uniforms;

		Shader() {
			reset_flags();
		}
		// Flags back to defaults before parsing new code.
		void reset_flags() {
			cull_mode = GLFF_CULL_BACK;
			blend_mode = GLFF_BLEND_MIX;
			unshaded = false;
			depth_test_disabled = false;
			ambient_light_disabled = false;
			specular_disabled = false;
			albedo_from_vertex_color = false;
			alpha_from_vertex_color = false;
			uv1_triplanar = false;
			world_vertex_coords = false;
			use_alpha_scissor = false;
			emission_enabled = false;
			billboard_mode = BILLBOARD_DISABLED;
			billboard_keep_scale = false;
			fixed_size = false;
			depth_draw_mode = DEPTH_DRAW_OPAQUE;
			shadows_disabled = false;
			distance_fade_alpha = false;
			grow_enabled = false;
			emission_texture = false;
			emission_op_mul = false;
			emission_on_uv2 = false;
			alpha_blend = false;
			normal_map = false;
			blend_premul_alpha = false;
		}
	};
	mutable RID_Owner<Shader> shader_owner;

	virtual RID shader_create() {
		Shader *s = memnew(Shader);
		return shader_owner.make_rid(s);
	}
	virtual void shader_set_code(RID p_shader, const String &p_code) {
		Shader *s = shader_owner.getornull(p_shader);
		ERR_FAIL_COND(!s);
		s->code = p_code;
		s->reset_flags();
		_shader_parse_uniforms(s);

		// Pull out just the "render_mode a,b,c;" line's token list --
		// everything else in p_code (uniform decls, vertex()/fragment()
		// function bodies) is real GLSL this backend never compiles.
		// No render_mode line: no tokens, but the body markers below still
		// apply (hand-written shaders).
		int rm_pos = p_code.find("render_mode");
		String tokens;
		if (rm_pos != -1) {
			int semi_pos = p_code.find(";", rm_pos);
			tokens = semi_pos == -1 ? p_code.substr(rm_pos + 11) : p_code.substr(rm_pos + 11, semi_pos - (rm_pos + 11));
		}

		if (tokens.find("cull_front") != -1) {
			s->cull_mode = GLFF_CULL_FRONT;
		} else if (tokens.find("cull_disabled") != -1) {
			s->cull_mode = GLFF_CULL_DISABLED;
		} else {
			s->cull_mode = GLFF_CULL_BACK;
		}

		if (tokens.find("blend_add") != -1) {
			s->blend_mode = GLFF_BLEND_ADD;
		} else if (tokens.find("blend_sub") != -1) {
			s->blend_mode = GLFF_BLEND_SUB;
		} else if (tokens.find("blend_mul") != -1) {
			s->blend_mode = GLFF_BLEND_MUL;
		} else {
			s->blend_mode = GLFF_BLEND_MIX;
		}

		s->unshaded = tokens.find("unshaded") != -1;
		s->blend_premul_alpha = tokens.find("blend_premul_alpha") != -1;
		s->depth_test_disabled = tokens.find("depth_test_disable") != -1;
		s->ambient_light_disabled = tokens.find("ambient_light_disabled") != -1;
		s->specular_disabled = tokens.find("specular_disabled") != -1;
		s->shadows_disabled = tokens.find("shadows_disabled") != -1;
		if (tokens.find("depth_draw_always") != -1) {
			s->depth_draw_mode = Shader::DEPTH_DRAW_ALWAYS;
		} else if (tokens.find("depth_draw_never") != -1) {
			s->depth_draw_mode = Shader::DEPTH_DRAW_NEVER;
		} else if (tokens.find("depth_draw_alpha_prepass") != -1) {
			s->depth_draw_mode = Shader::DEPTH_DRAW_ALPHA_PREPASS;
		} else {
			s->depth_draw_mode = Shader::DEPTH_DRAW_OPAQUE;
		}

		// Body-marker detection (see the Shader struct comment above) --
		// deliberately exact, whole-fragment substrings from this fork's
		// own Material3D::_update_shader(), not a general GLSL parse.
		// "ALBEDO = COLOR" covers hand-written vertex-colour shaders such
		// as the 3D editor grid (spatial_editor_plugin.cpp).
		s->albedo_from_vertex_color = p_code.find("albedo_tex *= COLOR;") != -1 || p_code.find("ALBEDO = COLOR") != -1;
		s->alpha_from_vertex_color = p_code.find("ALPHA = COLOR.a") != -1;
		s->uv1_triplanar = p_code.find("uv1_triplanar_pos = VERTEX * uv1_scale + uv1_offset;") != -1;
		s->world_vertex_coords = tokens.find("world_vertex_coords") != -1;
		s->use_alpha_scissor = p_code.find("ALPHA_SCISSOR=alpha_scissor_threshold;") != -1;
		s->emission_enabled = p_code.find("uniform vec4 emission : hint_color;") != -1;
		s->grow_enabled = p_code.find("VERTEX+=NORMAL*grow;") != -1;
		s->emission_texture = p_code.find("uniform sampler2D texture_emission") != -1;
		s->normal_map = p_code.find("NORMALMAP = texture(texture_normal,base_uv).rgb;") != -1;
		s->alpha_blend = !s->use_alpha_scissor && p_code.find("ALPHA = albedo.a * albedo_tex.a;") != -1;
		s->emission_op_mul = p_code.find("EMISSION = (emission.rgb*emission_tex)*emission_energy;") != -1;
		s->emission_on_uv2 = p_code.find("emission_tex = texture(texture_emission,base_uv2)") != -1 || p_code.find("emission_tex = triplanar_texture(texture_emission,uv2_power_normal") != -1;
		s->distance_fade_alpha = p_code.find("ALPHA *= clamp(smoothstep(distance_fade_min, distance_fade_max, length(VERTEX)), 0.0, 1.0);") != -1;

		// godot-ports#45: billboard_mode, same body-marker technique --
		// each mode's own real, distinguishing generated-code fragment
		// (see Shader::BillboardMode's own comment above).
		if (p_code.find("mat_world = mat4(normalize(CAMERA_MATRIX[0])*length(WORLD_MATRIX[0])") != -1) {
			s->billboard_mode = Shader::BILLBOARD_PARTICLES;
		} else if (p_code.find("normalize(cross(vec3(0.0, 1.0, 0.0), CAMERA_MATRIX[2].xyz))") != -1) {
			s->billboard_mode = Shader::BILLBOARD_FIXED_Y;
		} else if (p_code.find("MODELVIEW_MATRIX = INV_CAMERA_MATRIX * mat4(CAMERA_MATRIX[0],CAMERA_MATRIX[1],CAMERA_MATRIX[2],WORLD_MATRIX[3]);") != -1) {
			s->billboard_mode = Shader::BILLBOARD_ENABLED;
		} else {
			s->billboard_mode = Shader::BILLBOARD_DISABLED;
		}
		s->billboard_keep_scale = p_code.find("MODELVIEW_MATRIX = MODELVIEW_MATRIX * mat4(vec4(length(WORLD_MATRIX[0].xyz), 0.0, 0.0, 0.0)") != -1;
		s->fixed_size = p_code.find("float sc = -(MODELVIEW_MATRIX)[3].z;") != -1;
	}
	virtual String shader_get_code(RID p_shader) const {
		Shader *s = shader_owner.getornull(p_shader);
		ERR_FAIL_COND_V(!s, String());
		return s->code;
	}
	void _shader_parse_uniforms(Shader *p_shader);
	virtual void shader_get_param_list(RID p_shader, List<PropertyInfo> *p_param_list) const;
	virtual void shader_set_default_texture_param(RID p_shader, const StringName &p_name, RID p_texture) {}
	virtual RID shader_get_default_texture_param(RID p_shader, const StringName &p_name) const { return RID(); }
	virtual void shader_add_custom_define(RID p_shader, const String &p_define) {}
	virtual void shader_get_custom_defines(RID p_shader, Vector<String> *p_defines) const {}
	virtual void shader_remove_custom_define(RID p_shader, const String &p_define) {}
	virtual void set_shader_async_hidden_forbidden(bool p_forbidden) {}
	virtual bool is_shader_async_hidden_forbidden() { return false; }

	/* MATERIAL -- Phase 4 (godot-ports#24) real for albedo color/texture
	   (Phase 3), cull_mode/blend_mode/unshaded/depth_test_disabled/
	   ambient_light_disabled/specular_disabled (parsed off the linked
	   Shader's render_mode line, see above), emission/emission_energy/
	   specular/roughness/alpha_scissor_threshold (real material_set_param()
	   values, gated by the Shader's emission_enabled/use_alpha_scissor
	   body-marker bools), and FLAG_ALBEDO_FROM_VERTEX_COLOR (also a
	   Shader body-marker bool, applied in render_scene() via
	   GL_COLOR_MATERIAL). Godot-ports#17's remaining mapping-table rows
	   (PBR textures beyond flat albedo, non-Lambert diffuse modes,
	   non-Blinn/Phong specular modes, point-size billboarding, dithering)
	   are confirmed-drop rows per #17/#24's own scoping, not gaps --
	   they degrade to this same flat-albedo/no-special-state behavior,
	   which is the documented fallback for all of those. */
	// Real fixed-function texture-unit combiner state for a
	// FixedFunctionMaterial (godot-ports#35) -- driven entirely by
	// material_set_param()'s "ff_*" well-known names below, since this
	// material type never has a Shader at all (no GLSL, nothing to parse
	// a render_mode line out of). env_mode/combine_func/texgen_mode mirror
	// FixedFunctionMaterial::EnvMode/CombineFunc/TexgenMode numerically
	// (both start at 0 with the same ordering) so the raw int can be used
	// directly without a translation table. FF_TEXTURE_UNIT_MAX (4) is a
	// fixed authoring-surface ceiling, not a live GL_MAX_TEXTURE_UNITS
	// query -- how many of these units are actually usable/exposed in the
	// Inspector for a given asset is instead driven by the project's
	// target-GPU tier setting (rendering/quality/gl_fixed_function/target_gpu),
	// consistent with this project's decision to gate capability off a
	// declared target rather than the editing machine's own GPU (see
	// FixedFunctionMaterial::_validate_property()). render_scene() still
	// double-checks against real detected hardware capability
	// (has_multitexture/has_texture_env_combine/has_texture_env_dot3/
	// has_texgen_reflection_map) before ever issuing a GL call for a unit
	// beyond what's actually present, regardless of the declared tier.
	static const int FF_TEXTURE_UNIT_MAX = 4;
	struct Material : public RID_Data {
		Color albedo;
		RID albedo_texture;
		RID shader;

		// godot-ports#24 (Phase 4 remainder): real SpatialMaterial params
		// beyond albedo/albedo_texture, sent via material_set_param()
		// under the exact string keys Material3D itself uses (confirmed
		// by reading scene/resources/material.cpp's ShaderNames setup --
		// "emission"/"emission_energy"/"specular"/"roughness"/
		// "alpha_scissor_threshold"). Whether each is actually USED for a
		// given surface is gated by the linked Shader's render_mode-
		// derived bools below (emission_enabled/specular_disabled/
		// use_alpha_scissor) -- e.g. emission is always stored but only
		// applied when FEATURE_EMISSION was on. Defaults mirror
		// SpatialMaterial's own real defaults.
		Color emission;
		float emission_energy;
		float specular;
		float roughness;
		float alpha_scissor_threshold;

		// True only for a FixedFunctionMaterial (set via the "ff_active"
		// param, always sent once by its constructor) -- when true,
		// render_scene() drives real per-unit glTexEnvi/GL_COMBINE/
		// GL_DOT3_RGB/glTexGeni state from ff_tex/ff_env_mode/
		// ff_combine_func/ff_texgen_mode instead of the single-albedo-
		// texture SpatialMaterial path, and reads cull/blend/unshaded/
		// depth-test from ff_cull_mode/ff_blend_mode/ff_unshaded/
		// ff_depth_test_disabled directly (there's no Shader/render_mode
		// string to parse those from here).
		bool ff_active;
		RID ff_tex[FF_TEXTURE_UNIT_MAX];
		int ff_env_mode[FF_TEXTURE_UNIT_MAX];
		int ff_combine_func[FF_TEXTURE_UNIT_MAX];
		int ff_texgen_mode[FF_TEXTURE_UNIT_MAX];
		GLFFCullMode ff_cull_mode;
		GLFFBlendMode ff_blend_mode;
		bool ff_unshaded;
		bool ff_depth_test_disabled;

		// godot-ports#25: the one baked/static light direction a
		// COMBINE_DOT3 unit dots its normal-map texel against, in the
		// mesh's own object space (an authoring-time constant, not a real
		// Light node's runtime-changeable direction -- see the issue's
		// "Option B" scoping and render_scene()'s _ff_setup_texture_unit()
		// call for how this becomes a GL_CONSTANT texture-env color).
		Vector3 ff_dot3_light_direction;
		// godot-ports#38: when true, render_scene() substitutes the
		// scene's real primary DirectionalLight direction (converted to
		// this instance's object space, recomputed every frame) for
		// ff_dot3_light_direction above -- the dynamic upgrade to #25's
		// static-only spike. Falls back to the static value when the
		// scene has no directional light.
		bool ff_dot3_dynamic_light;

		// godot-ports#45 (gizmo-handle point-size follow-up): real
		// SpatialMaterial "point_size" param (Material3D::set_point_size(),
		// sent via material_set_param() under the exact key
		// scene/resources/material.cpp's ShaderNames uses -- confirmed by
		// reading it directly). Editor gizmo handle markers
		// (editor/plugins/spatial_editor_plugin.cpp's own
		// FLAG_USE_POINT_SIZE handle_material) are real
		// VS::PRIMITIVE_POINTS geometry -- already correctly mapped to
		// GL_POINTS by this backend's own _primitive_to_gl(), a real core
		// GL 1.0 primitive type needing no billboard trick at all (a
		// point sprite is inherently always screen-facing) -- but nothing
		// in this backend ever called glPointSize(), so every point
		// primitive rendered at OpenGL's own default (1px) regardless of
		// this value. Applied in render_scene()'s main draw loop,
		// immediately before any PRIMITIVE_POINTS draw call.
		float point_size;
		// SpatialMaterial line_width (material_set_line_width()), for
		// line primitives.
		float line_width;
		// Material::next_pass: drawn again over the same geometry.
		RID next_pass;

		// Every param as set, so material_get_param() round-trips like
		// GLES2 (ShaderMaterial get/set_shader_param, shader_param/*).
		Map<StringName, Variant> params;

		Material() {
			albedo = Color(1, 1, 1, 1);
			emission = Color(0, 0, 0, 1);
			emission_energy = 1.0;
			specular = 0.5;
			roughness = 1.0;
			alpha_scissor_threshold = 0.5;
			point_size = 1.0;
			line_width = 1.0;
			ff_active = false;
			for (int i = 0; i < FF_TEXTURE_UNIT_MAX; i++) {
				ff_env_mode[i] = 0;
				ff_combine_func[i] = 0;
				ff_texgen_mode[i] = 0;
			}
			ff_cull_mode = GLFF_CULL_BACK;
			ff_blend_mode = GLFF_BLEND_MIX;
			ff_unshaded = false;
			ff_depth_test_disabled = false;
			ff_dot3_light_direction = Vector3(0, 0, 1);
			ff_dot3_dynamic_light = false;
		}
	};
	mutable RID_Owner<Material> material_owner;

	virtual RID material_create() {
		Material *m = memnew(Material);
		return material_owner.make_rid(m);
	}
	virtual void material_set_render_priority(RID p_material, int priority) {}
	virtual void material_set_shader(RID p_shader_material, RID p_shader) {
		Material *m = material_owner.getornull(p_shader_material);
		ERR_FAIL_COND(!m);
		m->shader = p_shader;
	}
	virtual RID material_get_shader(RID p_shader_material) const {
		Material *m = material_owner.getornull(p_shader_material);
		ERR_FAIL_COND_V(!m, RID());
		return m->shader;
	}
	virtual void material_set_param(RID p_material, const StringName &p_param, const Variant &p_value) {
		Material *m = material_owner.getornull(p_material);
		ERR_FAIL_COND(!m);
		if (p_value.get_type() == Variant::NIL) {
			m->params.erase(p_param);
		} else {
			m->params[p_param] = p_value;
		}
		if (p_param == StringName("albedo")) {
			m->albedo = p_value;
		} else if (p_param == StringName("texture_albedo")) {
			m->albedo_texture = p_value;
		} else if (p_param == StringName("emission")) {
			m->emission = p_value;
		} else if (p_param == StringName("emission_energy")) {
			m->emission_energy = p_value;
		} else if (p_param == StringName("specular")) {
			m->specular = p_value;
		} else if (p_param == StringName("roughness")) {
			m->roughness = p_value;
		} else if (p_param == StringName("alpha_scissor_threshold")) {
			m->alpha_scissor_threshold = p_value;
		} else if (p_param == StringName("point_size")) {
			m->point_size = p_value;
		} else if (p_param == StringName("ff_active")) {
			m->ff_active = p_value;
		} else if (p_param == StringName("ff_cull_mode")) {
			m->ff_cull_mode = (GLFFCullMode)(int)p_value;
		} else if (p_param == StringName("ff_blend_mode")) {
			m->ff_blend_mode = (GLFFBlendMode)(int)p_value;
		} else if (p_param == StringName("ff_unshaded")) {
			m->ff_unshaded = p_value;
		} else if (p_param == StringName("ff_depth_test_disabled")) {
			m->ff_depth_test_disabled = p_value;
		} else if (p_param == StringName("ff_dot3_light_direction")) {
			m->ff_dot3_light_direction = p_value;
		} else if (p_param == StringName("ff_dot3_dynamic_light")) {
			m->ff_dot3_dynamic_light = p_value;
		} else {
			// Per-texture-unit params ("ff_tex0".."ff_tex3", etc.) --
			// parsed by prefix + trailing unit index instead of one
			// explicit branch per unit per property, since
			// FF_TEXTURE_UNIT_MAX properties would otherwise mean 4
			// near-identical branches per property.
			String param_str = String(p_param);
			auto parse_unit_suffix = [&](const char *p_prefix) -> int {
				String prefix(p_prefix);
				if (!param_str.begins_with(prefix)) {
					return -1;
				}
				String suffix = param_str.substr(prefix.length(), param_str.length() - prefix.length());
				if (!suffix.is_valid_integer()) {
					return -1;
				}
				int idx = suffix.to_int();
				if (idx < 0 || idx >= FF_TEXTURE_UNIT_MAX) {
					return -1;
				}
				return idx;
			};
			int idx;
			if ((idx = parse_unit_suffix("ff_tex")) >= 0) {
				m->ff_tex[idx] = p_value;
			} else if ((idx = parse_unit_suffix("ff_env_mode")) >= 0) {
				m->ff_env_mode[idx] = p_value;
			} else if ((idx = parse_unit_suffix("ff_combine_func")) >= 0) {
				m->ff_combine_func[idx] = p_value;
			} else if ((idx = parse_unit_suffix("ff_texgen_mode")) >= 0) {
				m->ff_texgen_mode[idx] = p_value;
			}
		}
	}
	virtual Variant material_get_param(RID p_material, const StringName &p_param) const {
		const Material *m = material_owner.getornull(p_material);
		ERR_FAIL_COND_V(!m, Variant());
		const Map<StringName, Variant>::Element *E = m->params.find(p_param);
		if (E) {
			return E->get();
		}
		return material_get_param_default(p_material, p_param);
	}
	virtual Variant material_get_param_default(RID p_material, const StringName &p_param) const {
		const Material *m = material_owner.getornull(p_material);
		ERR_FAIL_COND_V(!m, Variant());
		const Shader *s = shader_owner.getornull(m->shader);
		if (s) {
			const Map<StringName, ShaderLanguage::ShaderNode::Uniform>::Element *E = s->uniforms.find(p_param);
			if (E) {
				return ShaderLanguage::constant_value_to_variant(E->get().default_value, E->get().type, E->get().hint);
			}
		}
		return Variant();
	}
	virtual void material_set_line_width(RID p_material, float p_width) {
		Material *m = material_owner.getornull(p_material);
		ERR_FAIL_COND(!m);
		m->line_width = p_width;
	}
	virtual void material_set_next_pass(RID p_material, RID p_next_material) {
		Material *m = material_owner.getornull(p_material);
		ERR_FAIL_COND(!m);
		m->next_pass = p_next_material;
	}
	virtual bool material_is_animated(RID p_material) { return false; }
	virtual bool material_casts_shadows(RID p_material) { return false; }
	virtual void material_add_instance_owner(RID p_material, RasterizerScene::InstanceBase *p_instance) {}
	virtual void material_remove_instance_owner(RID p_material, RasterizerScene::InstanceBase *p_instance) {}

	/* MESH -- real for Phase 1: client-side arrays only (no VBOs, see
	   proposal §2 -- strict GL 1.2, no ARB_vertex_buffer_object assumed) */

	struct Surface {
		uint32_t format;
		VS::PrimitiveType primitive;
		PoolVector<uint8_t> array;
		int vertex_count;
		PoolVector<uint8_t> index_array;
		int index_count;
		AABB aabb;
		Vector<PoolVector<uint8_t>> blend_shapes;
		Vector<AABB> bone_aabbs;
		RID material;

		// Phase 3: decoded once at mesh_add_surface() time (and re-decoded
		// on mesh_surface_update_region(), see _decode_surface_arrays() and
		// godot-ports#22's decode-on-update fix) into plain, uncompressed
		// CPU-side arrays -- fixed-function glVertexPointer/glNormalPointer/
		// glColorPointer/glTexCoordPointer can't consume the packed/
		// compressed formats a shader-based glVertexAttribPointer pipeline
		// can (half-float, octahedral-compressed normals, byte colors --
		// see VisualServer::mesh_surface_make_offsets_from_format for the
		// authoritative wire layout this decode mirrors). UV2 is decoded
		// too, for godot-ports#23's baked-lightmap modulation pass; tangent,
		// bones, and weights are still deliberately not decoded (no
		// normal-mapping in this backend, and skinning bypasses this path
		// entirely via CPU pre-skinning -- see godot-ports#22).
		PoolVector<Vector3> vertices;
		PoolVector<Vector3> normals;
		// RGBA8 (bytes r, g, b, a in memory order): fixed-function colour
		// is clamped to 0..1 anyway, and Godot stores it as bytes by
		// default (ARRAY_COMPRESS_COLOR).
		PoolVector<uint32_t> colors;
		PoolVector<Vector2> uvs;
		PoolVector<Vector2> uv2;
		// Tangent frame for normal maps (RasterizerSceneGLFF's Dot3 path),
		// decoded only when a normal-mapped draw first needs it
		// (surface_ensure_tangents()): tangent and its sign (tangent.w);
		// the bitangent is cross(normal, tangent) * sign.
		Vector<Vector3> tangents;
		Vector<float> tangent_signs;
		bool has_tangents = false; // in the surface format
		bool tangents_decoded = false;

		// Blend shapes, decoded once (same layout as the surface array):
		// positions and normals per shape (tangents aren't blended; the
		// bitangent follows the blended normal). With shapes, the decoded
		// arrays above hold the blend of the current weights and the
		// unblended data is kept in blend_base_*.
		Vector<Vector<Vector3>> blend_vertices;
		Vector<Vector<Vector3>> blend_normals;
		PoolVector<Vector3> blend_base_vertices;
		PoolVector<Vector3> blend_base_normals;
		bool blend_applied = false;
		// Per-vertex light vector in tangent space for the normal map
		// (Dot3) pass, cached for one object-space light direction.
		Vector<Vector3> dot3_light;
		Vector3 dot3_light_dir;
		float dot3_normal_scale = 0.0f;
		bool dot3_light_valid = false;

		// Vertex buffer copy of the decoded arrays (one buffer, one section
		// per attribute) and an index buffer, uploaded at the first draw
		// after a change (surface_ensure_vbo()). Surfaces whose data keeps
		// changing (software skinning, animated Sprite3D) go back to client
		// arrays for good.
		GLuint vbo = 0;
		GLuint ibo = 0;
		uint32_t vbo_offset[5] = { 0, 0, 0, 0, 0 }; // GLFFArray
		uint32_t vbo_stride[5] = { 0, 0, 0, 0, 0 }; // GLFFArray; 0: tightly packed
		bool vbo_dirty = true;
		bool vbo_disabled = false;
		int vbo_uploads = 0;
		uint64_t vbo_mem = 0;
		// colors × material albedo, rebuilt when the albedo changes
		// (Godot multiplies vertex colour into albedo; GL_COLOR_MATERIAL
		// and unlit colour arrays would replace it).
		Vector<uint32_t> colors_tinted; // RGBA8, as colors
		Color colors_tint;
		bool colors_tint_valid = false;
		// vertices + normals * grow (SpatialMaterial Grow), rebuilt when the
		// amount or vertex data changes.
		Vector<Vector3> vertices_grown;
		float vertices_grow_amount = 0.0f;
		bool vertices_grown_valid = false;
		bool has_normals = false;
		bool has_colors = false;
		bool has_uvs = false;
		bool has_uv2 = false;

		// godot-ports#26 perf fix: mesh-topology-only (light-independent)
		// silhouette-edge adjacency, built once per surface and reused by
		// every instance/every frame that casts a shadow with this surface,
		// instead of being rebuilt from scratch (a fresh Map<uint64_t,
		// Vector<int>> plus heap-allocated owner lists) every single frame
		// for every shadow-casting instance -- see
		// _build_shadow_volume_triangles() in rasterizer_scene_glff.cpp.
		// Only the per-triangle light-facing test still has to happen every
		// frame (it genuinely depends on the light direction); the edge
		// adjacency itself never changes unless the underlying vertex/index
		// data does (invalidated in _decode_surface_arrays()).
		struct ShadowEdge {
			int va, vb;
			Vector<int> owner_tris;
		};
		Vector<int> shadow_tri_indices; // flattened, tri_count * 3
		Vector<ShadowEdge> shadow_edges;
		Vector<int> shadow_tri_edges; // flattened, tri_count * 3 -- shadow_tri_edges[t*3+e] indexes shadow_edges for triangle t's e'th edge, so the per-frame pass never has to re-key/re-search
		bool shadow_topology_built = false;

		// godot-ports#48: each triangle's raw (unnormalized) object-space
		// geometric normal, cached ONCE here instead of being recomputed
		// (a cross product) every single frame in
		// _build_shadow_volume_triangles() for every triangle. Only the
		// DOT against the current light direction is genuinely per-frame
		// (the light direction changes frame to frame as a rotating
		// caster's object-space transform changes) -- the normal itself
		// is pure geometry, invariant across every frame this topology
		// stays valid. Cuts the per-frame light-facing test from "3
		// indexed vertex reads + 2 subtracts + 6 multiplies + 3 subtracts
		// (cross) + 3 multiplies + 2 adds (dot)" down to just "1 cached-
		// normal read + 3 multiplies + 2 adds (dot)" -- measured ~35%
		// faster on real hardware. Built alongside the rest of the
		// topology cache above and invalidated at the exact same point
		// (shadow_topology_built = false in _decode_surface_arrays()), so
		// it can never go stale relative to the mesh data -- including
		// for a CPU-skinned/animated caster, whose vertex data (and
		// therefore this whole cache, topology included) gets rebuilt
		// from scratch every frame the skeleton pose changes; see
		// godot-ports#48's own notes for the follow-up this surfaced
		// (that per-frame full-topology-rebuild cost for real skeletal
		// casters is a separate and likely much larger cost this pass
		// didn't chase).
		Vector<float> shadow_tri_normal_x;
		Vector<float> shadow_tri_normal_y;
		Vector<float> shadow_tri_normal_z;
		// godot-ports#53: |shadow_tri_normal_{x,y,z}| per triangle, cached
		// once here so the temporal-coherence per-frame check never needs
		// to compute a sqrt of its own -- see rasterizer_scene_glff.cpp's
		// build-site comment.
		Vector<float> shadow_tri_normal_len;

		// godot-ports#48 phase 2: flattened, O(1)-indexable copy of each
		// edge's owner triangles, parallel arrays sized edge_count.
		// shadow_edges[ei].owner_tris is a SEPARATE heap-allocated
		// Vector<int> per edge -- for the overwhelmingly common case (an
		// edge shared by exactly 2 triangles, or a boundary edge with 1),
		// that's an extra pointer hop into a scattered, individually-
		// allocated buffer for every single edge visited, every frame.
		// These arrays put the same information directly at
		// shadow_edge_owner0/1[ei] instead. Values: owner0 is always
		// valid; owner1 is the second owner, -1 for a boundary edge (only
		// 1 owner -- owner0 alone is the whole answer), or -2 for the
		// rare non-manifold case (3+ owners) where the fast path can't
		// represent it and the caller falls back to the full
		// shadow_edges[ei].owner_tris scan (kept around for exactly this
		// fallback, not removed).
		Vector<int> shadow_edge_owner0;
		Vector<int> shadow_edge_owner1;

		// godot-ports#49: flat 6-bucket normal-cone bounding hierarchy, used
		// only when an instance selects
		// VS::SHADOW_SILHOUETTE_ALGORITHM_NORMAL_CONE. Built lazily (only if
		// actually requested -- most content stays on the default FULL
		// algorithm and never pays this) alongside the rest of the topology
		// cache, invalidated the same way (shadow_topology_built = false in
		// _decode_surface_arrays() also resets shadow_cluster_built).
		//
		// Triangles are bucket-sorted by which of 6 cube-face directions
		// their cached normal (shadow_tri_normal_x/y/z) is closest to, so
		// all of one cluster's triangle ids sit in one contiguous range of
		// shadow_cluster_tri_order -- shadow_cluster_tri_start[c]/
		// shadow_cluster_tri_count[c] index directly into it, no per-cluster
		// heap allocation. shadow_cluster_dir[c] is that cluster's
		// representative unit direction; shadow_cluster_sin_alpha[c] is
		// sin(alpha) where alpha is the widest angle between shadow_cluster_dir[c]
		// and any triangle normal actually assigned to it -- the margin that
		// makes a whole-cluster "definitely lit"/"definitely dark" verdict
		// provably correct (not just a plausible average), see
		// _build_shadow_volume_triangles()'s use of it for the exact test.
		bool shadow_cluster_built = false;
		Vector<int> shadow_cluster_tri_order; // permutation of triangle ids, grouped contiguously by cluster
		int shadow_cluster_tri_start[6] = { 0, 0, 0, 0, 0, 0 };
		int shadow_cluster_tri_count[6] = { 0, 0, 0, 0, 0, 0 };
		Vector3 shadow_cluster_dir[6];
		float shadow_cluster_sin_alpha[6] = { 0, 0, 0, 0, 0, 0 };

		// godot-ports#50: ring-level coarse cull for SphereMesh/CylinderMesh
		// content, built lazily and only when an instance both selects
		// RING_SEGMENT and has real ring/radial-segment counts pushed down
		// from scene/3d/mesh_instance.cpp (see rasterizer.h's InstanceBase
		// field comment) -- keyed on that (radial_segments, rings) pair so a
		// mismatched re-request (misconfigured content) rebuilds instead of
		// silently reusing a stale/wrong ring layout.
		//
		// Godot's own SphereMesh/CylinderMesh generator (scene/resources/
		// primitive_meshes.cpp, create_mesh_array()) emits ALL side
		// triangles first, ring-major (ring 0's radial_segments*2
		// triangles, then ring 1's, ...), always around the mesh's local
		// +Y axis with each ring's vertex normals sharing one fixed
		// angle-from-Y (only their azimuth around Y varies within a ring)
		// -- read directly from that source, not guessed. shadow_ring_count
		// == rings+1 side rings; CylinderMesh's optional top/bottom cap fan
		// triangles (appended after the side triangles when top/bottom
		// radius > 0) fall into one synthetic trailing "ring" that always
		// takes the per-triangle fallback path -- small (radial_segments
		// triangles each) and not worth special-casing.
		bool shadow_ring_built = false;
		int shadow_ring_built_for_radial_segments = 0;
		int shadow_ring_built_for_rings = 0;
		int shadow_ring_actual_count = 0; // side rings + 1 trailing catch-all for any leftover (cap) triangles
		Vector<int> shadow_ring_tri_start;
		Vector<int> shadow_ring_tri_count;
		// Per ring: min/max of (unnormalized-normal).y / |unnormalized-normal|
		// among that ring's real triangle face normals -- i.e. the actual
		// (not assumed-exact) angular spread from +Y this ring's geometry
		// exhibits, used for the closed-form per-frame bound below instead
		// of trusting an idealized analytic ring shape.
		Vector<float> shadow_ring_min_cos_from_y;
		Vector<float> shadow_ring_max_cos_from_y;
		// True for a ring containing at least one degenerate (zero-area,
		// zero-length-normal) triangle -- always the two pole rings only,
		// where consecutive latitude rows collapse to a single point (see
		// create_mesh_array()'s own row-0/row-(rings+1) generation). A
		// degenerate triangle's dot with ANY light is exactly 0, so FULL's
		// exact test (`dot > 0`) always resolves it to "not lit" --
		// blanket-assigning a coarsely-resolved ring's verdict to every
		// triangle in it would incorrectly mark these as lit whenever the
		// ring resolves "definitely lit". Rather than track which specific
		// triangles are degenerate (rare, at most 2 rings, not worth the
		// bookkeeping), a ring flagged here just always takes the
		// per-triangle fallback path -- negligible cost given how few
		// rings this ever applies to.
		Vector<bool> shadow_ring_has_degenerate;
		// godot-ports#53-followup perf fix: acos(min/max_cos_from_y) is a
		// pure function of this ring'''s own (frame-invariant) topology --
		// it does NOT depend on the per-frame light direction at all, yet
		// was being recomputed via 2 acos() calls per ring EVERY FRAME in
		// the original #50 implementation. Cached once here at ring-build
		// time instead; the per-frame path only calls the light-direction-
		// dependent _ring_dot_bounds() now, removing 2 of that function'''s
		// several per-ring-per-frame transcendental calls entirely.
		Vector<float> shadow_ring_beta_lo;
		Vector<float> shadow_ring_beta_hi;
		// godot-ports#50 followup (algebraic): sin(beta_lo)/sin(beta_hi),
		// cached alongside beta_lo/beta_hi. Note cos(beta_lo)/cos(beta_hi)
		// need no separate storage at all -- they're EXACTLY
		// shadow_ring_max_cos_from_y/min_cos_from_y (clamped), since
		// beta_lo/beta_hi ARE acos() of those values by construction.
		// Together these let _ring_dot_bounds() compute cos(beta +- delta)
		// via the angle-sum identity from cached per-ring constants and
		// the raw per-frame light vector, with no per-frame cos() call at
		// all -- an EXACT identity, not an approximation (see
		// _ring_dot_bounds()'s own comment). beta in [0, PI] guarantees
		// sin(beta) >= 0, so the positive sqrt root is always correct.
		Vector<float> shadow_ring_sin_beta_lo;
		Vector<float> shadow_ring_sin_beta_hi;
	};

	struct Instantiable : public RID_Data {
		SelfList<RasterizerScene::InstanceBase>::List instance_list;

		void instance_change_notify(bool p_aabb, bool p_materials) {
			SelfList<RasterizerScene::InstanceBase> *instances = instance_list.first();
			while (instances) {
				instances->self()->base_changed(p_aabb, p_materials);
				instances = instances->next();
			}
		}
		void instance_remove_deps() {
			SelfList<RasterizerScene::InstanceBase> *instances = instance_list.first();
			while (instances) {
				SelfList<RasterizerScene::InstanceBase> *next = instances->next();
				instances->self()->base_removed();
				instances = next;
			}
		}
		virtual ~Instantiable() {}
	};

	struct Mesh : public Instantiable {
		Vector<Surface *> surfaces;
		int blend_shape_count;
		VS::BlendShapeMode blend_shape_mode;
		PoolVector<float> blend_shape_values;
		AABB custom_aabb;
		bool custom_aabb_valid;
		// Queued for update_dirty_resources() when its blend shape weights,
		// mode or base data change.
		SelfList<Mesh> blend_update_item;

		Mesh() :
				blend_update_item(this) {
			blend_shape_count = 0;
			blend_shape_mode = VS::BLEND_SHAPE_MODE_NORMALIZED;
			custom_aabb_valid = false;
		}
	};

	mutable RID_Owner<Mesh> mesh_owner;

	// godot-ports#22: decodes a Surface's raw surface->array bytes (per
	// surface->format) into the plain CPU-side vertices/normals/colors/uvs
	// PoolVectors render_scene() actually reads. Originally only ran once,
	// inline in mesh_add_surface() -- factored out so
	// mesh_surface_update_region() (called every frame by the engine's
	// software_skinning_fallback mechanism, see has_os_feature() below) can
	// re-run it after patching surface->array, instead of leaving the
	// decoded arrays permanently frozen at their initial bind-pose values
	// regardless of any later per-vertex update. Real bug found live: a
	// software-skinned mesh rendered its correct REST pose but never
	// visibly deformed for any bone pose, confirmed via a straight-vs-bent
	// screenshot comparison showing zero difference before this fix.
	static void _decode_surface_arrays(Surface *surface);

	virtual RID mesh_create();
	virtual void mesh_add_surface(RID p_mesh, uint32_t p_format, VS::PrimitiveType p_primitive, const PoolVector<uint8_t> &p_array, int p_vertex_count, const PoolVector<uint8_t> &p_index_array, int p_index_count, const AABB &p_aabb, const Vector<PoolVector<uint8_t>> &p_blend_shapes = Vector<PoolVector<uint8_t>>(), const Vector<AABB> &p_bone_aabbs = Vector<AABB>());
	virtual void mesh_set_blend_shape_count(RID p_mesh, int p_amount);
	virtual int mesh_get_blend_shape_count(RID p_mesh) const;
	virtual void mesh_set_blend_shape_mode(RID p_mesh, VS::BlendShapeMode p_mode);
	virtual VS::BlendShapeMode mesh_get_blend_shape_mode(RID p_mesh) const;
	virtual void mesh_set_blend_shape_values(RID p_mesh, PoolVector<float> p_values);
	virtual PoolVector<float> mesh_get_blend_shape_values(RID p_mesh) const;
	virtual void mesh_surface_update_region(RID p_mesh, int p_surface, int p_offset, const PoolVector<uint8_t> &p_data);
	virtual void mesh_surface_set_material(RID p_mesh, int p_surface, RID p_material);
	virtual RID mesh_surface_get_material(RID p_mesh, int p_surface) const;
	virtual int mesh_surface_get_array_len(RID p_mesh, int p_surface) const;
	virtual int mesh_surface_get_array_index_len(RID p_mesh, int p_surface) const;
	virtual PoolVector<uint8_t> mesh_surface_get_array(RID p_mesh, int p_surface) const;
	virtual PoolVector<uint8_t> mesh_surface_get_index_array(RID p_mesh, int p_surface) const;
	virtual uint32_t mesh_surface_get_format(RID p_mesh, int p_surface) const;
	virtual VS::PrimitiveType mesh_surface_get_primitive_type(RID p_mesh, int p_surface) const;
	virtual AABB mesh_surface_get_aabb(RID p_mesh, int p_surface) const;
	virtual Vector<PoolVector<uint8_t>> mesh_surface_get_blend_shapes(RID p_mesh, int p_surface) const;
	virtual Vector<AABB> mesh_surface_get_skeleton_aabb(RID p_mesh, int p_surface) const;
	virtual void mesh_remove_surface(RID p_mesh, int p_index);
	virtual int mesh_get_surface_count(RID p_mesh) const;
	virtual void mesh_set_custom_aabb(RID p_mesh, const AABB &p_aabb);
	virtual AABB mesh_get_custom_aabb(RID p_mesh) const;
	virtual AABB mesh_get_aabb(RID p_mesh, RID p_skeleton) const;
	virtual void mesh_clear(RID p_mesh);

	/* MULTIMESH -- RESOLVED (godot-ports#45). Real per-instance data storage,
	   matching GLES2's own real bulk-array layout exactly (confirmed by
	   reading drivers/gles2/rasterizer_storage_gles2.cpp's own
	   _multimesh_allocate()/_multimesh_set_as_bulk_array() and
	   scene/3d/cpu_particles.h's own _fill_particle_data(), the real
	   producer CPUParticles uses -- this is a shared, backend-agnostic
	   core format, not something GLES2-specific being copied by
	   coincidence): per instance, `xform_floats` (12 for 3D: three rows of
	   [basisRow.x, basisRow.y, basisRow.z, originComponent], real
	   row-major affine, matching this project's own established
	   [[feedback_godot_transform_serialization_convention]]) then
	   `color_floats` (1 float holding 4 packed bytes for COLOR_8BIT, or 4
	   real floats for COLOR_FLOAT) then `custom_data_floats` (same 1-or-4
	   shape). No real GPU instancing exists on GL 1.2 -- rendering is a
	   real per-instance CPU loop (`RasterizerSceneGLFF::render_scene()`,
	   see its own MULTIMESH block), matching this project's own
	   already-established "GLES2 already does CPU-side per-instance
	   draws" precedent (#16's original design audit). */

	// Mirrors GLES2's Instantiable: lets instances depending on a base be
	// told when its AABB changes (see instance_add_dependency()).
	struct MultiMesh : public Instantiable {
		RID mesh;
		int instance_count;
		VS::MultimeshTransformFormat transform_format;
		VS::MultimeshColorFormat color_format;
		VS::MultimeshCustomDataFormat custom_data_format;
		Vector<float> data;
		int xform_floats;
		int color_floats;
		int custom_data_floats;
		AABB aabb;
		bool aabb_dirty;
		int visible_instances;
		// Canvas items drawing this MultiMesh (MultiMeshInstance2D,
		// CPUParticles2D): their bounds are invalidated when it changes.
		LocalVector<RID> linked_canvas_items;

		int stride() const { return xform_floats + color_floats + custom_data_floats; }

		MultiMesh() {
			instance_count = 0;
			transform_format = VS::MULTIMESH_TRANSFORM_2D;
			color_format = VS::MULTIMESH_COLOR_NONE;
			custom_data_format = VS::MULTIMESH_CUSTOM_DATA_NONE;
			xform_floats = 0;
			color_floats = 0;
			custom_data_floats = 0;
			aabb_dirty = false;
			visible_instances = -1;
		}
	};
	mutable RID_Owner<MultiMesh> multimesh_owner;

	virtual void multimesh_attach_canvas_item(RID p_multimesh, RID p_canvas_item, bool p_attach) {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_NULL(mm);
		ERR_FAIL_COND(!p_canvas_item.is_valid());
		int64_t found = mm->linked_canvas_items.find(p_canvas_item);
		if (p_attach && found == -1) {
			mm->linked_canvas_items.push_back(p_canvas_item);
		} else if (!p_attach && found != -1) {
			mm->linked_canvas_items.remove_unordered(found);
		}
	}
	void _multimesh_invalidate_canvas_items(MultiMesh *mm);
	virtual RID _multimesh_create() {
		MultiMesh *mm = memnew(MultiMesh);
		return multimesh_owner.make_rid(mm);
	}
	virtual void _multimesh_allocate(RID p_multimesh, int p_instances, VS::MultimeshTransformFormat p_transform_format, VS::MultimeshColorFormat p_color_format, VS::MultimeshCustomDataFormat p_data = VS::MULTIMESH_CUSTOM_DATA_NONE) {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND(!mm);
		mm->instance_count = p_instances;
		mm->transform_format = p_transform_format;
		mm->color_format = p_color_format;
		mm->custom_data_format = p_data;
		mm->xform_floats = (p_transform_format == VS::MULTIMESH_TRANSFORM_2D) ? 8 : 12;
		mm->color_floats = (p_color_format == VS::MULTIMESH_COLOR_8BIT) ? 1 : (p_color_format == VS::MULTIMESH_COLOR_FLOAT ? 4 : 0);
		mm->custom_data_floats = (p_data == VS::MULTIMESH_CUSTOM_DATA_8BIT) ? 1 : (p_data == VS::MULTIMESH_CUSTOM_DATA_FLOAT ? 4 : 0);
		mm->data.resize(mm->stride() * p_instances);
		for (int i = 0; i < mm->data.size(); i++) {
			mm->data.write[i] = 0.0f;
		}
		_multimesh_mark_changed(mm);
	}
	virtual int _multimesh_get_instance_count(RID p_multimesh) const {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND_V(!mm, 0);
		return mm->instance_count;
	}
	virtual void _multimesh_set_mesh(RID p_multimesh, RID p_mesh) {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND(!mm);
		mm->mesh = p_mesh;
		_multimesh_mark_changed(mm);
	}
	virtual void _multimesh_instance_set_transform(RID p_multimesh, int p_index, const Transform &p_transform) {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND(!mm);
		ERR_FAIL_INDEX(p_index, mm->instance_count);
		if (mm->transform_format != VS::MULTIMESH_TRANSFORM_3D) {
			return;
		}
		float *d = mm->data.ptrw() + p_index * mm->stride();
		d[0] = p_transform.basis.elements[0][0];
		d[1] = p_transform.basis.elements[0][1];
		d[2] = p_transform.basis.elements[0][2];
		d[3] = p_transform.origin.x;
		d[4] = p_transform.basis.elements[1][0];
		d[5] = p_transform.basis.elements[1][1];
		d[6] = p_transform.basis.elements[1][2];
		d[7] = p_transform.origin.y;
		d[8] = p_transform.basis.elements[2][0];
		d[9] = p_transform.basis.elements[2][1];
		d[10] = p_transform.basis.elements[2][2];
		d[11] = p_transform.origin.z;
		_multimesh_mark_changed(mm);
	}
	// CPUParticles2D's own 2D transform/render path is out of scope for
	// this pass (godot-ports#45 scoped to 3D CPUParticles + the shared
	// billboard-mode gap) -- real, explicit no-op, not silently missing.
	// 2D layout as GLES2 (and CPUParticles2D's bulk array):
	// [xx, yx, 0, ox, xy, yy, 0, oy].
	virtual void _multimesh_instance_set_transform_2d(RID p_multimesh, int p_index, const Transform2D &p_transform) {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND(!mm);
		ERR_FAIL_INDEX(p_index, mm->instance_count);
		if (mm->transform_format != VS::MULTIMESH_TRANSFORM_2D) {
			return;
		}
		float *d = mm->data.ptrw() + p_index * mm->stride();
		d[0] = p_transform.elements[0][0];
		d[1] = p_transform.elements[1][0];
		d[2] = 0;
		d[3] = p_transform.elements[2][0];
		d[4] = p_transform.elements[0][1];
		d[5] = p_transform.elements[1][1];
		d[6] = 0;
		d[7] = p_transform.elements[2][1];
		_multimesh_mark_changed(mm);
	}
	static _FORCE_INLINE_ Transform2D multimesh_decode_transform_2d(const float *p_data) {
		Transform2D t;
		t.elements[0] = Vector2(p_data[0], p_data[4]);
		t.elements[1] = Vector2(p_data[1], p_data[5]);
		t.elements[2] = Vector2(p_data[3], p_data[7]);
		return t;
	}
	virtual void _multimesh_instance_set_color(RID p_multimesh, int p_index, const Color &p_color) {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND(!mm);
		ERR_FAIL_INDEX(p_index, mm->instance_count);
		if (mm->color_floats == 0) {
			return;
		}
		float *d = mm->data.ptrw() + p_index * mm->stride() + mm->xform_floats;
		if (mm->color_format == VS::MULTIMESH_COLOR_8BIT) {
			uint8_t *d8 = (uint8_t *)d;
			d8[0] = CLAMP(p_color.r * 255.0, 0, 255);
			d8[1] = CLAMP(p_color.g * 255.0, 0, 255);
			d8[2] = CLAMP(p_color.b * 255.0, 0, 255);
			d8[3] = CLAMP(p_color.a * 255.0, 0, 255);
		} else {
			d[0] = p_color.r;
			d[1] = p_color.g;
			d[2] = p_color.b;
			d[3] = p_color.a;
		}
	}
	virtual void _multimesh_instance_set_custom_data(RID p_multimesh, int p_index, const Color &p_color) {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND(!mm);
		ERR_FAIL_INDEX(p_index, mm->instance_count);
		if (mm->custom_data_floats == 0) {
			return;
		}
		float *d = mm->data.ptrw() + p_index * mm->stride() + mm->xform_floats + mm->color_floats;
		if (mm->custom_data_format == VS::MULTIMESH_CUSTOM_DATA_8BIT) {
			uint8_t *d8 = (uint8_t *)d;
			d8[0] = CLAMP(p_color.r * 255.0, 0, 255);
			d8[1] = CLAMP(p_color.g * 255.0, 0, 255);
			d8[2] = CLAMP(p_color.b * 255.0, 0, 255);
			d8[3] = CLAMP(p_color.a * 255.0, 0, 255);
		} else {
			d[0] = p_color.r;
			d[1] = p_color.g;
			d[2] = p_color.b;
			d[3] = p_color.a;
		}
	}
	virtual RID _multimesh_get_mesh(RID p_multimesh) const {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND_V(!mm, RID());
		return mm->mesh;
	}
	virtual Transform _multimesh_instance_get_transform(RID p_multimesh, int p_index) const {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND_V(!mm, Transform());
		ERR_FAIL_INDEX_V(p_index, mm->instance_count, Transform());
		Transform t;
		if (mm->transform_format == VS::MULTIMESH_TRANSFORM_3D) {
			const float *d = mm->data.ptr() + p_index * mm->stride();
			t.basis.elements[0] = Vector3(d[0], d[1], d[2]);
			t.basis.elements[1] = Vector3(d[4], d[5], d[6]);
			t.basis.elements[2] = Vector3(d[8], d[9], d[10]);
			t.origin = Vector3(d[3], d[7], d[11]);
		}
		return t;
	}
	virtual Transform2D _multimesh_instance_get_transform_2d(RID p_multimesh, int p_index) const {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND_V(!mm, Transform2D());
		ERR_FAIL_INDEX_V(p_index, mm->instance_count, Transform2D());
		if (mm->transform_format != VS::MULTIMESH_TRANSFORM_2D) {
			return Transform2D();
		}
		return multimesh_decode_transform_2d(mm->data.ptr() + p_index * mm->stride());
	}
	virtual Color _multimesh_instance_get_color(RID p_multimesh, int p_index) const {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND_V(!mm, Color());
		ERR_FAIL_INDEX_V(p_index, mm->instance_count, Color());
		if (mm->color_floats == 0) {
			return Color(1, 1, 1, 1);
		}
		const float *d = mm->data.ptr() + p_index * mm->stride() + mm->xform_floats;
		if (mm->color_format == VS::MULTIMESH_COLOR_8BIT) {
			const uint8_t *d8 = (const uint8_t *)d;
			return Color(d8[0] / 255.0f, d8[1] / 255.0f, d8[2] / 255.0f, d8[3] / 255.0f);
		}
		return Color(d[0], d[1], d[2], d[3]);
	}
	virtual Color _multimesh_instance_get_custom_data(RID p_multimesh, int p_index) const {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND_V(!mm, Color());
		ERR_FAIL_INDEX_V(p_index, mm->instance_count, Color());
		if (mm->custom_data_floats == 0) {
			return Color(0, 0, 0, 0);
		}
		const float *d = mm->data.ptr() + p_index * mm->stride() + mm->xform_floats + mm->color_floats;
		if (mm->custom_data_format == VS::MULTIMESH_CUSTOM_DATA_8BIT) {
			const uint8_t *d8 = (const uint8_t *)d;
			return Color(d8[0] / 255.0f, d8[1] / 255.0f, d8[2] / 255.0f, d8[3] / 255.0f);
		}
		return Color(d[0], d[1], d[2], d[3]);
	}
	virtual void _multimesh_set_as_bulk_array(RID p_multimesh, const PoolVector<float> &p_array) {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND(!mm);
		ERR_FAIL_COND(mm->data.size() != p_array.size());
		PoolVector<float>::Read r = p_array.read();
		for (int i = 0; i < mm->data.size(); i++) {
			mm->data.write[i] = r[i];
		}
		_multimesh_mark_changed(mm);
	}
	// The scene only re-reads an instance's AABB when its base notifies a
	// change; without that the AABB stays whatever it was at
	// instance_set_base() time (usually empty: data/mesh arrive later), and
	// the MultiMeshInstance is culled forever. Recompute lazily.
	void _multimesh_mark_changed(MultiMesh *mm) {
		mm->aabb_dirty = true;
		mm->instance_change_notify(true, false);
		if (mm->linked_canvas_items.size()) {
			_multimesh_invalidate_canvas_items(mm);
		}
	}
	void _multimesh_update_aabb(MultiMesh *mm) const {
		mm->aabb_dirty = false;
		// Real AABB: merge the mesh's own real AABB, transformed by every
		// real active instance (real == non-zero transform basis -- an
		// inactive CPUParticles slot is written as an all-zero transform,
		// see cpu_particles.h's own _fill_particle_data()). Errs toward
		// inclusive (an empty/degenerate result is safe -- worse case is
		// "not culled early", never "wrongly culled and invisible").
		mm->aabb = AABB();
		bool first = true;
		if (mm->transform_format == VS::MULTIMESH_TRANSFORM_3D && mesh_owner.owns(mm->mesh)) {
			AABB mesh_aabb = mesh_get_aabb(mm->mesh, RID());
			int stride = mm->stride();
			for (int i = 0; i < mm->instance_count; i++) {
				const float *d = mm->data.ptr() + i * stride;
				if (d[0] == 0 && d[1] == 0 && d[2] == 0 && d[4] == 0 && d[5] == 0 && d[6] == 0 && d[8] == 0 && d[9] == 0 && d[10] == 0) {
					continue; // zeroed/inactive slot
				}
				Transform t;
				t.basis.elements[0] = Vector3(d[0], d[1], d[2]);
				t.basis.elements[1] = Vector3(d[4], d[5], d[6]);
				t.basis.elements[2] = Vector3(d[8], d[9], d[10]);
				t.origin = Vector3(d[3], d[7], d[11]);
				AABB xformed = t.xform(mesh_aabb);
				if (first) {
					mm->aabb = xformed;
					first = false;
				} else {
					mm->aabb.merge_with(xformed);
				}
			}
		} else if (mm->transform_format == VS::MULTIMESH_TRANSFORM_2D && mesh_owner.owns(mm->mesh)) {
			// 2D: the canvas item's rect comes from this, so an empty AABB
			// would cull the item.
			AABB mesh_aabb = mesh_get_aabb(mm->mesh, RID());
			Rect2 mesh_rect(mesh_aabb.position.x, mesh_aabb.position.y, mesh_aabb.size.x, mesh_aabb.size.y);
			Rect2 rect;
			int stride = mm->stride();
			for (int i = 0; i < mm->instance_count; i++) {
				const float *d = mm->data.ptr() + i * stride;
				if (d[0] == 0 && d[1] == 0 && d[4] == 0 && d[5] == 0) {
					continue; // zeroed/inactive slot
				}
				Rect2 xformed = multimesh_decode_transform_2d(d).xform(mesh_rect);
				if (first) {
					rect = xformed;
					first = false;
				} else {
					rect = rect.merge(xformed);
				}
			}
			mm->aabb = AABB(Vector3(rect.position.x, rect.position.y, 0), Vector3(rect.size.x, rect.size.y, 0));
		}
	}
	virtual void _multimesh_set_visible_instances(RID p_multimesh, int p_visible) {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND(!mm);
		mm->visible_instances = p_visible;
	}
	virtual int _multimesh_get_visible_instances(RID p_multimesh) const {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND_V(!mm, -1);
		return mm->visible_instances;
	}
	virtual AABB _multimesh_get_aabb(RID p_multimesh) const {
		MultiMesh *mm = multimesh_owner.getornull(p_multimesh);
		ERR_FAIL_COND_V(!mm, AABB());
		if (mm->aabb_dirty) {
			_multimesh_update_aabb(mm);
		}
		return mm->aabb;
	}
	virtual MMInterpolator *_multimesh_get_interpolator(RID p_multimesh) const { return nullptr; }

	/* IMMEDIATE: ImmediateGeometry, kept as CPU-side chunks (same layout as
	   GLES2) and drawn with client arrays by RasterizerSceneGLFF. */

	struct Immediate : public Instantiable {
		struct Chunk {
			RID texture;
			VS::PrimitiveType primitive;
			Vector<Vector3> vertices;
			Vector<Vector3> normals;
			Vector<Color> colors;
			Vector<Vector2> uvs;
		};

		List<Chunk> chunks;
		bool building;
		int mask;
		AABB aabb;
		RID material;

		Immediate() {
			building = false;
			mask = 0;
		}
	};
	mutable RID_Owner<Immediate> immediate_owner;

	// Current attributes, applied to each following immediate_vertex().
	Vector3 chunk_normal;
	Color chunk_color;
	Vector2 chunk_uv;

	virtual RID immediate_create();
	virtual void immediate_begin(RID p_immediate, VS::PrimitiveType p_primitive, RID p_texture = RID());
	virtual void immediate_vertex(RID p_immediate, const Vector3 &p_vertex);
	virtual void immediate_normal(RID p_immediate, const Vector3 &p_normal);
	virtual void immediate_tangent(RID p_immediate, const Plane &p_tangent);
	virtual void immediate_color(RID p_immediate, const Color &p_color);
	virtual void immediate_uv(RID p_immediate, const Vector2 &tex_uv);
	virtual void immediate_uv2(RID p_immediate, const Vector2 &tex_uv);
	virtual void immediate_end(RID p_immediate);
	virtual void immediate_clear(RID p_immediate);
	virtual void immediate_set_material(RID p_immediate, RID p_material);
	virtual RID immediate_get_material(RID p_immediate) const;
	virtual AABB immediate_get_aabb(RID p_immediate) const;

	/* SKELETON. The 3D bone slots (bones/skeleton_bone_set_transform) are
	   a stub never actually consulted for 3D skinning -- godot-ports#22
	   wires that up entirely via has_os_feature("skinning_fallback")
	   below, reusing the engine's existing software_skinning_fallback
	   mechanism (scene/3d/mesh_instance.cpp), which detaches its skeleton
	   from the VisualServer instance once active. The 2D bone slots
	   (bones_2d/skeleton_bone_set_transform_2d) are real (godot-ports#33)
	   -- RasterizerCanvasGLFF's TYPE_POLYGON path (rasterizer_canvas_glff.cpp)
	   reads them directly to CPU-skin a bone-weighted Polygon2D, the 2D
	   equivalent of #22's software_skinning_fallback technique (no GPU
	   capability difference between 2D/3D skinning once it's done on the
	   CPU before submission -- see #33's own research). */

	struct Skeleton : public RID_Data {
		int bone_count;
		Vector<Transform> bones;
		Vector<Transform2D> bones_2d;
		Transform2D base_transform_2d;
		bool use_2d;
		uint32_t revision;
	};
	mutable RID_Owner<Skeleton> skeleton_owner;

	virtual RID skeleton_create() { return skeleton_owner.make_rid(memnew(Skeleton)); }
	virtual void skeleton_allocate(RID p_skeleton, int p_bones, bool p_2d_skeleton = false) {
		Skeleton *s = skeleton_owner.getornull(p_skeleton);
		ERR_FAIL_COND(!s);
		s->bone_count = p_bones;
		s->bones.resize(p_bones);
		s->bones_2d.resize(p_bones);
		s->use_2d = p_2d_skeleton;
		s->revision = 0;
	}
	virtual int skeleton_get_bone_count(RID p_skeleton) const {
		Skeleton *s = skeleton_owner.getornull(p_skeleton);
		ERR_FAIL_COND_V(!s, 0);
		return s->bone_count;
	}
	virtual void skeleton_bone_set_transform(RID p_skeleton, int p_bone, const Transform &p_transform) {
		Skeleton *s = skeleton_owner.getornull(p_skeleton);
		ERR_FAIL_COND(!s);
		ERR_FAIL_INDEX(p_bone, s->bones.size());
		s->bones.write[p_bone] = p_transform;
	}
	virtual Transform skeleton_bone_get_transform(RID p_skeleton, int p_bone) const {
		Skeleton *s = skeleton_owner.getornull(p_skeleton);
		ERR_FAIL_COND_V(!s, Transform());
		ERR_FAIL_INDEX_V(p_bone, s->bones.size(), Transform());
		return s->bones[p_bone];
	}
	virtual void skeleton_bone_set_transform_2d(RID p_skeleton, int p_bone, const Transform2D &p_transform) {
		Skeleton *s = skeleton_owner.getornull(p_skeleton);
		ERR_FAIL_COND(!s);
		ERR_FAIL_INDEX(p_bone, s->bones_2d.size());
		s->bones_2d.write[p_bone] = p_transform;
		s->revision++;
	}
	virtual Transform2D skeleton_bone_get_transform_2d(RID p_skeleton, int p_bone) const {
		Skeleton *s = skeleton_owner.getornull(p_skeleton);
		ERR_FAIL_COND_V(!s, Transform2D());
		ERR_FAIL_INDEX_V(p_bone, s->bones_2d.size(), Transform2D());
		return s->bones_2d[p_bone];
	}
	virtual void skeleton_set_base_transform_2d(RID p_skeleton, const Transform2D &p_base_transform) {
		Skeleton *s = skeleton_owner.getornull(p_skeleton);
		ERR_FAIL_COND(!s);
		s->base_transform_2d = p_base_transform;
	}
	virtual uint32_t skeleton_get_revision(RID p_skeleton) const {
		Skeleton *s = skeleton_owner.getornull(p_skeleton);
		ERR_FAIL_COND_V(!s, 0);
		return s->revision;
	}
	virtual void skeleton_attach_canvas_item(RID p_skeleton, RID p_canvas_item, bool p_attach) {
		// No-op: unlike GLES2/3 (which use this to invalidate a cached
		// per-item bounding rect only when ITS OWN attached skeleton
		// changes), GLFF's CPU-skinning path (godot-ports#33) always reads
		// live bone transforms straight from this Skeleton at draw time,
		// every frame, regardless of any dirty/attachment tracking -- so
		// there's nothing to invalidate here.
	}

	/* LIGHT -- minimal real storage for Phase 1/3: enough state that a
	   later phase can map it onto glLight()/glMaterial(); no shadow
	   support (dropped, see proposal §5/§8.1) */

	struct Light : public RID_Data {
		VS::LightType type;
		Color color;
		float param[VS::LIGHT_PARAM_MAX];
		bool negative;
		uint32_t cull_mask;
		bool reverse_cull;
		bool use_gi;
		// godot-ports#26: real stencil-shadow-volume casting flag -- was
		// previously discarded (light_set_shadow() below was a no-op).
		// RasterizerSceneGLFF::render_scene() reads this directly off the
		// first VS::LIGHT_DIRECTIONAL light it finds to decide whether to
		// run the shadow-volume pass at all this frame.
		bool shadow_enabled;
		// godot-ports#56: additive (default) vs subtractive stencil relight
		// -- see VisualServer::ShadowRelightMode's own comment for the
		// full rationale. RasterizerSceneGLFF::render_scene() reads this
		// off the same primary directional light shadow_enabled comes
		// from, right above.
		VS::ShadowRelightMode shadow_relight_mode;

		// godot-ports#47: per-light override of the previously hardcoded
		// MAX_DISTANCE_CASTERS/MAX_PRIORITY_CASTERS shadow-caster budget
		// constants in RasterizerSceneGLFF (drivers/glff/rasterizer_scene_glff.cpp).
		// Defaults match those constants''' original values exactly.
		int shadow_max_distance_casters;
		int shadow_max_priority_casters;

		Light() {
			type = VS::LIGHT_DIRECTIONAL;
			color = Color(1, 1, 1);
			for (int i = 0; i < VS::LIGHT_PARAM_MAX; i++) {
				param[i] = 0;
			}
			negative = false;
			cull_mask = 0xFFFFFFFF;
			reverse_cull = false;
			use_gi = false;
			shadow_enabled = false;
			shadow_relight_mode = VS::SHADOW_RELIGHT_MODE_ADDITIVE;
			shadow_max_distance_casters = 3;
			shadow_max_priority_casters = 8;
		}
	};
	mutable RID_Owner<Light> light_owner;

	virtual RID light_create(VS::LightType p_type) {
		Light *l = memnew(Light);
		l->type = p_type;
		return light_owner.make_rid(l);
	}
	virtual void light_set_color(RID p_light, const Color &p_color) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND(!l);
		l->color = p_color;
	}
	virtual void light_set_param(RID p_light, VS::LightParam p_param, float p_value) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND(!l);
		ERR_FAIL_INDEX(p_param, VS::LIGHT_PARAM_MAX);
		l->param[p_param] = p_value;
	}
	virtual void light_set_shadow(RID p_light, bool p_enabled) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND(!l);
		l->shadow_enabled = p_enabled;
	}
	virtual void light_set_shadow_relight_mode(RID p_light, VS::ShadowRelightMode p_mode) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND(!l);
		l->shadow_relight_mode = p_mode;
	}
	virtual void light_set_shadow_max_distance_casters(RID p_light, int p_max) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND(!l);
		l->shadow_max_distance_casters = p_max;
	}
	virtual void light_set_shadow_max_priority_casters(RID p_light, int p_max) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND(!l);
		l->shadow_max_priority_casters = p_max;
	}
	virtual void light_set_shadow_color(RID p_light, const Color &p_color) {}
	virtual void light_set_projector(RID p_light, RID p_texture) {}
	virtual void light_set_negative(RID p_light, bool p_enable) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND(!l);
		l->negative = p_enable;
	}
	virtual void light_set_cull_mask(RID p_light, uint32_t p_mask) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND(!l);
		l->cull_mask = p_mask;
	}
	virtual void light_set_reverse_cull_face_mode(RID p_light, bool p_enabled) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND(!l);
		l->reverse_cull = p_enabled;
	}
	virtual void light_set_use_gi(RID p_light, bool p_enable) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND(!l);
		l->use_gi = p_enable;
	}
	virtual void light_set_bake_mode(RID p_light, VS::LightBakeMode p_bake_mode) {}
	virtual void light_omni_set_shadow_mode(RID p_light, VS::LightOmniShadowMode p_mode) {}
	virtual void light_omni_set_shadow_detail(RID p_light, VS::LightOmniShadowDetail p_detail) {}
	virtual void light_directional_set_shadow_mode(RID p_light, VS::LightDirectionalShadowMode p_mode) {}
	virtual void light_directional_set_blend_splits(RID p_light, bool p_enable) {}
	virtual bool light_directional_get_blend_splits(RID p_light) const { return false; }
	virtual void light_directional_set_shadow_depth_range_mode(RID p_light, VS::LightDirectionalShadowDepthRangeMode p_range_mode) {}
	virtual VS::LightDirectionalShadowDepthRangeMode light_directional_get_shadow_depth_range_mode(RID p_light) const { return VS::LIGHT_DIRECTIONAL_SHADOW_DEPTH_RANGE_STABLE; }
	virtual VS::LightDirectionalShadowMode light_directional_get_shadow_mode(RID p_light) { return VS::LIGHT_DIRECTIONAL_SHADOW_ORTHOGONAL; }
	virtual VS::LightOmniShadowMode light_omni_get_shadow_mode(RID p_light) { return VS::LIGHT_OMNI_SHADOW_DUAL_PARABOLOID; }
	virtual bool light_has_shadow(RID p_light) const { return false; }
	virtual VS::LightType light_get_type(RID p_light) const {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND_V(!l, VS::LIGHT_DIRECTIONAL);
		return l->type;
	}
	virtual AABB light_get_aabb(RID p_light) const { return AABB(); }
	virtual float light_get_param(RID p_light, VS::LightParam p_param) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND_V(!l, 0);
		ERR_FAIL_INDEX_V(p_param, VS::LIGHT_PARAM_MAX, 0);
		return l->param[p_param];
	}
	virtual Color light_get_color(RID p_light) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND_V(!l, Color());
		return l->color;
	}
	virtual bool light_get_use_gi(RID p_light) {
		Light *l = light_owner.getornull(p_light);
		ERR_FAIL_COND_V(!l, false);
		return l->use_gi;
	}
	virtual VS::LightBakeMode light_get_bake_mode(RID p_light) { return VS::LIGHT_BAKE_DISABLED; }
	virtual uint64_t light_get_version(RID p_light) const { return 0; }

	/* REFLECTION PROBE: stored for RasterizerSceneGLFF, which renders the
	   probes into cube maps where the GPU has them (see
	   reflection_probe_instance_begin_render()). */

	struct ReflectionProbe : public Instantiable {
		VS::ReflectionProbeUpdateMode update_mode = VS::REFLECTION_PROBE_UPDATE_ONCE;
		int resolution = 128;
		float intensity = 1.0f;
		Color interior_ambient;
		float interior_ambient_energy = 1.0f;
		float interior_ambient_probe_contrib = 0.0f;
		float max_distance = 0.0f;
		Vector3 extents = Vector3(1, 1, 1);
		Vector3 origin_offset;
		bool interior = false;
		bool box_projection = false;
		bool enable_shadows = false;
		uint32_t cull_mask = (1 << 20) - 1;
	};
	mutable RID_Owner<ReflectionProbe> reflection_probe_owner;

#define GLFF_PROBE_SETTER(m_name, m_type, m_field, m_notify)                       \
	virtual void reflection_probe_set_##m_name(RID p_probe, m_type p_value) {      \
		ReflectionProbe *rp = reflection_probe_owner.getornull(p_probe);            \
		ERR_FAIL_COND(!rp);                                                         \
		rp->m_field = p_value;                                                      \
		if (m_notify) {                                                             \
			rp->instance_change_notify(true, false);                                \
		}                                                                           \
	}

	virtual RID reflection_probe_create() { return reflection_probe_owner.make_rid(memnew(ReflectionProbe)); }
	GLFF_PROBE_SETTER(update_mode, VS::ReflectionProbeUpdateMode, update_mode, false)
	GLFF_PROBE_SETTER(resolution, int, resolution, false)
	GLFF_PROBE_SETTER(intensity, float, intensity, false)
	GLFF_PROBE_SETTER(interior_ambient, const Color &, interior_ambient, false)
	GLFF_PROBE_SETTER(interior_ambient_energy, float, interior_ambient_energy, false)
	GLFF_PROBE_SETTER(interior_ambient_probe_contribution, float, interior_ambient_probe_contrib, false)
	GLFF_PROBE_SETTER(max_distance, float, max_distance, true)
	GLFF_PROBE_SETTER(extents, const Vector3 &, extents, true)
	GLFF_PROBE_SETTER(origin_offset, const Vector3 &, origin_offset, true)
	GLFF_PROBE_SETTER(as_interior, bool, interior, false)
	GLFF_PROBE_SETTER(enable_box_projection, bool, box_projection, false)
	GLFF_PROBE_SETTER(enable_shadows, bool, enable_shadows, false)
	GLFF_PROBE_SETTER(cull_mask, uint32_t, cull_mask, false)
#undef GLFF_PROBE_SETTER

	virtual AABB reflection_probe_get_aabb(RID p_probe) const {
		const ReflectionProbe *rp = reflection_probe_owner.getornull(p_probe);
		ERR_FAIL_COND_V(!rp, AABB());
		return AABB(-rp->extents, rp->extents * 2.0);
	}
	virtual VS::ReflectionProbeUpdateMode reflection_probe_get_update_mode(RID p_probe) const {
		const ReflectionProbe *rp = reflection_probe_owner.getornull(p_probe);
		ERR_FAIL_COND_V(!rp, VS::REFLECTION_PROBE_UPDATE_ONCE);
		return rp->update_mode;
	}
	virtual uint32_t reflection_probe_get_cull_mask(RID p_probe) const {
		const ReflectionProbe *rp = reflection_probe_owner.getornull(p_probe);
		ERR_FAIL_COND_V(!rp, 0);
		return rp->cull_mask;
	}
	virtual Vector3 reflection_probe_get_extents(RID p_probe) const {
		const ReflectionProbe *rp = reflection_probe_owner.getornull(p_probe);
		ERR_FAIL_COND_V(!rp, Vector3());
		return rp->extents;
	}
	virtual Vector3 reflection_probe_get_origin_offset(RID p_probe) const {
		const ReflectionProbe *rp = reflection_probe_owner.getornull(p_probe);
		ERR_FAIL_COND_V(!rp, Vector3());
		return rp->origin_offset;
	}
	virtual float reflection_probe_get_origin_max_distance(RID p_probe) const {
		const ReflectionProbe *rp = reflection_probe_owner.getornull(p_probe);
		ERR_FAIL_COND_V(!rp, 0);
		return rp->max_distance;
	}
	virtual bool reflection_probe_renders_shadows(RID p_probe) const {
		const ReflectionProbe *rp = reflection_probe_owner.getornull(p_probe);
		ERR_FAIL_COND_V(!rp, false);
		return rp->enable_shadows;
	}

	virtual void instance_add_skeleton(RID p_skeleton, RasterizerScene::InstanceBase *p_instance) {}
	virtual void instance_remove_skeleton(RID p_skeleton, RasterizerScene::InstanceBase *p_instance) {}
	// Only MultiMesh tracks dependents so far; other bases keep the old
	// behaviour (AABB read once at instance_set_base()).
	// Instances are told when their base's AABB or materials change, so
	// the scene re-reads them (GLES2 does the same for every base type).
	Instantiable *_get_instantiable(RID p_base, VS::InstanceType p_type) const {
		switch (p_type) {
			case VS::INSTANCE_MESH:
				return mesh_owner.getornull(p_base);
			case VS::INSTANCE_MULTIMESH:
				return multimesh_owner.getornull(p_base);
			case VS::INSTANCE_IMMEDIATE:
				return immediate_owner.getornull(p_base);
			case VS::INSTANCE_REFLECTION_PROBE:
				return reflection_probe_owner.getornull(p_base);
			default:
				return nullptr;
		}
	}
	virtual void instance_add_dependency(RID p_base, RasterizerScene::InstanceBase *p_instance) {
		Instantiable *inst = _get_instantiable(p_base, p_instance->base_type);
		if (inst) {
			inst->instance_list.add(&p_instance->dependency_item);
		}
	}
	virtual void instance_remove_dependency(RID p_base, RasterizerScene::InstanceBase *p_instance) {
		Instantiable *inst = _get_instantiable(p_base, p_instance->base_type);
		if (inst) {
			inst->instance_list.remove(&p_instance->dependency_item);
		}
	}

	/* GI PROBE (stub -- dropped, see proposal §8.1) */

	struct GIProbe : public RID_Data {};
	mutable RID_Owner<GIProbe> gi_probe_owner;

	virtual RID gi_probe_create() { return gi_probe_owner.make_rid(memnew(GIProbe)); }
	virtual void gi_probe_set_bounds(RID p_probe, const AABB &p_bounds) {}
	virtual AABB gi_probe_get_bounds(RID p_probe) const { return AABB(); }
	virtual void gi_probe_set_cell_size(RID p_probe, float p_range) {}
	virtual float gi_probe_get_cell_size(RID p_probe) const { return 0; }
	virtual void gi_probe_set_to_cell_xform(RID p_probe, const Transform &p_xform) {}
	virtual Transform gi_probe_get_to_cell_xform(RID p_probe) const { return Transform(); }
	virtual void gi_probe_set_dynamic_data(RID p_probe, const PoolVector<int> &p_data) {}
	virtual PoolVector<int> gi_probe_get_dynamic_data(RID p_probe) const { return PoolVector<int>(); }
	virtual void gi_probe_set_dynamic_range(RID p_probe, int p_range) {}
	virtual int gi_probe_get_dynamic_range(RID p_probe) const { return 0; }
	virtual void gi_probe_set_energy(RID p_probe, float p_range) {}
	virtual float gi_probe_get_energy(RID p_probe) const { return 0; }
	virtual void gi_probe_set_bias(RID p_probe, float p_range) {}
	virtual float gi_probe_get_bias(RID p_probe) const { return 0; }
	virtual void gi_probe_set_normal_bias(RID p_probe, float p_range) {}
	virtual float gi_probe_get_normal_bias(RID p_probe) const { return 0; }
	virtual void gi_probe_set_propagation(RID p_probe, float p_range) {}
	virtual float gi_probe_get_propagation(RID p_probe) const { return 0; }
	virtual void gi_probe_set_interior(RID p_probe, bool p_enable) {}
	virtual bool gi_probe_is_interior(RID p_probe) const { return false; }
	virtual void gi_probe_set_compress(RID p_probe, bool p_enable) {}
	virtual bool gi_probe_is_compressed(RID p_probe) const { return false; }
	virtual uint32_t gi_probe_get_version(RID p_probe) { return 0; }
	virtual RID gi_probe_dynamic_data_create(int p_width, int p_height, int p_depth, GIProbeCompression p_compression) { return RID(); }
	virtual void gi_probe_dynamic_data_update(RID p_gi_probe_data, int p_depth_slice, int p_slice_count, int p_mipmap, const void *p_data) {}

	/* LIGHTMAP CAPTURE. Real storage now (godot-ports#34) -- dynamic-object
	   indirect lighting itself (per-pixel SH-style reconstruction) still
	   has no FF equivalent, but the underlying data is just 12 real
	   captured colors the engine already bakes for us (see
	   servers/visual/visual_server_scene.cpp's
	   _update_instance_lightmap_captures / _light_capture_voxel_cone_trace,
	   both real, backend-independent engine code that CALLS these storage
	   accessors directly -- lightmap_capture_get_octree_ptr() returning
	   nullptr here, as it did before #34, is a real null-deref waiting to
	   happen the moment any BakedLightmapData/GeometryInstance pairing
	   occurs, not merely an inert stub). RasterizerSceneGLFF's render_scene()
	   is what actually turns the resulting 12-color instance-side average
	   into a real GL_LIGHT_MODEL_AMBIENT override -- this struct only
	   needs to store what real engine code reads back through the
	   accessors below, static surface lightmapping (kept, a RasterizerScene
	   concern, not this) aside. */

	struct LightmapCapture : public RID_Data {
		AABB bounds;
		PoolVector<uint8_t> octree_data;
		PoolVector<LightmapCaptureOctree> octree_typed;
		Transform cell_space_transform;
		int cell_subdiv;
		float energy;
		bool interior;

		LightmapCapture() {
			cell_subdiv = 1;
			energy = 1.0;
			interior = false;
		}
	};
	mutable RID_Owner<LightmapCapture> lightmap_capture_data_owner;

	virtual RID lightmap_capture_create() { return lightmap_capture_data_owner.make_rid(memnew(LightmapCapture)); }
	virtual void lightmap_capture_set_bounds(RID p_capture, const AABB &p_bounds) {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND(!lc);
		lc->bounds = p_bounds;
	}
	virtual AABB lightmap_capture_get_bounds(RID p_capture) const {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND_V(!lc, AABB());
		return lc->bounds;
	}
	virtual void lightmap_capture_set_octree(RID p_capture, const PoolVector<uint8_t> &p_octree) {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND(!lc);
		lc->octree_data = p_octree;
		// Real engine code (_update_instance_lightmap_captures) reads
		// lightmap_capture_get_octree_ptr() as a typed
		// PoolVector<LightmapCaptureOctree>*, not the raw bytes -- convert
		// once here (not per-frame) via a plain memcpy reinterpretation,
		// exactly how BakedLightmapData's own save/load round-trip already
		// treats this same buffer (a flat array of the POD
		// LightmapCaptureOctree struct, no versioning/endian-swizzle layer
		// of its own).
		int count = p_octree.size() / sizeof(LightmapCaptureOctree);
		lc->octree_typed.resize(count);
		if (count > 0) {
			PoolVector<uint8_t>::Read r = p_octree.read();
			PoolVector<LightmapCaptureOctree>::Write w = lc->octree_typed.write();
			memcpy(w.ptr(), r.ptr(), count * sizeof(LightmapCaptureOctree));
		}
	}
	virtual PoolVector<uint8_t> lightmap_capture_get_octree(RID p_capture) const {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND_V(!lc, PoolVector<uint8_t>());
		return lc->octree_data;
	}
	virtual void lightmap_capture_set_octree_cell_transform(RID p_capture, const Transform &p_xform) {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND(!lc);
		lc->cell_space_transform = p_xform;
	}
	virtual Transform lightmap_capture_get_octree_cell_transform(RID p_capture) const {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND_V(!lc, Transform());
		return lc->cell_space_transform;
	}
	virtual void lightmap_capture_set_octree_cell_subdiv(RID p_capture, int p_subdiv) {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND(!lc);
		lc->cell_subdiv = p_subdiv;
	}
	virtual int lightmap_capture_get_octree_cell_subdiv(RID p_capture) const {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND_V(!lc, 0);
		return lc->cell_subdiv;
	}
	virtual void lightmap_capture_set_energy(RID p_capture, float p_energy) {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND(!lc);
		lc->energy = p_energy;
	}
	virtual float lightmap_capture_get_energy(RID p_capture) const {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND_V(!lc, 0);
		return lc->energy;
	}
	virtual void lightmap_capture_set_interior(RID p_capture, bool p_interior) {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND(!lc);
		lc->interior = p_interior;
	}
	virtual bool lightmap_capture_is_interior(RID p_capture) const {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND_V(!lc, false);
		return lc->interior;
	}
	virtual const PoolVector<LightmapCaptureOctree> *lightmap_capture_get_octree_ptr(RID p_capture) const {
		LightmapCapture *lc = lightmap_capture_data_owner.getornull(p_capture);
		ERR_FAIL_COND_V(!lc, nullptr);
		return &lc->octree_typed;
	}

	/* PARTICLES (stub -- GPUParticles has no fixed-function path; this is
	   a content-authoring constraint (use CPUParticles instead), not
	   something this backend can bypass, see proposal §8.1) */

	struct Particles : public RID_Data {};
	mutable RID_Owner<Particles> particles_owner;

	virtual RID particles_create() { return particles_owner.make_rid(memnew(Particles)); }
	virtual void particles_set_emitting(RID p_particles, bool p_emitting) {}
	virtual bool particles_get_emitting(RID p_particles) { return false; }
	virtual void particles_set_amount(RID p_particles, int p_amount) {}
	virtual void particles_set_lifetime(RID p_particles, float p_lifetime) {}
	virtual void particles_set_one_shot(RID p_particles, bool p_one_shot) {}
	virtual void particles_set_pre_process_time(RID p_particles, float p_time) {}
	virtual void particles_set_explosiveness_ratio(RID p_particles, float p_ratio) {}
	virtual void particles_set_randomness_ratio(RID p_particles, float p_ratio) {}
	virtual void particles_set_custom_aabb(RID p_particles, const AABB &p_aabb) {}
	virtual void particles_set_speed_scale(RID p_particles, float p_scale) {}
	virtual void particles_set_use_local_coordinates(RID p_particles, bool p_enable) {}
	virtual void particles_set_process_material(RID p_particles, RID p_material) {}
	virtual void particles_set_fixed_fps(RID p_particles, int p_fps) {}
	virtual void particles_set_fractional_delta(RID p_particles, bool p_enable) {}
	virtual void particles_restart(RID p_particles) {}
	virtual bool particles_is_inactive(RID p_particles) const { return true; }
	virtual void particles_set_draw_order(RID p_particles, VS::ParticlesDrawOrder p_order) {}
	virtual void particles_set_draw_passes(RID p_particles, int p_count) {}
	virtual void particles_set_draw_pass_mesh(RID p_particles, int p_pass, RID p_mesh) {}
	virtual void particles_request_process(RID p_particles) {}
	virtual AABB particles_get_current_aabb(RID p_particles) { return AABB(); }
	virtual AABB particles_get_aabb(RID p_particles) const { return AABB(); }
	virtual void particles_set_emission_transform(RID p_particles, const Transform &p_transform) {}
	virtual int particles_get_draw_passes(RID p_particles) const { return 0; }
	virtual RID particles_get_draw_pass_mesh(RID p_particles, int p_pass) const { return RID(); }

	/* RENDER TARGET. GLFF has no FBO (see proposal §2), so there is no
	   real off-screen surface to render into -- the main viewport is
	   forced render-direct-to-screen (§4.3/§4.4a) and draws straight to
	   the window backbuffer, never touching any of this. But a
	   SubViewport used purely *as a texture* (ViewportContainer, camera
	   previews, minimaps, and the editor's own 3D panel -- confirmed via
	   SpatialEditorViewport wrapping a real Viewport in a
	   ViewportContainer) still needs SOMETHING real behind
	   render_target_get_texture(), or every consumer draws an untextured
	   (blank/white) quad -- this was the actual cause of godot-ports#28's
	   blank editor 3D viewport.
	   Fix: every "render target" here IS a real Texture (reusing
	   texture_create()/texture_allocate()'s existing GL_RGBA8 storage
	   allocation, not new code); RasterizerGLFF::set_current_render_target()
	   captures whatever was just drawn into the shared window backbuffer's
	   (0,0)-origin region via glCopyTexSubImage2D into that texture right
	   before the NEXT render target (or the final on-screen pass)
	   overwrites the same physical pixels -- see render_target_copy_to_texture()
	   below and the call site in rasterizer_glff.cpp. This works because
	   every render target already draws at glViewport(0,0,width,height)
	   (unchanged behavior), so capturing "whatever's currently at the
	   window's origin, sized to this target" is always exactly this
	   target's own just-rendered content, never another target's. */

	struct RenderTarget : public RID_Data {
		int width, height;
		RID texture;
		// The root viewport renders straight to the window; nothing samples
		// its texture, so skip capturing it.
		bool direct_to_screen;
		// Viewport::transparent_bg. 3D must not paint an opaque background
		// (environment colour, sky) over the transparent clear.
		bool transparent;
		// Framebuffer object (EXT_framebuffer_object): renders straight
		// into the texture instead of the window corner + copy. 0 when
		// unsupported, direct to screen, or incomplete.
		GLuint fbo = 0;
		GLuint depth_rb = 0;
		bool fbo_stencil = false;
		RenderTarget() {
			width = height = 0;
			direct_to_screen = false;
			transparent = false;
		}
	};
	mutable RID_Owner<RenderTarget> render_target_owner;

	// Set by RasterizerGLFF::set_current_render_target(). Everything that
	// maps 2D/viewport coordinates to the window (canvas projection,
	// scissor, restore_render_target) must use this target's size, not
	// the window's: a Viewport renders into the window's (0,0) corner at
	// its own size.
	RID current_render_target;
	Size2 get_current_target_size() const {
		RenderTarget *rt = render_target_owner.getornull(current_render_target);
		if (rt && rt->width > 0 && rt->height > 0) {
			return Size2(rt->width, rt->height);
		}
		return OS::get_singleton()->get_window_size();
	}
	bool is_current_target_transparent() const {
		RenderTarget *rt = render_target_owner.getornull(current_render_target);
		return rt && rt->transparent;
	}

	virtual RID render_target_create() {
		RenderTarget *rt = memnew(RenderTarget);
		rt->width = rt->height = 0;
		rt->texture = texture_create();
		Texture *tex = texture_owner.getornull(rt->texture);
		if (tex) {
			tex->active = true;
			tex->is_render_target = true;
		}
		return render_target_owner.make_rid(rt);
	}
	virtual void render_target_set_position(RID p_render_target, int p_x, int p_y) {}
	virtual void render_target_set_size(RID p_render_target, int p_width, int p_height) {
		RenderTarget *rt = render_target_owner.getornull(p_render_target);
		ERR_FAIL_COND(!rt);
		if (rt->width == p_width && rt->height == p_height) {
			return;
		}
		rt->width = p_width;
		rt->height = p_height;
		_render_target_allocate(rt);
		_render_target_update_fbo(rt);
	}
	// The target's texture storage. A target drawn straight to the screen
	// (the root viewport) never fills its texture: 1x1 until the flag is
	// turned off, instead of a window-sized RGBA8 texture (1 MB at 480x272).
	void _render_target_allocate(RenderTarget *p_rt) {
		if (p_rt->width <= 0 || p_rt->height <= 0) {
			return;
		}
		int pot_w = p_rt->direct_to_screen ? 1 : storage_size(p_rt->width);
		int pot_h = p_rt->direct_to_screen ? 1 : storage_size(p_rt->height);
		Texture *tex = texture_owner.getornull(p_rt->texture);
		if (tex && tex->gl_storage_allocated && (int)tex->gl_alloc_width == pot_w && (int)tex->gl_alloc_height == pot_h) {
			return;
		}
		texture_allocate(p_rt->texture, pot_w, pot_h, 0, Image::FORMAT_RGBA8, VS::TEXTURE_TYPE_2D, VS::TEXTURE_FLAG_FILTER);
		tex = texture_owner.getornull(p_rt->texture);
		if (tex) {
			tex->width = p_rt->width;
			tex->height = p_rt->height;
			tex->gl_alloc_width = pot_w;
			tex->gl_alloc_height = pot_h;
		}
	}
	// Framebuffer objects (see RenderTarget::fbo).
	static bool fbo_supported;
	static bool fbo_packed_depth_stencil;
	static GLuint bound_framebuffer;
	static void bind_framebuffer(GLuint p_fbo);
	// GL_ALPHA_BITS == 0: the window's alpha isn't kept by drawing, so a
	// viewport copied out of it gets its alpha rebuilt first.
	static bool rebuild_copied_alpha;
	void _render_target_rebuild_alpha(RenderTarget *p_rt);
	void _render_target_update_fbo(RenderTarget *p_rt);
	void _render_target_free_fbo(RenderTarget *p_rt);
	// Stencil shadows need a stencil buffer in the current target.
	bool current_target_has_stencil() const {
		RenderTarget *rt = render_target_owner.getornull(current_render_target);
		return !rt || !rt->fbo || rt->fbo_stencil;
	}

	// Called by RasterizerGLFF::set_current_render_target() right before
	// this target's shared backbuffer region gets overwritten by whatever
	// renders next -- see the RenderTarget comment above for why this is
	// the only correct place to do this capture under strict-GL-1.2's
	// no-FBO floor.
	void render_target_copy_to_texture(RID p_render_target) {
		RenderTarget *rt = render_target_owner.getornull(p_render_target);
		if (!rt || rt->width <= 0 || rt->height <= 0 || rt->direct_to_screen || rt->fbo) {
			return;
		}
		Texture *tex = texture_owner.getornull(rt->texture);
		if (!tex) {
			return;
		}
		// Drain any backlogged, unrelated GL errors first -- glGetError()
		// only ever returns the OLDEST unretrieved error, so without this
		// an error from some earlier, unrelated engine GL call would be
		// misattributed to this copy (a real gotcha already hit once
		// earlier this project, see feedback_opengl_graphics_debugging).
		// Bounded: a lost context can report errors forever.
		for (int i = 0; i < 32 && glGetError() != GL_NO_ERROR; i++) {
		}
		if (rebuild_copied_alpha) {
			_render_target_rebuild_alpha(rt);
		}
		glBindTexture(GL_TEXTURE_2D, tex->tex_id);
		// Only the real (logical, possibly non-POT) width/height is ever
		// populated -- see the gl_alloc_width/height comment on Texture
		// above for why the underlying storage may be larger.
		glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, rt->width, rt->height);
	}
	virtual RID render_target_get_texture(RID p_render_target) const {
		RenderTarget *rt = render_target_owner.getornull(p_render_target);
		ERR_FAIL_COND_V(!rt, RID());
		return rt->texture;
	}
	virtual uint32_t render_target_get_depth_texture_id(RID p_render_target) const { return 0; }
	virtual void render_target_set_external_texture(RID p_render_target, unsigned int p_texture_id, unsigned int p_depth_id) {}
	virtual void render_target_set_flag(RID p_render_target, RenderTargetFlags p_flag, bool p_value) {
		RenderTarget *rt = render_target_owner.getornull(p_render_target);
		ERR_FAIL_COND(!rt);
		if (p_flag == RENDER_TARGET_DIRECT_TO_SCREEN) {
			rt->direct_to_screen = p_value;
			Texture *tex = texture_owner.getornull(rt->texture);
			if (tex) {
				tex->rt_direct_to_screen = p_value;
			}
			_render_target_allocate(rt);
			_render_target_update_fbo(rt);
		} else if (p_flag == RENDER_TARGET_TRANSPARENT) {
			rt->transparent = p_value;
		}
	}
	virtual bool render_target_was_used(RID p_render_target) { return false; }
	virtual void render_target_clear_used(RID p_render_target) {}
	virtual void render_target_set_msaa(RID p_render_target, VS::ViewportMSAA p_msaa) {}
	virtual void render_target_set_use_fxaa(RID p_render_target, bool p_fxaa) {}
	virtual void render_target_set_use_debanding(RID p_render_target, bool p_debanding) {}
	virtual void render_target_set_sharpen_intensity(RID p_render_target, float p_intensity) {}

	/* CANVAS SHADOW / OCCLUDER (stub -- 2D dynamic light shadows dropped,
	   see proposal §5.1) */

	struct CanvasLightShadow : public RID_Data {};
	mutable RID_Owner<CanvasLightShadow> canvas_light_shadow_owner;
	virtual RID canvas_light_shadow_buffer_create(int p_width) { return canvas_light_shadow_owner.make_rid(memnew(CanvasLightShadow)); }

	struct CanvasOccluder : public RID_Data {};
	mutable RID_Owner<CanvasOccluder> canvas_occluder_owner;
	virtual RID canvas_light_occluder_create() { return canvas_occluder_owner.make_rid(memnew(CanvasOccluder)); }
	virtual void canvas_light_occluder_set_polylines(RID p_occluder, const PoolVector<Vector2> &p_lines) {}

	/* GENERIC */

	virtual VS::InstanceType get_base_type(RID p_rid) const;
	virtual bool free(RID p_rid);

	// godot-ports#22: this backend has zero GPU skinning capability at
	// all (no vertex shaders, period -- not a conditionally-constrained
	// case like GLES2's config.use_skeleton_software, which only needs
	// this on hardware with too few vertex uniform slots for bone
	// matrices). Flagging "skinning_fallback" here is the entire fix --
	// MeshInstance::_is_global_software_skinning_enabled()
	// (scene/3d/mesh_instance.cpp) checks exactly this via
	// VSG::storage->has_os_feature("skinning_fallback") and, once true,
	// its whole SoftwareSkinning mechanism re-skins vertices on the CPU
	// into a plain, ordinary ArrayMesh (bone/weight arrays stripped, no
	// skeleton ever attached to the VisualServer instance --
	// scene/3d/mesh_instance.cpp:358's render_mesh swap) that this
	// backend's existing mesh_add_surface()/render_scene() path already
	// renders correctly with zero further GLFF-side code -- confirmed by
	// reading the mechanism, not guessed.
	virtual bool has_os_feature(const String &p_feature) const {
		if (p_feature == "skinning_fallback") {
			return true;
		}
		// S3TC textures are uploaded compressed where the GPU supports it
		// (_texture_upload_compressed()), otherwise decompressed on the CPU
		// (_get_gl_format()), so their .s3tc.stex imports can be loaded.
		if (p_feature == "s3tc") {
			return texture_config.has_s3tc || Image::_image_decompress_bc != nullptr;
		}
		return false;
	}
	// Blend shapes (see Surface::blend_vertices): meshes whose weights
	// changed are re-blended once per frame, like GLES2's
	// update_dirty_blend_shapes().
	SelfList<Mesh>::List blend_update_list;
	void _mesh_queue_blend_update(Mesh *p_mesh);
	void _decode_blend_shapes(Surface *p_surface);
	// Decodes the tangent frame on first use; false without tangents.
	bool surface_ensure_tangents(Surface *p_surface);
	void _surface_store_blend_base(Surface *p_surface);
	void _mesh_apply_blend_shapes(Mesh *p_mesh);
	virtual void update_dirty_resources();
	virtual void set_debug_generate_wireframes(bool p_generate) {}
	virtual void render_info_begin_capture() {}
	virtual void render_info_end_capture() {}
	virtual int get_captured_render_info(VS::RenderInfo p_info) { return 0; }
	// Performance monitor counters (RENDER_*_IN_FRAME). Static so the
	// scene's file-static draw helpers can count without a storage pointer.
	// Accumulated during a frame, published in RasterizerGLFF::begin_frame().
	struct RenderInfo {
		uint32_t object_count;
		uint32_t draw_call_count;
		uint32_t material_switch_count;
		uint32_t surface_switch_count;
		uint32_t vertices_count;
		uint32_t _2d_item_count;
		uint32_t _2d_draw_call_count;
		void reset() {
			object_count = 0;
			draw_call_count = 0;
			material_switch_count = 0;
			surface_switch_count = 0;
			vertices_count = 0;
			_2d_item_count = 0;
			_2d_draw_call_count = 0;
		}
	};
	static RenderInfo render_info;
	static RenderInfo render_info_final;

	// Texture VRAM in use (all textures, render-target copies and the glow
	// capture). Not per-frame, so not part of RenderInfo. Vertex data is
	// drawn from client-side arrays (no VBOs), so it uses no VRAM.
	static uint64_t texture_mem_used;

	// Vertex buffers (GL 1.5 / ARB_vertex_buffer_object), see Surface::vbo.
	// The bound buffers are tracked here and kept at 0 outside mesh
	// surface draws, so every client-array path works unchanged.
	enum GLFFArray {
		GLFF_ARRAY_VERTEX,
		GLFF_ARRAY_NORMAL,
		GLFF_ARRAY_COLOR,
		GLFF_ARRAY_UV,
		GLFF_ARRAY_UV2,
	};
	static bool vbo_enabled;
	// Video memory as the driver reports it (MB), 0 when unknown.
	static int video_memory_mb;
	static GLuint bound_array_buffer;
	static GLuint bound_element_buffer;
	static uint64_t vertex_mem_used;
	static bool surface_ensure_vbo(Surface *p_surface);
	static void surface_free_vbo(Surface *p_surface);
	// CPU-side mesh memory, for platform memory reports: the arrays as the
	// VisualServer gave them (raw), the decoded arrays drawn from, blend
	// shapes (raw and decoded), and the vertex buffer copies.
	struct MeshMemory {
		uint64_t raw = 0;
		uint64_t decoded = 0;
		uint64_t blend = 0;
		uint64_t vbo = 0;
		int meshes = 0;
		int surfaces = 0;
		int vertices = 0;
	};
	MeshMemory get_mesh_memory() const;
	// Textures by GL storage size, largest first (memory reports).
	struct TextureMemory {
		String path;
		int width = 0;
		int height = 0;
		int alloc_width = 0;
		int alloc_height = 0;
		uint64_t bytes = 0;
		bool render_target = false;
	};
	Vector<TextureMemory> get_texture_list(int p_max) const;
	uint64_t get_texture_memory() const { return texture_mem_used; }
	// Estimated GL storage size for one allocation; mipmapped adds the
	// chain (~1/3). Drivers may pad RGB to 4 bytes; this counts 3.
	static uint64_t estimate_gl_mem(int p_width, int p_height, GLenum p_internal_format, bool p_mipmaps) {
		int bpp;
		switch (p_internal_format) {
			case GL_ALPHA:
			case GL_LUMINANCE:
				bpp = 1;
				break;
			case GL_LUMINANCE_ALPHA:
				bpp = 2;
				break;
			case GL_RGB:
				bpp = 3;
				break;
			case GL_RGBA4:
			case GL_RGB5:
			case GL_RGB5_A1:
				bpp = 2;
				break;
			default:
				bpp = 4;
				break;
		}
		uint64_t size = (uint64_t)p_width * (uint64_t)p_height * bpp;
		return p_mipmaps ? size * 4 / 3 : size;
	}
	static void track_texture_mem(uint64_t &r_current, uint64_t p_new) {
		texture_mem_used -= MIN(r_current, texture_mem_used);
		texture_mem_used += p_new;
		r_current = p_new;
	}

	virtual uint64_t get_render_info(VS::RenderInfo p_info) {
		switch (p_info) {
			case VS::INFO_OBJECTS_IN_FRAME:
				return render_info_final.object_count;
			case VS::INFO_VERTICES_IN_FRAME:
				return render_info_final.vertices_count;
			case VS::INFO_MATERIAL_CHANGES_IN_FRAME:
				return render_info_final.material_switch_count;
			case VS::INFO_SHADER_CHANGES_IN_FRAME:
				return 0; // No shaders.
			case VS::INFO_SURFACE_CHANGES_IN_FRAME:
				return render_info_final.surface_switch_count;
			case VS::INFO_DRAW_CALLS_IN_FRAME:
				return render_info_final.draw_call_count;
			case VS::INFO_2D_ITEMS_IN_FRAME:
				return render_info_final._2d_item_count;
			case VS::INFO_2D_DRAW_CALLS_IN_FRAME:
				return render_info_final._2d_draw_call_count;
			case VS::INFO_VIDEO_MEM_USED:
				return texture_mem_used + vertex_mem_used;
			case VS::INFO_TEXTURE_MEM_USED:
				return texture_mem_used;
			case VS::INFO_VERTEX_MEM_USED:
				return vertex_mem_used;
			default:
				return 0;
		}
	}
	virtual String get_video_adapter_name() const;
	virtual String get_video_adapter_vendor() const;

	void initialize();
	void finalize();

	RasterizerStorageGLFF();
	~RasterizerStorageGLFF();
};

// Counted draw wrappers: every glDrawArrays/glDrawElements in the 3D and
// 2D renderers goes through these so the Performance monitors see them.
// 3D counts include shadow volumes, skybox and glow passes.
static _FORCE_INLINE_ void glff_draw_arrays(GLenum p_mode, GLint p_first, GLsizei p_count) {
	RasterizerStorageGLFF::render_info.draw_call_count++;
	RasterizerStorageGLFF::render_info.vertices_count += p_count;
	glDrawArrays(p_mode, p_first, p_count);
}
static _FORCE_INLINE_ void glff_draw_elements(GLenum p_mode, GLsizei p_count, GLenum p_type, const GLvoid *p_indices) {
	RasterizerStorageGLFF::render_info.draw_call_count++;
	RasterizerStorageGLFF::render_info.vertices_count += p_count;
	glDrawElements(p_mode, p_count, p_type, p_indices);
}
// Binds a texture for drawing, uploading it first if its upload was
// deferred (Texture::upload_pending). Use for every texture GLFF samples.
// Surface::colors packing (bytes r, g, b, a).
static _FORCE_INLINE_ uint32_t glff_pack_rgba8(const Color &p_color) {
	uint32_t v;
	uint8_t *b = (uint8_t *)&v;
	b[0] = (uint8_t)CLAMP(p_color.r * 255.0f + 0.5f, 0.0f, 255.0f);
	b[1] = (uint8_t)CLAMP(p_color.g * 255.0f + 0.5f, 0.0f, 255.0f);
	b[2] = (uint8_t)CLAMP(p_color.b * 255.0f + 0.5f, 0.0f, 255.0f);
	b[3] = (uint8_t)CLAMP(p_color.a * 255.0f + 0.5f, 0.0f, 255.0f);
	return v;
}
static _FORCE_INLINE_ Color glff_unpack_rgba8(uint32_t p_value) {
	const uint8_t *b = (const uint8_t *)&p_value;
	return Color(b[0] / 255.0f, b[1] / 255.0f, b[2] / 255.0f, b[3] / 255.0f);
}

static _FORCE_INLINE_ void glff_bind_texture(RasterizerStorageGLFF::Texture *p_texture) {
	if (p_texture->upload_pending) {
		RasterizerStorageGLFF::singleton->texture_upload_pending(p_texture);
	}
	glBindTexture(GL_TEXTURE_2D, p_texture->tex_id);
}

// Buffer binding, tracked (see RasterizerStorageGLFF::vbo_enabled).
static _FORCE_INLINE_ void glff_bind_array_buffer(GLuint p_buffer) {
	if (RasterizerStorageGLFF::vbo_enabled && RasterizerStorageGLFF::bound_array_buffer != p_buffer) {
		glBindBuffer(GL_ARRAY_BUFFER, p_buffer);
		RasterizerStorageGLFF::bound_array_buffer = p_buffer;
	}
}
static _FORCE_INLINE_ void glff_bind_element_buffer(GLuint p_buffer) {
	if (RasterizerStorageGLFF::vbo_enabled && RasterizerStorageGLFF::bound_element_buffer != p_buffer) {
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, p_buffer);
		RasterizerStorageGLFF::bound_element_buffer = p_buffer;
	}
}
// Pointer for a gl*Pointer() call on client memory.
static _FORCE_INLINE_ const GLvoid *glff_client_ptr(const void *p_ptr) {
	glff_bind_array_buffer(0);
	return p_ptr;
}
// Pointer for a gl*Pointer() call on one of a mesh surface's arrays: an
// offset into its vertex buffer when it has one (bound here), otherwise
// p_client.
static _FORCE_INLINE_ const GLvoid *glff_surface_ptr(RasterizerStorageGLFF::Surface *p_surface, RasterizerStorageGLFF::GLFFArray p_array, const void *p_client) {
	if (RasterizerStorageGLFF::surface_ensure_vbo(p_surface)) {
		glff_bind_array_buffer(p_surface->vbo);
		return (const GLvoid *)(uintptr_t)p_surface->vbo_offset[p_array];
	}
	glff_bind_array_buffer(0);
	return p_client;
}
// Stride for that gl*Pointer() call: the vertex buffer's arrays are
// interleaved (see surface_ensure_vbo()), client arrays packed (0).
static _FORCE_INLINE_ GLsizei glff_surface_stride(RasterizerStorageGLFF::Surface *p_surface, RasterizerStorageGLFF::GLFFArray p_array) {
	return RasterizerStorageGLFF::surface_ensure_vbo(p_surface) ? (GLsizei)p_surface->vbo_stride[p_array] : 0;
}
// Draws a mesh surface with the pointers set up, from its index buffer
// when it has one, then unbinds both buffers.
static _FORCE_INLINE_ void glff_draw_surface(RasterizerStorageGLFF::Surface *p_surface, GLenum p_primitive, const void *p_client_indices) {
	if (p_surface->index_count > 0) {
		GLenum index_type = (p_surface->vertex_count >= (1 << 16)) ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
		if (RasterizerStorageGLFF::surface_ensure_vbo(p_surface) && p_surface->ibo) {
			glff_bind_element_buffer(p_surface->ibo);
			glff_draw_elements(p_primitive, p_surface->index_count, index_type, nullptr);
		} else {
			glff_bind_element_buffer(0);
			glff_draw_elements(p_primitive, p_surface->index_count, index_type, p_client_indices);
		}
	} else {
		glff_draw_arrays(p_primitive, 0, p_surface->vertex_count);
	}
	glff_bind_array_buffer(0);
	glff_bind_element_buffer(0);
}
static _FORCE_INLINE_ void glff_canvas_draw_arrays(GLenum p_mode, GLint p_first, GLsizei p_count) {
	RasterizerStorageGLFF::render_info._2d_draw_call_count++;
	glDrawArrays(p_mode, p_first, p_count);
}
static _FORCE_INLINE_ void glff_canvas_draw_elements(GLenum p_mode, GLsizei p_count, GLenum p_type, const GLvoid *p_indices) {
	RasterizerStorageGLFF::render_info._2d_draw_call_count++;
	glDrawElements(p_mode, p_count, p_type, p_indices);
}

#endif // RASTERIZER_STORAGE_GLFF_H
