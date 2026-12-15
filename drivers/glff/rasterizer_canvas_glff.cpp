#include "rasterizer_canvas_glff.h"

#include "core/local_vector.h"
#include "core/os/os.h"
#include "core/project_settings.h"
#include "rasterizer_scene_glff.h"
#include "rasterizer_storage_glff.h"

// Normal (mix) 2D blending. In a transparent Viewport the destination
// alpha must accumulate coverage (GLES2: alpha blended with ONE,
// ONE_MINUS_SRC_ALPHA), or semi-transparent 2D comes out too transparent;
// that needs glBlendFuncSeparate (GL 1.4).
static void _canvas_set_mix_blend(RasterizerStorageGLFF *p_storage) {
	if (RasterizerStorageGLFF::blend_func_separate_supported && p_storage->is_current_target_transparent()) {
		glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	} else {
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	}
}

void RasterizerCanvasGLFF::canvas_begin() {
	// A plain glLoadIdentity() here left the projection matrix mapping only
	// NDC [-1,1] -- real CanvasItem geometry is in pixel coordinates (e.g.
	// a 16x16 icon at (625,5)), so it was being clipped away entirely, not
	// just misplaced. This maps window pixel space to NDC directly, with Y
	// flipped since screen space grows downward and GL NDC grows upward.
	// Current render target's size, not the window's -- see
	// RasterizerStorageGLFF::get_current_target_size().
	Size2 target_size = storage->get_current_target_size();
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, target_size.width, target_size.height, 0, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_LIGHTING);
	// 2D draws from client memory only.
	glff_bind_array_buffer(0);
	glff_bind_element_buffer(0);

	// 3D can leave per-surface state behind (alpha scissor's alpha test,
	// FixedFunctionMaterial texgen/combiners/extra units, ...). Which
	// surface drew last changes with sorting, so a leak shows up in 2D as
	// items with alpha flickering. Reset everything 2D relies on.
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_FOG);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_COLOR_MATERIAL);
	glDisable(GL_POLYGON_OFFSET_FILL);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glBlendEquation(GL_FUNC_ADD);
	int units = (scene_render && scene_render->has_multitexture) ? MAX(scene_render->max_texture_units, 1) : 1;
	for (int i = units - 1; i >= 0; i--) {
		if (units > 1) {
			glActiveTexture(GL_TEXTURE0 + i);
		}
		glDisable(GL_TEXTURE_GEN_S);
		glDisable(GL_TEXTURE_GEN_T);
		glMatrixMode(GL_TEXTURE);
		glLoadIdentity();
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		if (i > 0) {
			glDisable(GL_TEXTURE_2D);
			glClientActiveTexture(GL_TEXTURE0 + i);
			glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		}
	}
	if (units > 1) {
		glClientActiveTexture(GL_TEXTURE0);
	}
	glMatrixMode(GL_MODELVIEW);

	glEnable(GL_BLEND);
	_canvas_set_mix_blend(storage);
	glEnable(GL_TEXTURE_2D);
}

void RasterizerCanvasGLFF::canvas_end() {
	glDisableClientState(GL_VERTEX_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisable(GL_SCISSOR_TEST);
}

void RasterizerCanvasGLFF::reset_canvas() {
	glBindTexture(GL_TEXTURE_2D, 0);
	glDisable(GL_BLEND);
}

void RasterizerCanvasGLFF::gl_enable_scissor(int p_x, int p_y, int p_width, int p_height) const {
	glEnable(GL_SCISSOR_TEST);
	glScissor(p_x, p_y, p_width, p_height);
}

void RasterizerCanvasGLFF::gl_disable_scissor() const {
	glDisable(GL_SCISSOR_TEST);
}

void RasterizerCanvasGLFF::canvas_render_items(Item *p_item_list, int p_z, const Color &p_modulate, Light *p_light, const Transform2D &p_base_transform) {
	batch_canvas_render_items(p_item_list, p_z, p_modulate, p_light, p_base_transform);
}

// Converts a 2D affine transform to a 4x4 GL matrix embedding it in the XY
// plane (Z untouched, W=1) -- Transform2D::elements[0]/[1] are the X/Y
// basis column vectors, elements[2] is the origin (core/math/transform_2d.h),
// matching GL's column-major glLoadMatrixf layout directly.
static void _load_transform2d_gl(const Transform2D &p_transform) {
	GLfloat gl[16];
	gl[0] = p_transform.elements[0].x;
	gl[1] = p_transform.elements[0].y;
	gl[2] = 0;
	gl[3] = 0;
	gl[4] = p_transform.elements[1].x;
	gl[5] = p_transform.elements[1].y;
	gl[6] = 0;
	gl[7] = 0;
	gl[8] = 0;
	gl[9] = 0;
	gl[10] = 1;
	gl[11] = 0;
	gl[12] = p_transform.elements[2].x;
	gl[13] = p_transform.elements[2].y;
	gl[14] = 0;
	gl[15] = 1;
	glLoadMatrixf(gl);
}

// godot-ports#40: this driver has no GL_ARB_texture_non_power_of_two, so
// ANY texture whose logical size isn't already POT is backed by a larger,
// POT-rounded GL texture with only its top-left width x height sub-rect
// ever populated (see the gl_alloc_width/height comment on Texture in
// rasterizer_storage_glff.h) -- every 2D draw call below that samples a
// texture with author-supplied or hardcoded-0..1 UVs must rescale them by
// this factor to stay within the populated sub-rect. A no-op (1.0, 1.0)
// whenever the texture's real size is already POT.
static void _get_tex_uv_scale(const RasterizerStorageGLFF::Texture *p_tex, float &r_scale_u, float &r_scale_v) {
	r_scale_u = 1.0f;
	r_scale_v = 1.0f;
	if (p_tex) {
		p_tex->get_uv_scale(r_scale_u, r_scale_v);
	}
}

// godot-ports#27: Light2D as a multiplicative/additive light-shape-texture
// blend -- draw the light's own texture (a radial gradient for a point
// light, a cone for a spotlight-style light, whatever the artist assigned)
// as an ordinary textured quad positioned/rotated by the light's real
// transform, blended over the already-drawn opaque 2D scene according to
// its VS::CanvasLightMode. This is a second, separate pass over p_light's
// linked list -- not a real per-pixel lighting model (no per-fragment math
// exists in fixed-function), but a close visual approximation for this
// backend's common use cases (torches, glows, flashlights) per the issue's
// own hypothesis.
//
// Deliberately NOT implemented in this first pass (see godot-ports#27's
// success criteria, which explicitly defers this): LightOccluder2D shadow
// casting, CANVAS_LIGHT_MODE_MASK (needs a real stencil/alpha-mask
// multiply pass, a bigger step up than ADD/SUB/MIX), and Light::
// texture_offset (assumes the light texture is centered on the light's
// origin, true for every standard Godot light-shape texture but not a
// sub-rect atlas case).
static void _draw_canvas_light(RasterizerStorageGLFF *p_storage, RasterizerCanvas::Light *p_light) {
	if (!p_light->enabled || !p_light->texture.is_valid()) {
		return;
	}
	RasterizerStorageGLFF::Texture *tex = p_storage->texture_owner.getornull(p_light->texture);
	if (tex) {
		tex = tex->get_ptr();
	}
	if (!tex) {
		return;
	}

	switch (p_light->mode) {
		case VS::CANVAS_LIGHT_MODE_ADD:
			glBlendEquation(GL_FUNC_ADD);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE);
			break;
		case VS::CANVAS_LIGHT_MODE_SUB:
			glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE);
			break;
		case VS::CANVAS_LIGHT_MODE_MIX:
		default:
			// CANVAS_LIGHT_MODE_MASK falls through to this -- an alpha mix
			// is a closer approximation than a plain additive blend (see
			// this function's own comment on why a real mask pass isn't
			// implemented yet).
			glBlendEquation(GL_FUNC_ADD);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
			break;
	}

	_load_transform2d_gl(p_light->xform_curr);

	Color c = p_light->color;
	c.r *= p_light->energy;
	c.g *= p_light->energy;
	c.b *= p_light->energy;
	glColor4f(c.r, c.g, c.b, c.a);

	float hw = tex->width * p_light->scale * 0.5f;
	float hh = tex->height * p_light->scale * 0.5f;
	GLfloat verts[8] = { -hw, -hh, hw, -hh, hw, hh, -hw, hh };
	glff_bind_texture(tex); // first: uploads it, settling its storage size
	float scale_u, scale_v;
	_get_tex_uv_scale(tex, scale_u, scale_v);
	GLfloat uvs[8] = { 0, 0, scale_u, 0, scale_u, scale_v, 0, scale_v };

	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, verts);
	glTexCoordPointer(2, GL_FLOAT, 0, uvs);
	glff_canvas_draw_arrays(GL_TRIANGLE_FAN, 0, 4);
}

static void _draw_canvas_lights(RasterizerStorageGLFF *p_storage, RasterizerCanvas::Light *p_light) {
	if (!p_light) {
		return;
	}
	glMatrixMode(GL_MODELVIEW);
	while (p_light) {
		_draw_canvas_light(p_storage, p_light);
		p_light = p_light->next_ptr;
	}
	// Restore the state every regular CanvasItem draw call in this file
	// assumes: alpha-blend (not the ADD/SUB this loop may have left
	// active) and identity modelview (a light's own xform_curr, just
	// loaded above, must not leak into whatever draws next).
	glBlendEquation(GL_FUNC_ADD);
	_canvas_set_mix_blend(p_storage);
	glLoadIdentity();
}

void RasterizerCanvasGLFF::canvas_render_items_implementation(Item *p_item_list, int p_z, const Color &p_modulate, Light *p_light, const Transform2D &p_base_transform) {
	Item *current_clip = nullptr;
	bool reclip = false;

	glBindTexture(GL_TEXTURE_2D, 0);
	glDisable(GL_SCISSOR_TEST);

	while (p_item_list) {
		Item *ci = p_item_list;

		if (ci->visible) {
			RasterizerStorageGLFF::render_info._2d_item_count++;
			if (current_clip != ci->final_clip_owner) {
				current_clip = ci->final_clip_owner;

				if (current_clip) {
					Size2 target_size = storage->get_current_target_size();
					int y = target_size.height - (current_clip->final_clip_rect.position.y + current_clip->final_clip_rect.size.y);
					gl_enable_scissor(current_clip->final_clip_rect.position.x, y, current_clip->final_clip_rect.size.width, current_clip->final_clip_rect.size.height);
				} else {
					gl_disable_scissor();
				}
			}

			// CanvasItemMaterial / canvas shader blend mode (render_mode
			// blend_*), from the item's material or its material owner's.
			Item *material_owner = ci->material_owner ? ci->material_owner : ci;
			RasterizerStorageGLFF::Material *material = storage->material_owner.getornull(material_owner->material);
			RasterizerStorageGLFF::Shader *shader = (material && material->shader.is_valid()) ? storage->shader_owner.getornull(material->shader) : nullptr;
			bool custom_blend = shader && (shader->blend_mode != RasterizerStorageGLFF::GLFF_BLEND_MIX || shader->blend_premul_alpha);
			if (custom_blend) {
				if (shader->blend_premul_alpha) {
					glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
				} else if (shader->blend_mode == RasterizerStorageGLFF::GLFF_BLEND_ADD) {
					glBlendFunc(GL_SRC_ALPHA, GL_ONE);
				} else if (shader->blend_mode == RasterizerStorageGLFF::GLFF_BLEND_SUB) {
					glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
					glBlendFunc(GL_SRC_ALPHA, GL_ONE);
				} else if (shader->blend_mode == RasterizerStorageGLFF::GLFF_BLEND_MUL) {
					glBlendFunc(GL_DST_COLOR, GL_ZERO);
				}
			}

			_legacy_canvas_item_render_commands(ci, current_clip, reclip, material);

			if (custom_blend) {
				glBlendEquation(GL_FUNC_ADD);
				_canvas_set_mix_blend(storage);
			}
		}

		p_item_list = p_item_list->next;
	}

	glDisable(GL_SCISSOR_TEST);

	// godot-ports#27: real Light2D rendering, a second pass over this same
	// item list's light set -- see _draw_canvas_lights()'s own comment for
	// the technique and this pass's known limitations.
	_draw_canvas_lights(storage, p_light);
}

// godot-ports#33: real CPU skinning for a bone-weighted Polygon2D, the 2D
// equivalent of godot-ports#22's 3D software-skinning fallback -- no
// existing engine mechanism to reuse here (unlike #22's MeshInstance/
// software_skinning_fallback), so this is new CPU vertex-transform code.
// Matches drivers/gles2/shaders/canvas.glsl's USE_SKELETON block exactly
// (same skeleton_transform/skeleton_transform_inverse sandwich, same
// linear weighted-blend-of-raw-matrix-components technique -- NOT a
// proper decomposed/slerped blend, just like the shader it mirrors), just
// computed on the CPU instead of a vertex shader: a bone's stored
// Transform2D (pushed by Skeleton2D/Bone2D via skeleton_bone_set_
// transform_2d) already maps a rest-pose point *in skeleton space* to its
// deformed position, also in skeleton space -- so a vertex must be
// converted world-space -> skeleton-space, deformed there, then converted
// back, rather than deformed directly in the item's own local space.
// Returns false (nothing written to r_verts, caller should fall back to
// the plain undeformed path) when the polygon has no real bone/weight
// data or its skeleton is missing/not a 2D skeleton.
static bool _skin_polygon_vertices(RasterizerStorageGLFF *p_storage, const RasterizerCanvas::Item::CommandPolygon *p_poly, const Transform2D &p_local_to_world, const Transform2D &p_item_group_base_transform, RID p_skeleton, Vector<GLfloat> &r_verts) {
	if (!p_skeleton.is_valid()) {
		return false;
	}
	RasterizerStorageGLFF::Skeleton *skel = p_storage->skeleton_owner.getornull(p_skeleton);
	if (!skel || !skel->use_2d || skel->bone_count == 0) {
		return false;
	}

	int vcount = p_poly->points.size();
	if (vcount == 0 || p_poly->bones.size() < vcount * 4 || p_poly->weights.size() < vcount * 4) {
		return false;
	}

	Transform2D skeleton_transform = p_item_group_base_transform * skel->base_transform_2d;
	Transform2D skeleton_transform_inv = skeleton_transform.affine_inverse();

	r_verts.resize(vcount * 2);
	for (int p = 0; p < vcount; p++) {
		Vector2 world_rest = p_local_to_world.xform(p_poly->points[p]);
		Vector2 skel_local = skeleton_transform_inv.xform(world_rest);

		Transform2D blended;
		blended.elements[0] = Vector2();
		blended.elements[1] = Vector2();
		blended.elements[2] = Vector2();
		for (int i = 0; i < 4; i++) {
			float w = p_poly->weights[p * 4 + i];
			if (w == 0.0f) {
				continue;
			}
			int b = p_poly->bones[p * 4 + i];
			if (b < 0 || b >= skel->bone_count) {
				continue;
			}
			const Transform2D &bt = skel->bones_2d[b];
			blended.elements[0] += bt.elements[0] * w;
			blended.elements[1] += bt.elements[1] * w;
			blended.elements[2] += bt.elements[2] * w;
		}

		Vector2 skel_deformed = blended.xform(skel_local);
		Vector2 world_deformed = skeleton_transform.xform(skel_deformed);
		r_verts.write[p * 2] = world_deformed.x;
		r_verts.write[p * 2 + 1] = world_deformed.y;
	}
	return true;
}

// 2D meshes and MultiMeshes (MeshInstance2D, MultiMeshInstance2D,
// CPUParticles2D). Mesh surface materials are ignored, as in GLES2's canvas
// renderer: the item's texture, modulate and material apply. Padded
// textures are rescaled through the texture matrix, reset after the draw.
static LocalVector<GLfloat> _c_vertices;
static LocalVector<GLfloat> _c_colors;
static LocalVector<GLfloat> _c_uvs;
static LocalVector<GLuint> _c_indices;
static LocalVector<GLfloat> _c_mesh_colors; // _canvas_draw_mesh() only
static const int CANVAS_MM_BATCH_MAX_MESH_VERTICES = 64;
static const int CANVAS_MM_BATCH_MAX_VERTICES = 16384;

static void _canvas_bind_mesh_texture(RasterizerStorageGLFF::Texture *p_tex) {
	glMatrixMode(GL_TEXTURE);
	glLoadIdentity();
	if (p_tex) {
		glEnable(GL_TEXTURE_2D);
		glff_bind_texture(p_tex);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		float su, sv;
		p_tex->get_uv_scale(su, sv);
		if (su != 1.0f || sv != 1.0f) {
			glScalef(su, sv, 1.0f);
		}
	} else {
		glDisable(GL_TEXTURE_2D);
	}
	glMatrixMode(GL_MODELVIEW);
}

static void _canvas_reset_texture_matrix() {
	glMatrixMode(GL_TEXTURE);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
}

// Every surface of p_mesh with the current modelview, coloured by
// p_modulate (times vertex colours).
static void _canvas_draw_mesh(RasterizerStorageGLFF::Mesh *p_mesh, RasterizerStorageGLFF::Texture *p_tex, const Color &p_modulate) {
	for (int s = 0; s < p_mesh->surfaces.size(); s++) {
		RasterizerStorageGLFF::Surface *surface = p_mesh->surfaces[s];
		if (surface->vertex_count == 0) {
			continue;
		}
		PoolVector<Vector3>::Read vr = surface->vertices.read();
		glEnableClientState(GL_VERTEX_ARRAY);
		glVertexPointer(3, GL_FLOAT, 0, vr.ptr());

		PoolVector<Vector2>::Read ur;
		if (p_tex && surface->has_uvs) {
			ur = surface->uvs.read();
			glEnableClientState(GL_TEXTURE_COORD_ARRAY);
			glTexCoordPointer(2, GL_FLOAT, 0, ur.ptr());
		} else {
			glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		}

		if (surface->has_colors) {
			PoolVector<uint32_t>::Read cr = surface->colors.read();
			_c_mesh_colors.resize(surface->vertex_count * 4);
			for (int i = 0; i < surface->vertex_count; i++) {
				Color c = glff_unpack_rgba8(cr[i]) * p_modulate;
				_c_mesh_colors[i * 4 + 0] = c.r;
				_c_mesh_colors[i * 4 + 1] = c.g;
				_c_mesh_colors[i * 4 + 2] = c.b;
				_c_mesh_colors[i * 4 + 3] = c.a;
			}
			glEnableClientState(GL_COLOR_ARRAY);
			glColorPointer(4, GL_FLOAT, 0, _c_mesh_colors.ptr());
		} else {
			glDisableClientState(GL_COLOR_ARRAY);
			glColor4f(p_modulate.r, p_modulate.g, p_modulate.b, p_modulate.a);
		}

		GLenum primitive = surface->primitive == VS::PRIMITIVE_POINTS ? GL_POINTS : (surface->primitive == VS::PRIMITIVE_LINES ? GL_LINES : (surface->primitive == VS::PRIMITIVE_LINE_STRIP ? GL_LINE_STRIP : (surface->primitive == VS::PRIMITIVE_LINE_LOOP ? GL_LINE_LOOP : (surface->primitive == VS::PRIMITIVE_TRIANGLE_STRIP ? GL_TRIANGLE_STRIP : (surface->primitive == VS::PRIMITIVE_TRIANGLE_FAN ? GL_TRIANGLE_FAN : GL_TRIANGLES)))));
		if (surface->index_count > 0) {
			PoolVector<uint8_t>::Read ir = surface->index_array.read();
			glff_canvas_draw_elements(primitive, surface->index_count, surface->vertex_count >= (1 << 16) ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, ir.ptr());
		} else {
			glff_canvas_draw_arrays(primitive, 0, surface->vertex_count);
		}
	}
	glDisableClientState(GL_COLOR_ARRAY);
}

static void _canvas_flush_mm_batch() {
	if (_c_indices.size() == 0) {
		return;
	}
	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, _c_vertices.ptr());
	glEnableClientState(GL_COLOR_ARRAY);
	glColorPointer(4, GL_FLOAT, 0, _c_colors.ptr());
	if (_c_uvs.size() > 0) {
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, 0, _c_uvs.ptr());
	} else {
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	}
	glff_canvas_draw_elements(GL_TRIANGLES, _c_indices.size(), GL_UNSIGNED_INT, _c_indices.ptr());
	glDisableClientState(GL_COLOR_ARRAY);
	_c_vertices.clear();
	_c_colors.clear();
	_c_uvs.clear();
	_c_indices.clear();
}

// 2D MultiMesh: instance transform, instance colour (always multiplied in,
// as in the canvas shader) and, with CanvasItemMaterial particle animation,
// the flipbook frame from INSTANCE_CUSTOM.z. Small triangle meshes are
// transformed on the CPU and drawn in batches; others per instance.
static void _canvas_draw_multimesh(RasterizerStorageGLFF *p_storage, RasterizerStorageGLFF::MultiMesh *p_mm, const Transform2D &p_item_xform, RasterizerStorageGLFF::Texture *p_tex, const Color &p_modulate, RasterizerStorageGLFF::Material *p_material) {
	RasterizerStorageGLFF::Mesh *mesh = p_storage->mesh_owner.getornull(p_mm->mesh);
	if (!mesh || p_mm->transform_format != VS::MULTIMESH_TRANSFORM_2D) {
		return;
	}
	int visible = (p_mm->visible_instances >= 0) ? MIN(p_mm->visible_instances, p_mm->instance_count) : p_mm->instance_count;
	int stride = p_mm->stride();
	const float *data = p_mm->data.ptr();

	int anim_h = 1, anim_v = 1;
	bool anim_loop = false;
	RasterizerStorageGLFF::Shader *shader = (p_material && p_material->shader.is_valid()) ? p_storage->shader_owner.getornull(p_material->shader) : nullptr;
	if (shader && shader->code.find("uniform int particles_anim_h_frames;") != -1) {
		const Map<StringName, Variant>::Element *E = p_material->params.find("particles_anim_h_frames");
		if (E) {
			anim_h = MAX(1, (int)E->get());
		}
		E = p_material->params.find("particles_anim_v_frames");
		if (E) {
			anim_v = MAX(1, (int)E->get());
		}
		E = p_material->params.find("particles_anim_loop");
		if (E) {
			anim_loop = E->get();
		}
	}
	bool use_anim = p_tex && (anim_h > 1 || anim_v > 1) && p_mm->custom_data_floats > 0;

	_canvas_bind_mesh_texture(p_tex);

	for (int s = 0; s < mesh->surfaces.size(); s++) {
		RasterizerStorageGLFF::Surface *surface = mesh->surfaces[s];
		if (surface->vertex_count == 0) {
			continue;
		}
		PoolVector<Vector3>::Read vr = surface->vertices.read();
		PoolVector<Vector2>::Read ur;
		bool textured = p_tex && surface->has_uvs;
		if (textured) {
			ur = surface->uvs.read();
		}
		PoolVector<uint32_t>::Read cr;
		if (surface->has_colors) {
			cr = surface->colors.read();
		}
		PoolVector<uint8_t>::Read ir;
		if (surface->index_count > 0) {
			ir = surface->index_array.read();
		}
		bool index32 = surface->vertex_count >= (1 << 16);
		int vcount = surface->vertex_count;
		int icount = surface->index_count > 0 ? surface->index_count : vcount;
		bool batch = surface->primitive == VS::PRIMITIVE_TRIANGLES && vcount <= CANVAS_MM_BATCH_MAX_MESH_VERTICES;

		if (batch) {
			glMatrixMode(GL_MODELVIEW);
			glLoadIdentity(); // vertices go out in canvas space
		} else {
			glEnableClientState(GL_VERTEX_ARRAY);
			glVertexPointer(3, GL_FLOAT, 0, vr.ptr());
			if (textured) {
				glEnableClientState(GL_TEXTURE_COORD_ARRAY);
				glTexCoordPointer(2, GL_FLOAT, 0, ur.ptr());
			} else {
				glDisableClientState(GL_TEXTURE_COORD_ARRAY);
			}
			glDisableClientState(GL_COLOR_ARRAY);
		}

		for (int p = 0; p < visible; p++) {
			const float *d = data + p * stride;
			if (d[0] == 0 && d[1] == 0 && d[4] == 0 && d[5] == 0) {
				continue; // zeroed slot: inactive particle
			}
			Transform2D xform = p_item_xform * RasterizerStorageGLFF::multimesh_decode_transform_2d(d);

			Color inst_color = p_modulate;
			if (p_mm->color_floats > 0) {
				const float *cd = d + p_mm->xform_floats;
				if (p_mm->color_format == VS::MULTIMESH_COLOR_8BIT) {
					const uint8_t *c8 = (const uint8_t *)cd;
					inst_color = inst_color * Color(c8[0] / 255.0f, c8[1] / 255.0f, c8[2] / 255.0f, c8[3] / 255.0f);
				} else {
					inst_color = inst_color * Color(cd[0], cd[1], cd[2], cd[3]);
				}
			}

			Vector2 cell_scale(1, 1), cell_ofs;
			if (use_anim) {
				const float *cd = d + p_mm->xform_floats + p_mm->color_floats;
				float frame_t = (p_mm->custom_data_format == VS::MULTIMESH_CUSTOM_DATA_8BIT) ? ((const uint8_t *)cd)[2] / 255.0f : cd[2];
				float total = (float)(anim_h * anim_v);
				float frame = Math::floor(frame_t * total);
				frame = anim_loop ? Math::fposmod(frame, total) : CLAMP(frame, 0.0f, total - 1.0f);
				cell_scale = Vector2(1.0f / anim_h, 1.0f / anim_v);
				cell_ofs = Vector2(Math::fposmod(frame, (float)anim_h) / anim_h, Math::floor((frame + 0.5f) / anim_h) / anim_v);
			}

			if (batch) {
				if ((int)(_c_vertices.size() / 2) + vcount > CANVAS_MM_BATCH_MAX_VERTICES) {
					_canvas_flush_mm_batch();
				}
				uint32_t base = _c_vertices.size() / 2;
				for (int v = 0; v < vcount; v++) {
					Vector2 pos = xform.xform(Vector2(vr[v].x, vr[v].y));
					_c_vertices.push_back(pos.x);
					_c_vertices.push_back(pos.y);
					Color c = surface->has_colors ? glff_unpack_rgba8(cr[v]) * inst_color : inst_color;
					_c_colors.push_back(c.r);
					_c_colors.push_back(c.g);
					_c_colors.push_back(c.b);
					_c_colors.push_back(c.a);
					if (textured) {
						Vector2 uv = ur[v] * cell_scale + cell_ofs;
						_c_uvs.push_back(uv.x);
						_c_uvs.push_back(uv.y);
					}
				}
				for (int k = 0; k < icount; k++) {
					uint32_t idx = k;
					if (surface->index_count > 0) {
						idx = index32 ? ((const uint32_t *)ir.ptr())[k] : ((const uint16_t *)ir.ptr())[k];
					}
					_c_indices.push_back(base + idx);
				}
			} else {
				GLfloat gl[16] = {
					xform.elements[0].x, xform.elements[0].y, 0, 0,
					xform.elements[1].x, xform.elements[1].y, 0, 0,
					0, 0, 1, 0,
					xform.elements[2].x, xform.elements[2].y, 0, 1
				};
				glMatrixMode(GL_MODELVIEW);
				glLoadMatrixf(gl);
				glColor4f(inst_color.r, inst_color.g, inst_color.b, inst_color.a);
				if (use_anim) {
					_canvas_bind_mesh_texture(p_tex);
					glMatrixMode(GL_TEXTURE);
					glTranslatef(cell_ofs.x, cell_ofs.y, 0.0f);
					glScalef(cell_scale.x, cell_scale.y, 1.0f);
					glMatrixMode(GL_MODELVIEW);
				}
				GLenum primitive = surface->primitive == VS::PRIMITIVE_TRIANGLE_STRIP ? GL_TRIANGLE_STRIP : (surface->primitive == VS::PRIMITIVE_TRIANGLE_FAN ? GL_TRIANGLE_FAN : (surface->primitive == VS::PRIMITIVE_LINES ? GL_LINES : (surface->primitive == VS::PRIMITIVE_POINTS ? GL_POINTS : GL_TRIANGLES)));
				if (surface->index_count > 0) {
					glff_canvas_draw_elements(primitive, surface->index_count, index32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, ir.ptr());
				} else {
					glff_canvas_draw_arrays(primitive, 0, surface->vertex_count);
				}
			}
		}
		if (batch) {
			_canvas_flush_mm_batch();
		}
	}
	_canvas_reset_texture_matrix();
}

void RasterizerCanvasGLFF::render_batches(Item *p_current_clip, bool &r_reclip, RasterizerStorageGLFF::Material *p_material) {
	// Reached only via _legacy_canvas_item_render_commands() (batching is
	// off, see class comment in the header) -- batch.type is always
	// BT_DEFAULT here, one batch per item, real work below dispatches by
	// command type. try_join_item()/_batch_upload_buffers() are the parts
	// of the CRTP interface that would matter for the batched fast path;
	// they're unreachable with batching off.
	int num_batches = bdata.batches.size();

	for (int batch_num = 0; batch_num < num_batches; batch_num++) {
		const Batch &batch = bdata.batches[batch_num];
		int end_command = batch.first_command + batch.num_commands;
		Item::Command *const *commands = batch.item->commands.ptr();

		Transform2D extra_matrix; // accumulates TYPE_TRANSFORM commands within this item
		bool clip_active = true; // TYPE_CLIP_IGNORE can suspend scissor for the rest of the item

		for (int i = batch.first_command; i < end_command; i++) {
			Item::Command *command = commands[i];

			switch (command->type) {
				case Item::Command::TYPE_TRANSFORM: {
					Item::CommandTransform *t = static_cast<Item::CommandTransform *>(command);
					extra_matrix = t->xform;
				} break;

				case Item::Command::TYPE_CLIP_IGNORE: {
					Item::CommandClipIgnore *ci = static_cast<Item::CommandClipIgnore *>(command);
					bool want_active = !ci->ignore;
					if (want_active != clip_active) {
						clip_active = want_active;
						if (clip_active && p_current_clip) {
							Size2 target_size = storage->get_current_target_size();
							int y = target_size.height - (p_current_clip->final_clip_rect.position.y + p_current_clip->final_clip_rect.size.y);
							gl_enable_scissor(p_current_clip->final_clip_rect.position.x, y, p_current_clip->final_clip_rect.size.width, p_current_clip->final_clip_rect.size.height);
						} else {
							gl_disable_scissor();
						}
					}
				} break;

				case Item::Command::TYPE_RECT: {
					Item::CommandRect *r = static_cast<Item::CommandRect *>(command);

					_load_transform2d_gl(batch.item->final_transform * extra_matrix);

					RasterizerStorageGLFF::Texture *tex = r->texture.is_valid() ? storage->texture_owner.getornull(r->texture) : nullptr;
					// ViewportContainer (and any other SubViewport-as-texture
					// consumer) hands out a separate "proxy" Texture RID (see
					// the Texture::proxy comment in rasterizer_storage_glff.h)
					// -- resolve to the real render target texture before
					// reading any of its fields, same as every other Godot
					// GL backend (godot-ports#28).
					if (tex) {
						tex = tex->get_ptr();
					}
					if (tex) {
						glEnable(GL_TEXTURE_2D);
						glff_bind_texture(tex);
						glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
					} else {
						glDisable(GL_TEXTURE_2D);
					}

					Rect2 src = (r->flags & CANVAS_RECT_REGION) ? r->source : Rect2(0, 0, 1, 1);
					float u0 = src.position.x, u1 = src.position.x + src.size.width;
					float v0 = src.position.y, v1 = src.position.y + src.size.height;
					if (tex && (r->flags & CANVAS_RECT_REGION)) {
						// source rect for a region is in pixels; normalize to 0..1
						u0 /= tex->width;
						u1 /= tex->width;
						v0 /= tex->height;
						v1 /= tex->height;
					}
					{
						float scale_u, scale_v;
						_get_tex_uv_scale(tex, scale_u, scale_v);
						u0 *= scale_u;
						u1 *= scale_u;
						v0 *= scale_v;
						v1 *= scale_v;
					}
					if (r->flags & CANVAS_RECT_FLIP_H) {
						SWAP(u0, u1);
					}
					if (r->flags & CANVAS_RECT_FLIP_V) {
						// Render-target textures are populated bottom-up
						// (glCopyTexSubImage2D pulls from GL's bottom-left-
						// origin framebuffer into texture row 0 -- the
						// OPPOSITE of a normally-loaded top-down image
						// texture), same as every FBO-based backend's
						// render-target textures. Godot itself already
						// knows this and compensates universally:
						// ViewportContainer (scene/gui/viewport_container.cpp)
						// draws with a *negative*-height rect specifically
						// for its child Viewport's texture, which is what
						// sets this FLIP_V flag in the first place (see
						// visual_server_canvas.cpp's canvas_item_add_texture_rect).
						// No GLFF-specific extra flip is needed on top of
						// this -- an earlier version of this code added one
						// unconditionally, which canceled this correct flip
						// back out and rendered SubViewport-as-texture
						// content (the editor's own 3D panel) upside down
						// (godot-ports#28).
						SWAP(v0, v1);
					}

					Color c = r->modulate * batch.item->final_modulate;
					glColor4f(c.r, c.g, c.b, c.a);

					Rect2 rect = r->rect;
					GLfloat verts[8] = {
						(GLfloat)rect.position.x, (GLfloat)rect.position.y,
						(GLfloat)(rect.position.x + rect.size.width), (GLfloat)rect.position.y,
						(GLfloat)(rect.position.x + rect.size.width), (GLfloat)(rect.position.y + rect.size.height),
						(GLfloat)rect.position.x, (GLfloat)(rect.position.y + rect.size.height)
					};
					GLfloat uvs[8] = { u0, v0, u1, v0, u1, v1, u0, v1 };

					glEnableClientState(GL_VERTEX_ARRAY);
					glVertexPointer(2, GL_FLOAT, 0, verts);
					glEnableClientState(GL_TEXTURE_COORD_ARRAY);
					glTexCoordPointer(2, GL_FLOAT, 0, uvs);
					glDisableClientState(GL_COLOR_ARRAY);

					// Tiled rect on a texture imported without Repeat: wrap
					// for this draw only, as GLES2 does.
					const bool untile = tex && (r->flags & CANVAS_RECT_TILE) && !(tex->flags & VS::TEXTURE_FLAG_REPEAT);
					if (untile) {
						glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
						glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
					}
					glff_canvas_draw_arrays(GL_TRIANGLE_FAN, 0, 4);
					if (untile) {
						glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
						glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
					}
				} break;

				case Item::Command::TYPE_NINEPATCH: {
					Item::CommandNinePatch *np = static_cast<Item::CommandNinePatch *>(command);

					_load_transform2d_gl(batch.item->final_transform * extra_matrix);

					RasterizerStorageGLFF::Texture *tex = np->texture.is_valid() ? storage->texture_owner.getornull(np->texture) : nullptr;
					if (tex) {
						tex = tex->get_ptr(); // resolve proxies, see TYPE_RECT above
					}
					if (tex) {
						glEnable(GL_TEXTURE_2D);
						glff_bind_texture(tex);
						glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
					} else {
						glDisable(GL_TEXTURE_2D);
					}

					Color c = np->color * batch.item->final_modulate;
					glColor4f(c.r, c.g, c.b, c.a);

					// Real 9-slice: 4x4 grid of positions/UVs, margins in
					// texture pixels (same as GLES2). Tile/tile-fit axis
					// modes are drawn stretched.
					Rect2 rect = np->rect;
					Rect2 src = np->source;
					float alloc_w = 1.0f, alloc_h = 1.0f;
					if (tex) {
						if (src.size == Size2()) {
							src = Rect2(0, 0, tex->width, tex->height);
						}
						alloc_w = tex->uv_span_width();
						alloc_h = tex->uv_span_height();
					}
					float m_l = np->margin[MARGIN_LEFT];
					float m_t = np->margin[MARGIN_TOP];
					float m_r = np->margin[MARGIN_RIGHT];
					float m_b = np->margin[MARGIN_BOTTOM];

					// Shrink screen-side margins proportionally when the rect
					// is smaller than the margins themselves.
					float s_l = m_l, s_r = m_r, s_t = m_t, s_b = m_b;
					if (s_l + s_r > rect.size.width && s_l + s_r > 0) {
						float k = rect.size.width / (s_l + s_r);
						s_l *= k;
						s_r *= k;
					}
					if (s_t + s_b > rect.size.height && s_t + s_b > 0) {
						float k = rect.size.height / (s_t + s_b);
						s_t *= k;
						s_b *= k;
					}

					const float xs[4] = { rect.position.x, rect.position.x + s_l, rect.position.x + rect.size.width - s_r, rect.position.x + rect.size.width };
					const float ys[4] = { rect.position.y, rect.position.y + s_t, rect.position.y + rect.size.height - s_b, rect.position.y + rect.size.height };
					const float us[4] = { src.position.x / alloc_w, (src.position.x + m_l) / alloc_w, (src.position.x + src.size.width - m_r) / alloc_w, (src.position.x + src.size.width) / alloc_w };
					const float vs[4] = { src.position.y / alloc_h, (src.position.y + m_t) / alloc_h, (src.position.y + src.size.height - m_b) / alloc_h, (src.position.y + src.size.height) / alloc_h };

					GLfloat verts[9 * 6 * 2];
					GLfloat uvs[9 * 6 * 2];
					int n = 0;
					for (int cy = 0; cy < 3; cy++) {
						for (int cx = 0; cx < 3; cx++) {
							if (cx == 1 && cy == 1 && !np->draw_center) {
								continue;
							}
							const int corner_x[6] = { cx, cx + 1, cx + 1, cx, cx + 1, cx };
							const int corner_y[6] = { cy, cy, cy + 1, cy, cy + 1, cy + 1 };
							for (int k = 0; k < 6; k++) {
								verts[n * 2 + 0] = xs[corner_x[k]];
								verts[n * 2 + 1] = ys[corner_y[k]];
								uvs[n * 2 + 0] = us[corner_x[k]];
								uvs[n * 2 + 1] = vs[corner_y[k]];
								n++;
							}
						}
					}

					glEnableClientState(GL_VERTEX_ARRAY);
					glVertexPointer(2, GL_FLOAT, 0, verts);
					glEnableClientState(GL_TEXTURE_COORD_ARRAY);
					glTexCoordPointer(2, GL_FLOAT, 0, uvs);
					glDisableClientState(GL_COLOR_ARRAY);
					glff_canvas_draw_arrays(GL_TRIANGLES, 0, n);
				} break;

				case Item::Command::TYPE_MULTIRECT: {
					Item::CommandMultiRect *mr = static_cast<Item::CommandMultiRect *>(command);

					_load_transform2d_gl(batch.item->final_transform * extra_matrix);

					RasterizerStorageGLFF::Texture *tex = mr->texture.is_valid() ? storage->texture_owner.getornull(mr->texture) : nullptr;
					if (tex) {
						tex = tex->get_ptr(); // resolve proxies, see TYPE_RECT above
					}
					if (tex) {
						glEnable(GL_TEXTURE_2D);
						glff_bind_texture(tex);
						glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
					} else {
						glDisable(GL_TEXTURE_2D);
					}

					Color c = mr->modulate * batch.item->final_modulate;
					glColor4f(c.r, c.g, c.b, c.a);

					float scale_u, scale_v;
					_get_tex_uv_scale(tex, scale_u, scale_v);
					int rect_count = mr->rects.size();
					for (int r = 0; r < rect_count; r++) {
						Rect2 rect = mr->rects[r];
						Rect2 src = (r < mr->sources.size()) ? mr->sources[r] : Rect2(0, 0, 1, 1);
						float u0 = src.position.x, u1 = src.position.x + src.size.width;
						float v0 = src.position.y, v1 = src.position.y + src.size.height;
						if (tex) {
							u0 /= tex->width;
							u1 /= tex->width;
							v0 /= tex->height;
							v1 /= tex->height;
						}
						u0 *= scale_u;
						u1 *= scale_u;
						v0 *= scale_v;
						v1 *= scale_v;

						GLfloat verts[8] = {
							(GLfloat)rect.position.x, (GLfloat)rect.position.y,
							(GLfloat)(rect.position.x + rect.size.width), (GLfloat)rect.position.y,
							(GLfloat)(rect.position.x + rect.size.width), (GLfloat)(rect.position.y + rect.size.height),
							(GLfloat)rect.position.x, (GLfloat)(rect.position.y + rect.size.height)
						};
						GLfloat uvs[8] = { u0, v0, u1, v0, u1, v1, u0, v1 };

						glEnableClientState(GL_VERTEX_ARRAY);
						glVertexPointer(2, GL_FLOAT, 0, verts);
						glEnableClientState(GL_TEXTURE_COORD_ARRAY);
						glTexCoordPointer(2, GL_FLOAT, 0, uvs);
						glDisableClientState(GL_COLOR_ARRAY);
						glff_canvas_draw_arrays(GL_TRIANGLE_FAN, 0, 4);
					}
				} break;

				case Item::Command::TYPE_LINE: {
					Item::CommandLine *line = static_cast<Item::CommandLine *>(command);

					_load_transform2d_gl(batch.item->final_transform * extra_matrix);
					glDisable(GL_TEXTURE_2D);

					Color c = line->color * batch.item->final_modulate;
					glColor4f(c.r, c.g, c.b, c.a);
					glLineWidth(MAX(line->width, 1.0f));

					GLfloat verts[4] = { (GLfloat)line->from.x, (GLfloat)line->from.y, (GLfloat)line->to.x, (GLfloat)line->to.y };
					glEnableClientState(GL_VERTEX_ARRAY);
					glVertexPointer(2, GL_FLOAT, 0, verts);
					glDisableClientState(GL_TEXTURE_COORD_ARRAY);
					glDisableClientState(GL_COLOR_ARRAY);
					glff_canvas_draw_arrays(GL_LINES, 0, 2);
				} break;

				case Item::Command::TYPE_POLYLINE: {
					Item::CommandPolyLine *pline = static_cast<Item::CommandPolyLine *>(command);

					_load_transform2d_gl(batch.item->final_transform * extra_matrix);
					glDisable(GL_TEXTURE_2D);

					const Vector<Point2> &pts = pline->triangles.size() ? pline->triangles : pline->lines;
					const Vector<Color> &cols = pline->triangles.size() ? pline->triangle_colors : pline->line_colors;
					GLenum prim = pline->triangles.size() ? GL_TRIANGLES : GL_LINES;

					int count = pts.size();
					if (count > 0) {
						Vector<GLfloat> verts;
						verts.resize(count * 2);
						for (int p = 0; p < count; p++) {
							verts.write[p * 2] = pts[p].x;
							verts.write[p * 2 + 1] = pts[p].y;
						}

						if (cols.size() == count) {
							Color c0 = cols[0] * batch.item->final_modulate;
							glColor4f(c0.r, c0.g, c0.b, c0.a);
						} else {
							Color c = batch.item->final_modulate;
							glColor4f(c.r, c.g, c.b, c.a);
						}

						glEnableClientState(GL_VERTEX_ARRAY);
						glVertexPointer(2, GL_FLOAT, 0, verts.ptr());
						glDisableClientState(GL_TEXTURE_COORD_ARRAY);
						glDisableClientState(GL_COLOR_ARRAY);
						glff_canvas_draw_arrays(prim, 0, count);
					}
				} break;

				case Item::Command::TYPE_PRIMITIVE: {
					Item::CommandPrimitive *prim = static_cast<Item::CommandPrimitive *>(command);

					_load_transform2d_gl(batch.item->final_transform * extra_matrix);

					RasterizerStorageGLFF::Texture *tex = prim->texture.is_valid() ? storage->texture_owner.getornull(prim->texture) : nullptr;
					if (tex) {
						tex = tex->get_ptr(); // resolve proxies, see TYPE_RECT above
					}
					if (tex) {
						glEnable(GL_TEXTURE_2D);
						glff_bind_texture(tex);
						glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
					} else {
						glDisable(GL_TEXTURE_2D);
					}

					float scale_u, scale_v;
					_get_tex_uv_scale(tex, scale_u, scale_v);
					int count = prim->points.size();
					if (count > 0 && count <= 4) {
						GLfloat verts[8];
						GLfloat uvs[8];
						for (int p = 0; p < count; p++) {
							verts[p * 2] = prim->points[p].x;
							verts[p * 2 + 1] = prim->points[p].y;
							uvs[p * 2] = ((p < prim->uvs.size()) ? prim->uvs[p].x : 0) * scale_u;
							uvs[p * 2 + 1] = ((p < prim->uvs.size()) ? prim->uvs[p].y : 0) * scale_v;
						}

						Color c = (prim->colors.size() > 0 ? prim->colors[0] : Color(1, 1, 1, 1)) * batch.item->final_modulate;
						glColor4f(c.r, c.g, c.b, c.a);

						glEnableClientState(GL_VERTEX_ARRAY);
						glVertexPointer(2, GL_FLOAT, 0, verts);
						glEnableClientState(GL_TEXTURE_COORD_ARRAY);
						glTexCoordPointer(2, GL_FLOAT, 0, uvs);
						glDisableClientState(GL_COLOR_ARRAY);
						glff_canvas_draw_arrays(count == 3 ? GL_TRIANGLES : GL_TRIANGLE_FAN, 0, count);
					}
				} break;

				case Item::Command::TYPE_POLYGON: {
					Item::CommandPolygon *poly = static_cast<Item::CommandPolygon *>(command);

					int vcount = poly->points.size();
					int icount = poly->indices.size();
					if (vcount > 0) {
						// godot-ports#33: a bone-weighted Polygon2D deforms
						// entirely on the CPU, in world/canvas space --
						// _skin_polygon_vertices() already applies
						// final_transform (and the skeleton sandwich) to
						// every point, so this path loads an identity
						// modelview instead of the usual per-item
						// transform. Every other command in this switch
						// still calls _load_transform2d_gl() itself before
						// drawing, so no explicit restore is needed after.
						Vector<GLfloat> skinned_verts;
						bool skinned = _skin_polygon_vertices(storage, poly, batch.item->final_transform * extra_matrix, _render_item_state.item_group_base_transform, batch.item->skeleton, skinned_verts);
						if (skinned) {
							glMatrixMode(GL_MODELVIEW);
							glLoadIdentity();
						} else {
							_load_transform2d_gl(batch.item->final_transform * extra_matrix);
						}

						RasterizerStorageGLFF::Texture *tex = poly->texture.is_valid() ? storage->texture_owner.getornull(poly->texture) : nullptr;
						if (tex) {
							tex = tex->get_ptr(); // resolve proxies, see TYPE_RECT above
						}
						if (tex) {
							glEnable(GL_TEXTURE_2D);
							glff_bind_texture(tex);
							glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
						} else {
							glDisable(GL_TEXTURE_2D);
						}

						float scale_u, scale_v;
						_get_tex_uv_scale(tex, scale_u, scale_v);
						Vector<GLfloat> verts, uvs, cols;
						uvs.resize(vcount * 2);
						bool has_colors = poly->colors.size() == vcount;
						bool per_vertex_colors = has_colors && poly->colors.size() > 1;
						if (per_vertex_colors) {
							cols.resize(vcount * 4);
						}
						if (!skinned) {
							verts.resize(vcount * 2);
						}
						for (int p = 0; p < vcount; p++) {
							if (!skinned) {
								verts.write[p * 2] = poly->points[p].x;
								verts.write[p * 2 + 1] = poly->points[p].y;
							}
							uvs.write[p * 2] = ((p < poly->uvs.size()) ? poly->uvs[p].x : 0) * scale_u;
							uvs.write[p * 2 + 1] = ((p < poly->uvs.size()) ? poly->uvs[p].y : 0) * scale_v;
							if (per_vertex_colors) {
								Color pc = poly->colors[p] * batch.item->final_modulate;
								cols.write[p * 4] = pc.r;
								cols.write[p * 4 + 1] = pc.g;
								cols.write[p * 4 + 2] = pc.b;
								cols.write[p * 4 + 3] = pc.a;
							}
						}

						glEnableClientState(GL_VERTEX_ARRAY);
						glVertexPointer(2, GL_FLOAT, 0, skinned ? skinned_verts.ptr() : verts.ptr());
						glEnableClientState(GL_TEXTURE_COORD_ARRAY);
						glTexCoordPointer(2, GL_FLOAT, 0, uvs.ptr());

						if (per_vertex_colors) {
							glEnableClientState(GL_COLOR_ARRAY);
							glColorPointer(4, GL_FLOAT, 0, cols.ptr());
						} else {
							glDisableClientState(GL_COLOR_ARRAY);
							Color c = (has_colors ? poly->colors[0] : Color(1, 1, 1, 1)) * batch.item->final_modulate;
							glColor4f(c.r, c.g, c.b, c.a);
						}

						if (icount > 0) {
							Vector<GLushort> idx;
							idx.resize(icount);
							for (int idx_i = 0; idx_i < icount; idx_i++) {
								idx.write[idx_i] = poly->indices[idx_i];
							}
							glff_canvas_draw_elements(GL_TRIANGLES, icount, GL_UNSIGNED_SHORT, idx.ptr());
						} else {
							glff_canvas_draw_arrays(GL_TRIANGLE_FAN, 0, vcount);
						}
					}
				} break;

				case Item::Command::TYPE_CIRCLE: {
					Item::CommandCircle *circle = static_cast<Item::CommandCircle *>(command);

					_load_transform2d_gl(batch.item->final_transform * extra_matrix);
					glDisable(GL_TEXTURE_2D);

					Color c = circle->color * batch.item->final_modulate;
					glColor4f(c.r, c.g, c.b, c.a);

					const int segments = 32;
					GLfloat verts[(segments + 2) * 2];
					verts[0] = circle->pos.x;
					verts[1] = circle->pos.y;
					for (int s = 0; s <= segments; s++) {
						float a = s * (Math_TAU / segments);
						verts[(s + 1) * 2] = circle->pos.x + Math::cos(a) * circle->radius;
						verts[(s + 1) * 2 + 1] = circle->pos.y + Math::sin(a) * circle->radius;
					}

					glEnableClientState(GL_VERTEX_ARRAY);
					glVertexPointer(2, GL_FLOAT, 0, verts);
					glDisableClientState(GL_TEXTURE_COORD_ARRAY);
					glDisableClientState(GL_COLOR_ARRAY);
					glff_canvas_draw_arrays(GL_TRIANGLE_FAN, 0, segments + 2);
				} break;

				case Item::Command::TYPE_MESH: {
					Item::CommandMesh *mesh_cmd = static_cast<Item::CommandMesh *>(command);
					RasterizerStorageGLFF::Mesh *mesh = storage->mesh_owner.getornull(mesh_cmd->mesh);
					if (!mesh) {
						break;
					}
					_load_transform2d_gl(batch.item->final_transform * extra_matrix * mesh_cmd->transform);
					RasterizerStorageGLFF::Texture *tex = mesh_cmd->texture.is_valid() ? storage->texture_owner.getornull(mesh_cmd->texture) : nullptr;
					if (tex) {
						tex = tex->get_ptr();
					}
					_canvas_bind_mesh_texture(tex);
					_canvas_draw_mesh(mesh, tex, mesh_cmd->modulate * batch.item->final_modulate);
					_canvas_reset_texture_matrix();
				} break;

				case Item::Command::TYPE_MULTIMESH: {
					Item::CommandMultiMesh *mm_cmd = static_cast<Item::CommandMultiMesh *>(command);
					RasterizerStorageGLFF::MultiMesh *mm = storage->multimesh_owner.getornull(mm_cmd->multimesh);
					if (!mm) {
						break;
					}
					RasterizerStorageGLFF::Texture *tex = mm_cmd->texture.is_valid() ? storage->texture_owner.getornull(mm_cmd->texture) : nullptr;
					if (tex) {
						tex = tex->get_ptr();
					}
					_canvas_draw_multimesh(storage, mm, batch.item->final_transform * extra_matrix, tex, batch.item->final_modulate, p_material);
				} break;

				default: {
					// TYPE_PARTICLES (GPU Particles2D): no fixed-function
					// path, not drawn. CPUParticles2D is TYPE_MULTIMESH.
				} break;
			}
		}
	}
}

void RasterizerCanvasGLFF::initialize() {
	batch_constructor();
	batch_initialize();
	// Real, correctness-first per-item rendering for this pass (see class
	// comment) -- the batched fast path is a later optimization, not
	// required for content to render correctly.
	bdata.settings_use_batching = false;
}

RasterizerCanvasGLFF::RasterizerCanvasGLFF() {
	storage = nullptr;
	scene_render = nullptr;
}

RasterizerCanvasGLFF::~RasterizerCanvasGLFF() {
}

int RasterizerCanvasGLFF::batch_buffer_verts(int p_requested) const {
	const String name = "rendering/batching/parameters/batch_buffer_size";
	int vram_mb = RasterizerStorageGLFF::video_memory_mb;
	if (vram_mb > 0 && vram_mb <= 8 && p_requested > 2048 && ProjectSettings::get_singleton()->property_get_revert(name) == Variant(p_requested)) {
		print_verbose(vformat("GLFF: 2D batch buffers %d vertices (default %d capped at 8 MB of video memory or less).", 2048, p_requested));
		return 2048;
	}
	return p_requested;
}
