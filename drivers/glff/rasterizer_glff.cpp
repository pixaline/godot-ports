#include "rasterizer_glff.h"

#include "core/os/os.h"

#if defined(__APPLE__)
#include <dlfcn.h>
#elif defined(X11_ENABLED)
// Declared here rather than through <GL/glx.h>, which clashes with GLAD.
extern "C" void (*glXGetProcAddressARB(const GLubyte *p_name))(void);
#endif

// ARB_fragment_program queries (not declared by GLAD).
#define GLFF_GL_FRAGMENT_PROGRAM_ARB 0x8804
#define GLFF_GL_MAX_PROGRAM_NATIVE_ALU_INSTRUCTIONS_ARB 0x880E
// GPUs whose fragment programs are limited to fewer native ALU instructions
// than this (e.g. Radeon 9500-9800/X300-X600 report 64) can't run GLES2's
// scene shaders in hardware; the driver silently falls back to software.
#define GLFF_MIN_GLES2_FRAGMENT_ALU_INSTRUCTIONS 128

typedef void(GLAPIENTRY *GLFFGetProgramivARBProc)(GLenum p_target, GLenum p_pname, GLint *r_params);

static GLFFGetProgramivARBProc _get_program_iv_arb_proc() {
#if defined(__APPLE__)
	return (GLFFGetProgramivARBProc)dlsym(RTLD_DEFAULT, "glGetProgramivARB");
#elif defined(X11_ENABLED)
	return (GLFFGetProgramivARBProc)glXGetProcAddressARB((const GLubyte *)"glGetProgramivARB");
#else
	return nullptr;
#endif
}

RasterizerStorage *RasterizerGLFF::get_storage() {
	return storage;
}

RasterizerCanvas *RasterizerGLFF::get_canvas() {
	return canvas;
}

RasterizerScene *RasterizerGLFF::get_scene() {
	return scene;
}

bool RasterizerGLFF::is_gles2_unsuitable(String &r_reason) {
	const char *renderer = (const char *)glGetString(GL_RENDERER);
	if (renderer && strstr(renderer, "Apple Software Renderer")) {
		r_reason = "the OpenGL context runs on Apple's software renderer";
		return true;
	}

	const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
	if (!extensions || !strstr(extensions, "GL_ARB_fragment_program")) {
		return false;
	}

	GLFFGetProgramivARBProc get_program_iv = _get_program_iv_arb_proc();
	if (!get_program_iv) {
		return false;
	}

	GLint native_alu_instructions = 0;
	get_program_iv(GLFF_GL_FRAGMENT_PROGRAM_ARB, GLFF_GL_MAX_PROGRAM_NATIVE_ALU_INSTRUCTIONS_ARB, &native_alu_instructions);
	while (glGetError() != GL_NO_ERROR) {
		// Clear any error from drivers that don't implement the query.
	}

	if (native_alu_instructions > 0 && native_alu_instructions < GLFF_MIN_GLES2_FRAGMENT_ALU_INSTRUCTIONS) {
		r_reason = vformat("the GPU's fragment programs are limited to %d native ALU instructions, so GLES2 shaders would run in software", native_alu_instructions);
		return true;
	}
	return false;
}

Error RasterizerGLFF::is_viable() {
#ifdef GLAD_ENABLED
	// glGetString is a GLAD function pointer on these platforms.
	if (!gladLoadGL()) {
		return ERR_UNAVAILABLE;
	}
#endif
	// No GLAD/extension loader here at all (unlike GLES2) -- GLFF only
	// ever calls core OpenGL 1.2 entry points (proposal §2's strict
	// floor), which every GL context provides by construction. This is a
	// sanity check, not a capability probe.
	const char *version_str = (const char *)glGetString(GL_VERSION);
	if (!version_str) {
		return ERR_UNAVAILABLE;
	}

	int major = 0, minor = 0;
	if (sscanf(version_str, "%d.%d", &major, &minor) != 2) {
		return ERR_UNAVAILABLE;
	}

	if (major < 1 || (major == 1 && minor < 2)) {
		return ERR_UNAVAILABLE;
	}

	return OK;
}

void RasterizerGLFF::initialize() {
	print_line("OpenGL Renderer (GLFF, fixed-function): " + VisualServer::get_singleton()->get_video_adapter_name());
	storage->initialize();
	canvas->initialize();
	scene->initialize();
}

void RasterizerGLFF::begin_frame(double frame_step) {
	// No per-frame dirty-resource/time bookkeeping needed yet -- Phase 1's
	// milestone (clear + one hardcoded triangle) doesn't depend on it.
	// Revisit if a later phase needs frame-relative shader-free effects
	// (e.g. time-based UV animation) that would read this.
}

void RasterizerGLFF::set_current_render_target(RID p_render_target) {
	// GLFF has no FBO (proposal §2) -- the default framebuffer is always
	// bound, so every render target actually draws straight into the real
	// window backbuffer at glViewport(0,0,width,height). Before switching
	// to a DIFFERENT target (or back to the main screen) and overwriting
	// that same physical region, capture whatever the PREVIOUS target just
	// drew into its own real texture via glCopyTexSubImage2D -- this is
	// what makes SubViewport-as-texture (ViewportContainer, the editor's
	// own 3D panel, camera previews, minimaps) work at all; see the
	// RenderTarget comment in rasterizer_storage_glff.h for the full
	// reasoning (godot-ports#28).
	if (current_render_target.is_valid()) {
		storage->render_target_copy_to_texture(current_render_target);
	}
	current_render_target = p_render_target;
	storage->current_render_target = p_render_target;

	if (p_render_target.is_valid()) {
		RasterizerStorageGLFF::RenderTarget *rt = storage->render_target_owner.getornull(p_render_target);
		if (rt) {
			glViewport(0, 0, rt->width, rt->height);
		}
	} else {
		Size2 window_size = OS::get_singleton()->get_window_size();
		glViewport(0, 0, window_size.width, window_size.height);
	}
}

void RasterizerGLFF::restore_render_target(bool p_3d_was_drawn) {
	// Called mid-viewport (after canvas light shadow updates); must restore
	// the CURRENT target's viewport, not the whole window.
	Size2 target_size = storage->get_current_target_size();
	glViewport(0, 0, target_size.width, target_size.height);
}

void RasterizerGLFF::clear_render_target(const Color &p_color) {
	glClearColor(p_color.r, p_color.g, p_color.b, p_color.a);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void RasterizerGLFF::blit_render_target_to_screen(RID p_render_target, const Rect2 &p_screen_rect, int p_screen) {
	// Not implemented for Phase 1 -- the main viewport never reaches this
	// (render_direct_to_screen is forced on for GLFF, see
	// scene_tree.cpp/visual_server_viewport.cpp:370), and SubViewport-as-
	// screen-attached-texture is deferred future work, same as the
	// SubViewport-as-sampled-texture case in set_current_render_target.
}

void RasterizerGLFF::set_boot_image(const Ref<Image> &p_image, const Color &p_color, bool p_scale, bool p_use_filter) {
	Size2 window_size = OS::get_singleton()->get_window_size();
	glViewport(0, 0, window_size.width, window_size.height);
	glClearColor(p_color.r, p_color.g, p_color.b, 1.0);
	glClear(GL_COLOR_BUFFER_BIT);
	// The boot image itself isn't drawn -- doing so needs the textured-quad
	// path that's Phase 2's job (RasterizerCanvas 2D rendering, #16). The
	// boot *background color* still shows, which is enough for Phase 1.
	end_frame(true);
}

void RasterizerGLFF::end_frame(bool p_swap_buffers) {
	// GLFF draws straight into the window backbuffer and GL 1.2 has no
	// glBlendFuncSeparate, so every alpha-blended draw also lowers the
	// destination alpha. On an alpha-capable visual (per-pixel transparency
	// allowed) the compositor shows that as a see-through window. Force
	// alpha back to opaque unless the window is meant to be transparent.
	if (!OS::get_singleton()->get_window_per_pixel_transparency_enabled()) {
		glDisable(GL_SCISSOR_TEST);
		glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	}

	if (p_swap_buffers) {
		OS::get_singleton()->swap_buffers();
	} else {
		glFinish();
	}
}

void RasterizerGLFF::finalize() {
	storage->finalize();
}

Rasterizer *RasterizerGLFF::_create_current() {
	return memnew(RasterizerGLFF);
}

void RasterizerGLFF::make_current() {
	_create_func = _create_current;
}

void RasterizerGLFF::register_config() {
}

RasterizerGLFF::RasterizerGLFF() {
	storage = memnew(RasterizerStorageGLFF);
	canvas = memnew(RasterizerCanvasGLFF);
	scene = memnew(RasterizerSceneGLFF);
	canvas->storage = storage;
	canvas->scene_render = scene;
	storage->canvas = canvas;
	scene->storage = storage;
}

RasterizerGLFF::~RasterizerGLFF() {
	memdelete(scene);
	memdelete(canvas);
	memdelete(storage);
}
