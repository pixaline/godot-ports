#ifndef RASTERIZER_SCENE_GLFF_H
#define RASTERIZER_SCENE_GLFF_H

#include "core/local_vector.h"
#include "core/rid.h"
#include "servers/visual/rasterizer.h"

// Same platform GL header indirection rasterizer_storage_glff.h uses --
// needed here too now that this header declares a real GLuint field
// (glow_capture_tex) rather than a hand-picked stand-in type.
#include "platform_config.h"
#include GLES2_INCLUDE_H

// 3D scene renderer for the GLFF (OpenGL 1.2 fixed-function) driver.
// render_scene() (see .cpp) is Phase 3's real mesh/material/lighting path:
// walks p_cull_result, decodes each RasterizerStorageGLFF::Surface's
// pre-decoded plain vertex arrays into glVertexPointer/etc., maps albedo
// color/texture from RasterizerStorageGLFF::Material, and drives
// GL_LIGHT0-7 from real Light storage. Multi-pass lightmap blending (#16)
// and shadows are not built here -- see the .cpp's render_scene() comment
// for the full list of what's deliberately out of scope. Everything below
// that a later phase will eventually flesh out is a minimal but
// RID-correct stub (real RID_Owner-backed create/free, no-op setters)
// rather than a bare RID()-returning placeholder, so the object lifecycle
// is safe to extend incrementally.

class RasterizerStorageGLFF;

class RasterizerSceneGLFF : public RasterizerScene {
public:
	RasterizerStorageGLFF *storage;

	/* SHADOW ATLAS (stub -- dynamic shadows dropped, see proposal §8.1) */

	struct ShadowAtlas : public RID_Data {};
	mutable RID_Owner<ShadowAtlas> shadow_atlas_owner;

	virtual RID shadow_atlas_create() { return shadow_atlas_owner.make_rid(memnew(ShadowAtlas)); }
	virtual void shadow_atlas_set_size(RID p_atlas, int p_size) {}
	virtual void shadow_atlas_set_quadrant_subdivision(RID p_atlas, int p_quadrant, int p_subdivision) {}
	virtual bool shadow_atlas_update_light(RID p_atlas, RID p_light_intance, float p_coverage, uint64_t p_light_version) { return false; }
	virtual int get_directional_light_shadow_size(RID p_light_intance) { return 0; }
	virtual void set_directional_shadow_count(int p_count) {}

	/* ENVIRONMENT -- minimal real storage for background color/ambient
	   (Phase 3 will read these for the clear-color/ambient-light path);
	   everything shader-only (sky, glow, SSAO/SSR, tonemap, DOF, fog
	   gradient/adjustment) is a no-op, see proposal §5.1/§8.1 */

	struct Environment : public RID_Data {
		VS::EnvironmentBG bg_mode;
		Color bg_color;
		float bg_energy;
		Color ambient_color;
		float ambient_energy;
		float ambient_sky_contribution;
		// Adjustments: brightness and contrast are drawn
		// (_draw_adjustments()); saturation and the colour ramp are not.
		bool adjustments_enabled;
		float adjustments_brightness;
		float adjustments_contrast;
		int canvas_max_layer;
		// godot-ports#30: real panorama-sky RID, drawn as an ordinary
		// textured skybox (see render_scene()'s _draw_skybox() call) when
		// bg_mode is ENV_BG_SKY/ENV_BG_COLOR_SKY and this is valid.
		RID sky;
		// godot-ports#31: real glow/bloom (see render_scene()'s
		// _draw_glow() call) via the classic fixed-function-era
		// "downsample capture + bilinear-upsample additive blend"
		// technique -- only enable/intensity are read, the rest of
		// environment_set_glow()'s many HDR/quality params have no
		// fixed-function equivalent and are ignored (this backend has no
		// HDR pipeline at all).
		bool glow_enabled;
		float glow_intensity;
		// Used to derive one overall glow amount and blend mode (see
		// _get_glow_amount()); still no per-pixel threshold.
		int glow_level_flags;
		float glow_strength;
		float glow_bloom;
		VS::EnvironmentGlowBlendMode glow_blend_mode;
		float glow_hdr_threshold;
		float glow_hdr_scale;

		// Depth fog, drawn with GL_FOG (see _fog_begin() in
		// rasterizer_scene_glff.cpp). Height fog and transmit are stored
		// but not drawn.
		bool fog_enabled;
		Color fog_color; // alpha is the density
		Color fog_sun_color;
		float fog_sun_amount;
		bool fog_depth_enabled;
		float fog_depth_begin;
		float fog_depth_end; // 0 = camera far
		float fog_depth_curve;
		bool fog_height_enabled;
		float fog_height_min;
		float fog_height_max;
		float fog_height_curve;

		Environment() {
			bg_mode = VS::ENV_BG_CLEAR_COLOR;
			bg_energy = 1.0;
			ambient_energy = 1.0;
			ambient_sky_contribution = 0.0;
			adjustments_enabled = false;
			adjustments_brightness = 1.0;
			adjustments_contrast = 1.0;
			canvas_max_layer = 0;
			glow_enabled = false;
			glow_intensity = 1.0;
			// Godot's Environment defaults: levels 3 and 5.
			glow_level_flags = (1 << 2) | (1 << 4);
			glow_strength = 1.0;
			glow_bloom = 0.0;
			glow_blend_mode = VS::GLOW_BLEND_MODE_SOFTLIGHT;
			fog_enabled = false;
			fog_color = Color(0.5, 0.5, 0.5);
			fog_sun_color = Color(0.8, 0.8, 0.0);
			fog_sun_amount = 0.0;
			fog_depth_enabled = true;
			fog_depth_begin = 10.0;
			fog_depth_end = 0.0;
			fog_depth_curve = 1.0;
			fog_height_enabled = false;
			fog_height_min = 0.0;
			fog_height_max = 100.0;
			fog_height_curve = 1.0;
			glow_hdr_threshold = 1.0;
			glow_hdr_scale = 2.0;
		}
	};
	mutable RID_Owner<Environment> environment_owner;

	virtual RID environment_create() { return environment_owner.make_rid(memnew(Environment)); }
	virtual void environment_set_background(RID p_env, VS::EnvironmentBG p_bg) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->bg_mode = p_bg;
	}
	virtual void environment_set_sky(RID p_env, RID p_sky) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->sky = p_sky;
	}
	virtual void environment_set_sky_custom_fov(RID p_env, float p_scale) {}
	virtual void environment_set_sky_orientation(RID p_env, const Basis &p_orientation) {}
	virtual void environment_set_bg_color(RID p_env, const Color &p_color) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->bg_color = p_color;
	}
	virtual void environment_set_bg_energy(RID p_env, float p_energy) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->bg_energy = p_energy;
	}
	virtual void environment_set_canvas_max_layer(RID p_env, int p_max_layer) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->canvas_max_layer = p_max_layer;
	}
	virtual void environment_set_ambient_light(RID p_env, const Color &p_color, float p_energy = 1.0, float p_sky_contribution = 0.0) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->ambient_color = p_color;
		e->ambient_energy = p_energy;
		e->ambient_sky_contribution = p_sky_contribution;
	}
	virtual void environment_set_camera_feed_id(RID p_env, int p_camera_feed_id) {}
	virtual void environment_set_dof_blur_near(RID p_env, bool p_enable, float p_distance, float p_transition, float p_far_amount, VS::EnvironmentDOFBlurQuality p_quality) {}
	virtual void environment_set_dof_blur_far(RID p_env, bool p_enable, float p_distance, float p_transition, float p_far_amount, VS::EnvironmentDOFBlurQuality p_quality) {}
	virtual void environment_set_glow_map(RID p_env, float p_glow_map_strength, RID p_glow_map) {}
	virtual void environment_set_glow(RID p_env, bool p_enable, int p_level_flags, float p_intensity, float p_strength, float p_bloom_threshold, VS::EnvironmentGlowBlendMode p_blend_mode, float p_hdr_bleed_threshold, float p_hdr_bleed_scale, float p_hdr_luminance_cap, bool p_bicubic_upscale, bool p_high_quality) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->glow_enabled = p_enable;
		e->glow_intensity = p_intensity;
		e->glow_level_flags = p_level_flags;
		e->glow_strength = p_strength;
		e->glow_bloom = p_bloom_threshold;
		e->glow_blend_mode = p_blend_mode;
		e->glow_hdr_threshold = p_hdr_bleed_threshold;
		e->glow_hdr_scale = p_hdr_bleed_scale;
	}
	virtual void environment_set_fog(RID p_env, bool p_enable, float p_begin, float p_end, RID p_gradient_texture) {}
	virtual void environment_set_ssr(RID p_env, bool p_enable, int p_max_steps, float p_fade_int, float p_fade_out, float p_depth_tolerance, bool p_roughness) {}
	virtual void environment_set_ssao(RID p_env, bool p_enable, float p_radius, float p_intensity, float p_radius2, float p_intensity2, float p_bias, float p_light_affect, float p_ao_channel_affect, const Color &p_color, VS::EnvironmentSSAOQuality p_quality, VS::EnvironmentSSAOBlur p_blur, float p_bilateral_sharpness) {}
	virtual void environment_set_tonemap(RID p_env, VS::EnvironmentToneMapper p_tone_mapper, float p_exposure, float p_white, bool p_auto_exposure, float p_min_luminance, float p_max_luminance, float p_auto_exp_speed, float p_auto_exp_scale) {}
	virtual void environment_set_adjustment(RID p_env, bool p_enable, float p_brightness, float p_contrast, float p_saturation, RID p_ramp) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->adjustments_enabled = p_enable;
		e->adjustments_brightness = p_brightness;
		e->adjustments_contrast = p_contrast;
	}
	virtual void environment_set_fog(RID p_env, bool p_enable, const Color &p_color, const Color &p_sun_color, float p_sun_amount) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->fog_enabled = p_enable;
		e->fog_color = p_color;
		e->fog_sun_color = p_sun_color;
		e->fog_sun_amount = p_sun_amount;
	}
	virtual void environment_set_fog_depth(RID p_env, bool p_enable, float p_depth_begin, float p_depth_end, float p_depth_curve, bool p_transmit, float p_transmit_curve) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->fog_depth_enabled = p_enable;
		e->fog_depth_begin = p_depth_begin;
		e->fog_depth_end = p_depth_end;
		e->fog_depth_curve = p_depth_curve;
	}
	virtual void environment_set_fog_height(RID p_env, bool p_enable, float p_min_height, float p_max_height, float p_height_curve) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND(!e);
		e->fog_height_enabled = p_enable;
		e->fog_height_min = p_min_height;
		e->fog_height_max = p_max_height;
		e->fog_height_curve = p_height_curve;
	}
	virtual bool is_environment(RID p_env) { return environment_owner.owns(p_env); }
	virtual VS::EnvironmentBG environment_get_background(RID p_env) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND_V(!e, VS::ENV_BG_CLEAR_COLOR);
		return e->bg_mode;
	}
	virtual int environment_get_canvas_max_layer(RID p_env) {
		Environment *e = environment_owner.getornull(p_env);
		ERR_FAIL_COND_V(!e, 0);
		return e->canvas_max_layer;
	}

	/* LIGHT INSTANCE -- minimal real transform storage; per-vertex
	   GL_LIGHT0-7 application from this is Phase 3's job */

	struct LightInstance : public RID_Data {
		RID light;
		Transform transform;
		// Shadow casters the engine culled for this light since the last
		// render_scene() (render_shadow(), directional lights), so casters
		// outside the view still go into the shadow map.
		LocalVector<InstanceBase *> shadow_casters;
		uint64_t shadow_casters_tag = 0;
	};
	mutable RID_Owner<LightInstance> light_instance_owner;

	virtual RID light_instance_create(RID p_light) {
		LightInstance *li = memnew(LightInstance);
		li->light = p_light;
		return light_instance_owner.make_rid(li);
	}
	virtual void light_instance_set_transform(RID p_light_instance, const Transform &p_transform) {
		LightInstance *li = light_instance_owner.getornull(p_light_instance);
		ERR_FAIL_COND(!li);
		li->transform = p_transform;
	}
	virtual void light_instance_set_shadow_transform(RID p_light_instance, const CameraMatrix &p_projection, const Transform &p_transform, float p_far, float p_split, int p_pass, float p_bias_scale = 1.0) {}
	virtual void light_instance_mark_visible(RID p_light_instance) {}

	/* REFLECTION ATLAS / PROBE INSTANCE (stub -- reflection probes
	   dropped, see proposal §8.1) */

	struct ReflectionAtlas : public RID_Data {};
	mutable RID_Owner<ReflectionAtlas> reflection_atlas_owner;
	virtual RID reflection_atlas_create() { return reflection_atlas_owner.make_rid(memnew(ReflectionAtlas)); }
	virtual void reflection_atlas_set_size(RID p_ref_atlas, int p_size) {}
	virtual void reflection_atlas_set_subdivision(RID p_ref_atlas, int p_subdiv) {}

	// Reflection probes: each face is rendered into the window's corner
	// (no FBOs) and copied into a cube map (render_scene() with
	// p_reflection_probe). Needs cube maps and reflection-map texgen.
	struct ReflectionProbeInstance : public RID_Data {
		RID probe;
		Transform transform;
		GLuint cube = 0;
		int size = 0;
		int levels = 1;
		uint32_t faces_done = 0;
		bool rendered = false;
		uint64_t mem = 0;
	};
	mutable RID_Owner<ReflectionProbeInstance> reflection_probe_instance_owner;
	bool reflection_probes_enabled;
	// Framebuffer object for probe faces (one, shared; the cube face is
	// attached per pass). Without it faces render in the window corner.
	GLuint probe_fbo = 0;
	GLuint probe_depth_rb = 0;
	int probe_fbo_size = 0;
	bool probe_fbo_stencil = false;
	bool _probe_fbo_bind(ReflectionProbeInstance *p_probe, int p_face);
	virtual RID reflection_probe_instance_create(RID p_probe) {
		ReflectionProbeInstance *rpi = memnew(ReflectionProbeInstance);
		rpi->probe = p_probe;
		return reflection_probe_instance_owner.make_rid(rpi);
	}
	virtual void reflection_probe_instance_set_transform(RID p_instance, const Transform &p_transform) {
		ReflectionProbeInstance *rpi = reflection_probe_instance_owner.getornull(p_instance);
		ERR_FAIL_COND(!rpi);
		rpi->transform = p_transform;
	}
	virtual void reflection_probe_release_atlas_index(RID p_instance) {}
	virtual bool reflection_probe_instance_needs_redraw(RID p_instance);
	virtual bool reflection_probe_instance_has_reflection(RID p_instance) {
		ReflectionProbeInstance *rpi = reflection_probe_instance_owner.getornull(p_instance);
		return rpi && rpi->rendered;
	}
	virtual bool reflection_probe_instance_begin_render(RID p_instance, RID p_reflection_atlas);
	virtual bool reflection_probe_instance_postprocess_step(RID p_instance) {
		ReflectionProbeInstance *rpi = reflection_probe_instance_owner.getornull(p_instance);
		if (rpi && rpi->faces_done == 0x3F) {
			rpi->rendered = true;
		}
		return true;
	}

	/* GI PROBE INSTANCE (stub -- dropped, see proposal §8.1) */

	struct GIProbeInstance : public RID_Data {};
	mutable RID_Owner<GIProbeInstance> gi_probe_instance_owner;
	virtual RID gi_probe_instance_create() { return gi_probe_instance_owner.make_rid(memnew(GIProbeInstance)); }
	virtual void gi_probe_instance_set_light_data(RID p_probe, RID p_base, RID p_data) {}
	virtual void gi_probe_instance_set_transform_to_data(RID p_probe, const Transform &p_xform) {}
	virtual void gi_probe_instance_set_bounds(RID p_probe, const Vector3 &p_bounds) {}

	/* FRAME */

	virtual void render_scene(const Transform &p_cam_transform, const CameraMatrix &p_cam_projection, const int p_eye, bool p_cam_ortogonal, InstanceBase **p_cull_result, int p_cull_count, RID *p_light_cull_result, int p_light_cull_count, RID *p_reflection_probe_cull_result, int p_reflection_probe_cull_count, RID p_environment, RID p_shadow_atlas, RID p_reflection_atlas, RID p_reflection_probe, int p_reflection_probe_pass);
	// Counts render_scene() calls; see LightInstance::shadow_casters.
	uint64_t render_scene_tag = 1;
	virtual void render_shadow(RID p_light, RID p_shadow_atlas, int p_pass, InstanceBase **p_cull_result, int p_cull_count);

	virtual void set_scene_pass(uint64_t p_pass) {}
	virtual void set_debug_draw_mode(VS::ViewportDebugDraw p_debug_draw) {}

	virtual bool free(RID p_rid);

	// Real hardware capability, detected once at initialize() by scanning
	// GL_EXTENSIONS -- ARB_multitexture/ARB_texture_env_combine/
	// ARB_texture_env_dot3 are all optional under this backend's strict
	// GL 1.2 floor (see proposal §2), confirmed present on every chip
	// this project has hardware-verified except Rage Pro (no dot3 at
	// all) and Rage 128 (multitexture+combine, no dot3) -- see the
	// godot-ports#25 research this FixedFunctionMaterial authoring
	// surface (godot-ports#35) exists to expose. A FixedFunctionMaterial
	// asking for Combine/Dot3 on hardware that lacks it degrades to
	// GL_MODULATE on that unit rather than emitting an invalid enum.
	bool has_multitexture;
	bool has_texture_env_combine;
	bool has_texture_env_dot3;
	// ATI_texture_env_combine3 (MODULATE_ADD) and the single-pass
	// lightmap / emission texture setting (see render_scene()).
	bool has_texture_env_combine3;
	bool single_pass_combine;

	// Real max texture units this GL context actually supports (queried
	// via glGetIntegerv(GL_MAX_TEXTURE_UNITS) when has_multitexture, else
	// 1) -- render_scene() never issues a unit beyond this regardless of
	// what a FixedFunctionMaterial or its project target-GPU tier declare.
	int max_texture_units;
	// Normal maps: Dot3 combiners, a normalization cube map and 5 texture
	// units (see _setup_dot3_units() in rasterizer_scene_glff.cpp).
	bool has_cube_map;
	bool normal_maps_enabled;
	GLuint normalization_cube_tex;
	// Sky reflections (rendering/quality/gl_fixed_function/sky_reflections).
	bool sky_reflections_enabled;

	// GL_REFLECTION_MAP texgen -- core since GL 1.3, also available as
	// GL_NV_texgen_reflection on older hardware (godot-ports#25/#32
	// research). GL_SPHERE_MAP/GL_OBJECT_LINEAR/GL_EYE_LINEAR texgen are
	// all core since GL 1.0 and need no capability gate.
	bool has_texgen_reflection_map;

	// godot-ports#31: GL_SGIS_generate_mipmap (promoted to core
	// GL_GENERATE_MIPMAP in GL 1.4, same token value 0x8191) -- confirmed
	// present in our G4/RV250 GL_EXTENSIONS capture. Used by _draw_glow()
	// to get a real blurred-and-downsampled capture of the just-rendered
	// frame "for free" from the driver's own mip-chain generation,
	// instead of a real multi-pass blur kernel.
	bool has_generate_mipmap;
	// Lazily allocated on first real glow use; a persistent GL texture
	// name recaptured every frame via glCopyTexImage2D, not per-mesh
	// storage (this is a whole-framebuffer post-process, not scene
	// content), so it doesn't belong in RasterizerStorageGLFF's
	// Texture/RID_Owner bookkeeping. Real GLuint now that this header
	// pulls in the platform GL headers (see include above) -- GLuint is
	// NOT a portable-size guarantee across SDKs (Tiger's 10.4u.sdk types
	// it as unsigned long, Leopard's 10.5.sdk as unsigned int), so it must
	// come from the real per-platform header rather than a hardcoded
	// stand-in type picked to match just one SDK.
	GLuint glow_capture_tex;
	// The glow_capture_tex's real allocated size -- ROUNDED UP TO A POWER
	// OF TWO. This driver (G4/RV250, a 2002-era chip) rejects a direct
	// glCopyTexImage2D at the viewport's actual (non-POT) size with
	// GL_INVALID_VALUE -- confirmed live via glGetError() during
	// development, not a spec assumption. The fix is the classic one:
	// allocate the texture once at POT size via glTexImage2D, then update
	// just the used (bottom-left) sub-rectangle every frame via
	// glCopyTexSubImage2D (which has no such POT requirement), sampling
	// only that sub-rectangle's UV range thereafter. Re-allocated whenever
	// the real viewport size changes (e.g. window resize).
	int glow_capture_pot_w;
	int glow_capture_pot_h;
	uint64_t glow_capture_mem;

	// Scratch per-vertex UVs for hard triplanar, rebuilt per draw (see
	// _build_triplanar_uvs() in the .cpp).
	PoolVector<Vector2> triplanar_uvs;

	// godot-ports#31: whole-framebuffer glow/bloom via the classic
	// fixed-function-era "downsample capture + forced-small-mip + additive
	// upsample" technique -- see the .cpp definition for the full
	// walkthrough. Called from render_scene() right before its final
	// client-state cleanup, so it captures the fully-composited opaque+
	// blended scene (but not the 2D canvas pass, which runs after
	// render_scene() returns).
	static float _get_glow_amount(const Environment *p_env);
	void _draw_glow(float p_amount, VS::EnvironmentGlowBlendMode p_blend_mode, const Environment *p_env = nullptr);

	// Glow through framebuffer objects (see _glow_fbo_blur()): two RGB
	// textures at a quarter of the capture's size; [0] ends up blurred
	// and mipmapped, one mip per glow level.
	bool glow_fbo_enabled = true;
	bool instance_batching_enabled = true;

	// Shadow maps for the primary directional light (ARB_depth_texture +
	// ARB_shadow + framebuffer objects); stencil volumes otherwise. See
	// _render_shadow_map() in the .cpp.
	bool shadow_maps_supported = false;
	bool shadow_maps_enabled = false;
	// Stencil shadow volumes where shadow maps aren't used: CPU-built
	// silhouettes plus a relight pass, often the largest cost of a frame on
	// slow CPUs (rendering/quality/gl_fixed_function/stencil_shadows).
	bool stencil_shadows_enabled = true;
	int shadow_map_size = 1024;
	GLuint shadow_map_tex = 0;
	GLuint shadow_map_fbo = 0;
	GLuint shadow_map_dummy_rb = 0;
	bool shadow_map_fbo_ok = false;
	uint64_t shadow_map_mem = 0;
	bool _shadow_map_prepare();
	bool _render_shadow_map(const Transform &p_light_xform, float p_max_distance, const Transform &p_cam_transform, const CameraMatrix &p_cam_projection, InstanceBase *const *p_casters, int p_caster_count, CameraMatrix &r_world_to_shadow);
	GLuint glow_fbo[2] = { 0, 0 };
	GLuint glow_fbo_tex[2] = { 0, 0 };
	int glow_fbo_w = 0;
	int glow_fbo_h = 0;
	bool glow_fbo_ok = false;
	uint64_t glow_fbo_mem = 0;
	bool _glow_fbo_prepare(int p_w, int p_h);
	bool _glow_fbo_blur(const Environment *p_env, int p_pot_w, int p_pot_h, int p_vp_w, int p_vp_h, float p_u_max, float p_v_max, Vector2 &r_content_uv);
	void _draw_adjustments(float p_brightness, float p_contrast, bool p_keep_alpha);

	void initialize();

	RasterizerSceneGLFF();
	~RasterizerSceneGLFF();
};

#endif // RASTERIZER_SCENE_GLFF_H
