/**************************************************************************/
/*  os_psp.cpp                                                            */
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


#include "os_psp.h"

#include "core/io/logger.h"
#include "core/os/dir_access.h"
#include "core/os/file_access.h"
#include "core/print_string.h"
#include "core/object.h"
#include "core/resource.h"
#include "core/script_language.h"
#include "core/image.h"
#include "scene/resources/animation.h"
#include "scene/resources/concave_polygon_shape.h"
#include "drivers/glff/rasterizer_storage_glff.h"
#include <malloc.h>
#include <pspsysmem.h>
#include "drivers/glff/rasterizer_glff.h"
#include "drivers/unix/dir_access_unix.h"
#include "drivers/unix/file_access_unix.h"
#include "main/main.h"
#include "main/performance.h"
#include "core/engine.h"
#include "servers/visual/visual_server_raster.h"

#include "gl_gu.h"

#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspkernel.h>
#include <psppower.h>
#include <psputility.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

SafeFlag OS_PSP::exit_requested;

#ifndef PSP_GU_LIST_KB
#define PSP_GU_LIST_KB 1024
#endif

// pspDebugScreen writes into VRAM where the GE's framebuffers live, so it
// stops once the renderer is up.
static bool psp_debug_screen_active = true;

#ifdef PSP_DEBUG_SCREEN_ENABLED
// Mirrors the engine log onto the screen until the renderer starts.
class PSPDebugScreenLogger : public Logger {
public:
	virtual void logv(const char *p_format, va_list p_list, bool p_err) _PRINTF_FORMAT_ATTRIBUTE_2_0 {
		if (!psp_debug_screen_active || !should_log(p_err)) {
			return;
		}
		char buf[512];
		vsnprintf(buf, sizeof(buf), p_format, p_list);
		pspDebugScreenPrintf("%s", buf);
	}
};
#endif

void OS_PSP::request_exit() {
	exit_requested.set();
}

void OS_PSP::show_fatal_error(const char *p_message) {
	fprintf(stderr, "FATAL: %s\n", p_message);
	if (!psp_debug_screen_active) {
		gl_gu_shutdown(); // hand VRAM back to the debug screen
		psp_debug_screen_active = true;
		pspDebugScreenInit();
	}
#ifndef PSP_DEBUG_SCREEN_ENABLED
	else {
		pspDebugScreenInit();
	}
#endif
	pspDebugScreenPrintf("\nFATAL: %s\n", p_message);
	sceKernelDelayThread(5 * 1000 * 1000);
}

/* Drivers */

// Indices follow OS::VideoDriver so project settings naming GLES2/GLES3
// resolve; GLFF is used whatever is picked.
int OS_PSP::get_video_driver_count() const {
	return VIDEO_DRIVER_GLFF + 1;
}

const char *OS_PSP::get_video_driver_name(int p_driver) const {
	switch (p_driver) {
		case VIDEO_DRIVER_GLES3:
			return "GLES3";
		case VIDEO_DRIVER_GLES2:
			return "GLES2";
		default:
			return "GLFF";
	}
}

int OS_PSP::get_current_video_driver() const {
	return VIDEO_DRIVER_GLFF;
}

/* Lifecycle */

void OS_PSP::initialize_core() {
	ticks_start = sceKernelGetSystemTimeWide();

	// getcwd() is "host0:" (no slash) for games started from a host folder,
	// and DirAccessUnix can't chdir back to that. Re-enter it with a slash.
	char cwd[256];
	if (getcwd(cwd, sizeof(cwd) - 1) && cwd[0] && cwd[strlen(cwd) - 1] == ':') {
		strcat(cwd, "/");
		chdir(cwd);
	}

	FileAccess::make_default<FileAccessUnix>(FileAccess::ACCESS_RESOURCES);
	FileAccess::make_default<FileAccessUnix>(FileAccess::ACCESS_USERDATA);
	FileAccess::make_default<FileAccessUnix>(FileAccess::ACCESS_FILESYSTEM);
	DirAccess::make_default<DirAccessUnix>(DirAccess::ACCESS_RESOURCES);
	DirAccess::make_default<DirAccessUnix>(DirAccess::ACCESS_USERDATA);
	DirAccess::make_default<DirAccessUnix>(DirAccess::ACCESS_FILESYSTEM);
}

Error OS_PSP::initialize(const VideoMode &p_desired, int p_video_driver, int p_audio_driver) {
	// The screen is fixed; project window settings don't apply.
	current_videomode = p_desired;
	current_videomode.width = SCREEN_WIDTH;
	current_videomode.height = SCREEN_HEIGHT;
	current_videomode.fullscreen = true;
	current_videomode.resizable = false;

	psp_debug_screen_active = false;
	gl_gu_init(PSP_GU_LIST_KB * 1024);
	if (RasterizerGLFF::is_viable() != OK) {
		show_fatal_error("GLFF can't run on the sceGu GL layer.");
		return ERR_UNAVAILABLE;
	}
	RasterizerGLFF::register_config();
	RasterizerGLFF::make_current();
	visual_server = memnew(VisualServerRaster);
	visual_server->init();

	AudioDriverManager::initialize(p_audio_driver);

	input = memnew(InputDefault);
	joypad = memnew(JoypadPSP(input));

	return OK;
}

void OS_PSP::finalize() {
	delete_main_loop();

	visual_server->finish();
	memdelete(visual_server);
	visual_server = nullptr;
	gl_gu_shutdown();

	memdelete(joypad);
	joypad = nullptr;
	memdelete(input);
	input = nullptr;
}

void OS_PSP::finalize_core() {
}

void OS_PSP::set_main_loop(MainLoop *p_main_loop) {
	main_loop = p_main_loop;
	input->set_main_loop(p_main_loop);
}

void OS_PSP::delete_main_loop() {
	if (main_loop) {
		memdelete(main_loop);
	}
	main_loop = nullptr;
}

MainLoop *OS_PSP::get_main_loop() const {
	return main_loop;
}

// Memory report, printed with --verbose (verbose_stdout) once the main
// scene has run a second, and at exit with the peak: where the 64 MB go.
static void _psp_memory_report(const char *p_when) {
	extern char __executable_start[];
	extern char _end[];
	struct mallinfo mi = mallinfo();
	const double MB = 1024.0 * 1024.0;
	print_line(vformat("PSP memory (%s):", p_when));
	print_line(vformat("  program (code, data, bss): %.2f MB", (double)(_end - __executable_start) / MB));
	print_line(vformat("  heap: %.2f MB in use of %.2f MB arena (%.2f MB free in arena)",
			(double)mi.uordblks / MB, (double)mi.arena / MB, (double)mi.fordblks / MB));
	{
		// The heap block libcglue reserved at the first sbrk isn't visible
		// from mallinfo (arena is only what was taken so far): the real
		// headroom is the largest block malloc can still return.
		size_t lo = 0;
		size_t hi = 64u << 20;
		while (hi - lo > (16u << 10)) {
			size_t mid = lo + (hi - lo) / 2;
			// volatile: GCC drops a malloc/free pair whose result is unused.
			void *volatile p = malloc(mid);
			if (p) {
				free(p);
				lo = mid;
			} else {
				hi = mid;
			}
		}
		print_line(vformat("  headroom: largest malloc possible %.2f MB", (double)lo / MB));
	}
	print_line(vformat("  kernel: %.2f MB free, largest block %.2f MB",
			(double)sceKernelTotalFreeMemSize() / MB, (double)sceKernelMaxFreeMemSize() / MB));
	print_line(vformat("  Godot allocations: %.2f MB now, %.2f MB peak; %d objects",
			(double)Memory::get_mem_usage() / MB, (double)Memory::get_mem_max_usage() / MB, ObjectDB::get_object_count()));
	// Loaded resources by class, with rough sizes where they're cheap to
	// estimate (animation keys, script source kept as UTF-32, images).
	{
		Map<String, int> counts;
		uint64_t anim_bytes = 0;
		uint64_t script_bytes = 0;
		uint64_t image_bytes = 0;
		int concave_faces = 0;
		List<Ref<Resource>> cached;
		ResourceCache::get_cached_resources(&cached);
		for (List<Ref<Resource>>::Element *E = cached.front(); E; E = E->next()) {
			Ref<Resource> r = E->get();
			counts[r->get_class()]++;
			Ref<Animation> anim = r;
			if (anim.is_valid()) {
				for (int t = 0; t < anim->get_track_count(); t++) {
					// Transform keys: time, transition, loc/rot/scale.
					anim_bytes += (uint64_t)anim->track_get_key_count(t) * (anim->track_get_type(t) == Animation::TYPE_TRANSFORM ? 52 : 24);
				}
			}
			Ref<Script> script = r;
			if (script.is_valid()) {
				script_bytes += (uint64_t)script->get_source_code().length() * sizeof(CharType);
			}
			Ref<ConcavePolygonShape> concave = r;
			if (concave.is_valid()) {
				concave_faces += concave->get_faces().size() / 3;
			}
			Ref<Image> img = r;
			if (img.is_valid()) {
				image_bytes += img->get_data().size();
			}
		}
		String line = "  resources:";
		for (Map<String, int>::Element *E = counts.front(); E; E = E->next()) {
			line += " " + E->key() + " " + itos(E->get());
		}
		print_line(line);
		print_line(vformat("  animation keys ~%.2f MB, script source %.2f MB, images %.2f MB",
				(double)anim_bytes / MB, (double)script_bytes / MB, (double)image_bytes / MB));
		print_line(vformat("  trimesh collision: %d faces", concave_faces));
	}
	{
		unsigned int buffer_bytes, copy_bytes, list_bytes;
		gl_gu_get_memory(&buffer_bytes, &copy_bytes, &list_bytes);
		print_line(vformat("  gl_gu: vertex buffers %.2f MB, their GE copies %.2f MB, display list %.2f MB",
				(double)buffer_bytes / MB, (double)copy_bytes / MB, (double)list_bytes / MB));
	}
	RasterizerStorageGLFF *storage = RasterizerStorageGLFF::singleton;
	if (storage) {
		RasterizerStorageGLFF::MeshMemory m = storage->get_mesh_memory();
		print_line(vformat("  textures (GL storage): %.2f MB; largest:", (double)storage->get_texture_memory() / MB));
		Vector<RasterizerStorageGLFF::TextureMemory> textures = storage->get_texture_list(10);
		for (int i = 0; i < textures.size(); i++) {
			const RasterizerStorageGLFF::TextureMemory &t = textures[i];
			String name = t.render_target ? String("(viewport)") : (t.path != String() ? t.path : String("(unnamed)"));
			print_line(vformat("    %d KB  %s  %s stored %s", (int)(t.bytes / 1024), name, vformat("%dx%d", t.width, t.height), vformat("%dx%d", t.alloc_width, t.alloc_height)));
		}
		print_line(vformat("  meshes: %d meshes, %d surfaces, %d vertices", m.meshes, m.surfaces, m.vertices));
		print_line(vformat("    raw %.2f MB, decoded %.2f MB, blend shapes %.2f MB, vertex buffers %.2f MB",
				(double)m.raw / MB, (double)m.decoded / MB, (double)m.blend / MB, (double)m.vbo / MB));
	}
}

// Frame timing, printed every 120 frames with verbose stdout. Everything
// is the PSP's own clock (emulated time in PPSSPP: CPU cost is roughly
// right, GE cost isn't modelled). The frame is split into time blocked at
// the swap (GE, then vblank) and the CPU's own work; process/physics are
// Godot's worst single frame of the last second (Performance monitors).
struct _PSPFrameTiming {
	static const int FRAMES = 120;
	int n = 0;
	uint64_t frame_us = 0;
	uint64_t frame_max_us = 0;
	uint64_t ge_us = 0;
	uint64_t vblank_us = 0;
	uint64_t draws = 0;
	uint64_t vertices = 0;
	uint64_t list_bytes = 0;
	uint64_t list_restarts = 0;
	uint64_t physics_steps = 0;
	uint64_t convert_us = 0;
	uint64_t render_us = 0;
	uint64_t cached_draws = 0;

	void add(uint64_t p_frame_us, uint64_t p_physics_steps) {
		GLGUFrameStats gs;
		gl_gu_get_frame_stats(&gs);
		frame_us += p_frame_us;
		frame_max_us = MAX(frame_max_us, p_frame_us);
		ge_us += gs.ge_wait_us;
		vblank_us += gs.vblank_wait_us;
		draws += gs.draws;
		vertices += gs.vertices;
		list_bytes += gs.list_bytes;
		list_restarts += gs.list_restarts;
		physics_steps += p_physics_steps;
		convert_us += gs.convert_us;
		render_us += gs.render_us;
		cached_draws += gs.cached_draws;
		if (++n < FRAMES) {
			return;
		}
		Performance *perf = Performance::get_singleton();
		double avg = (double)frame_us / n;
		double cpu = (double)(frame_us - ge_us - vblank_us) / n;
		print_line(vformat("PSP frames: %.1f fps, frame %.2f ms avg / %.2f ms max", 1000000.0 / avg, avg / 1000.0, (double)frame_max_us / 1000.0) +
				vformat("; CPU %.2f ms, GE wait %.2f ms, vblank wait %.2f ms", cpu / 1000.0, (double)ge_us / n / 1000.0, (double)vblank_us / n / 1000.0));
		print_line(vformat("  audio thread: %.1f%% of the CPU (mixing, effects, decoding)", (double)AudioDriverPSP::take_mix_us() * 100.0 / (double)frame_us));
		print_line(vformat("  worst frame of last second: process %.2f ms, physics %.2f ms; physics steps/frame %.2f",
				perf->get_monitor(Performance::TIME_PROCESS) * 1000.0, perf->get_monitor(Performance::TIME_PHYSICS_PROCESS) * 1000.0, (double)physics_steps / n));
		print_line(vformat("  render (first draw to swap) %.2f ms, of which vertex conversion %.2f ms", (double)render_us / n / 1000.0, (double)convert_us / n / 1000.0));
		print_line(vformat("  per frame: %d draws (%d from vertex buffers), %d vertices converted, %d KB display list, %.2f list restarts",
				(int)(draws / n), (int)(cached_draws / n), (int)(vertices / n), (int)(list_bytes / n / 1024), (double)list_restarts / n));
		*this = _PSPFrameTiming();
	}
};

void OS_PSP::run() {
	if (!main_loop) {
		return;
	}

	main_loop->init();

	uint64_t frame = 0;
	bool verbose = is_stdout_verbose();
	_PSPFrameTiming timing;
	uint64_t last_ticks = get_ticks_usec();
	uint64_t last_physics_frames = Engine::get_singleton()->get_physics_frames();
	while (!exit_requested.is_set()) {
		joypad->process();
		// Frames are paced by swap_buffers() (vsync), which also lets
		// lower-priority threads run while the GE finishes.
		if (Main::iteration()) {
			break;
		}
		if (verbose) {
			uint64_t now = get_ticks_usec();
			uint64_t physics_frames = Engine::get_singleton()->get_physics_frames();
			timing.add(now - last_ticks, physics_frames - last_physics_frames);
			last_ticks = now;
			last_physics_frames = physics_frames;
		}
		if (++frame == 60 && verbose) {
			_psp_memory_report("main scene running");
		}
	}

	if (is_stdout_verbose()) {
		_psp_memory_report("exit");
	}
	main_loop->finish();
}

/* Identity and features */

String OS_PSP::get_name() const {
	return "PSP";
}

String OS_PSP::get_model_name() const {
	return "PlayStation Portable";
}

bool OS_PSP::_check_internal_feature_support(const String &p_feature) {
	return p_feature == "psp" || p_feature == "mobile";
}

int OS_PSP::get_processor_count() const {
	return 1;
}

String OS_PSP::get_locale() const {
	int lang = PSP_SYSTEMPARAM_LANGUAGE_ENGLISH;
	sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &lang);
	switch (lang) {
		case PSP_SYSTEMPARAM_LANGUAGE_JAPANESE:
			return "ja";
		case PSP_SYSTEMPARAM_LANGUAGE_FRENCH:
			return "fr";
		case PSP_SYSTEMPARAM_LANGUAGE_SPANISH:
			return "es";
		case PSP_SYSTEMPARAM_LANGUAGE_GERMAN:
			return "de";
		case PSP_SYSTEMPARAM_LANGUAGE_ITALIAN:
			return "it";
		case PSP_SYSTEMPARAM_LANGUAGE_DUTCH:
			return "nl";
		case PSP_SYSTEMPARAM_LANGUAGE_PORTUGUESE:
			return "pt";
		case PSP_SYSTEMPARAM_LANGUAGE_RUSSIAN:
			return "ru";
		case PSP_SYSTEMPARAM_LANGUAGE_KOREAN:
			return "ko";
		case PSP_SYSTEMPARAM_LANGUAGE_CHINESE_TRADITIONAL:
			return "zh_TW";
		case PSP_SYSTEMPARAM_LANGUAGE_CHINESE_SIMPLIFIED:
			return "zh_CN";
		default:
			return "en";
	}
}

String OS_PSP::get_executable_path() const {
	// Main only sets the base class's path after loading project settings,
	// which is too late for finding <exec>.pck.
	return executable_path ? String::utf8(executable_path) : OS::get_executable_path();
}
String OS_PSP::get_user_data_dir() const {
	// user:// lives next to the EBOOT: ms0:/PSP/GAME/<game>/userdata
	return get_executable_path().get_base_dir().plus_file("userdata");
}

// Base returns "." for these; keep everything in the game folder instead,
// like user://. OS.get_data_dir()/get_config_dir()/get_cache_dir() use them.
String OS_PSP::get_data_path() const {
	return get_executable_path().get_base_dir();
}

String OS_PSP::get_config_path() const {
	return get_executable_path().get_base_dir();
}

String OS_PSP::get_cache_path() const {
	return get_executable_path().get_base_dir().plus_file("cache");
}

Error OS_PSP::set_cwd(const String &p_cwd) {
	// Used by Main for --path.
	return chdir(p_cwd.utf8().get_data()) == 0 ? OK : ERR_CANT_OPEN;
}

/* Messages */

void OS_PSP::alert(const String &p_alert, const String &p_title) {
	fprintf(stderr, "ALERT: %s: %s\n", p_title.utf8().get_data(), p_alert.utf8().get_data());
#ifdef PSP_DEBUG_SCREEN_ENABLED
	if (psp_debug_screen_active) {
		pspDebugScreenPrintf("ALERT: %s: %s\n", p_title.utf8().get_data(), p_alert.utf8().get_data());
	}
#endif
}

String OS_PSP::get_stdin_string() {
	return "";
}

/* Display (fixed 480x272) */

Point2 OS_PSP::get_mouse_position() const {
	return Point2();
}

int OS_PSP::get_mouse_button_state() const {
	return 0;
}

void OS_PSP::set_window_title(const String &p_title) {
}

void OS_PSP::set_video_mode(const VideoMode &p_video_mode, int p_screen) {
}

OS::VideoMode OS_PSP::get_video_mode(int p_screen) const {
	return current_videomode;
}

void OS_PSP::get_fullscreen_mode_list(List<VideoMode> *p_list, int p_screen) const {
	p_list->push_back(VideoMode(SCREEN_WIDTH, SCREEN_HEIGHT, true, false));
}

Size2 OS_PSP::get_window_size() const {
	return Size2(SCREEN_WIDTH, SCREEN_HEIGHT);
}

bool OS_PSP::can_draw() const {
	return true;
}

void OS_PSP::swap_buffers() {
	gl_gu_swap_buffers(is_vsync_enabled() ? 1 : 0);
}

/* Processes and environment */

Error OS_PSP::execute(const String &p_path, const List<String> &p_arguments, bool p_blocking, ProcessID *r_child_id, String *r_pipe, int *r_exitcode, bool read_stderr, Mutex *p_pipe_mutex, bool p_open_console) {
	return ERR_UNAVAILABLE;
}

Error OS_PSP::kill(const ProcessID &p_pid) {
	return ERR_UNAVAILABLE;
}

bool OS_PSP::is_process_running(const ProcessID &p_pid) const {
	return false;
}

bool OS_PSP::has_environment(const String &p_var) const {
	return getenv(p_var.utf8().get_data()) != nullptr;
}

String OS_PSP::get_environment(const String &p_var) const {
	const char *val = getenv(p_var.utf8().get_data());
	return val ? String::utf8(val) : String();
}

bool OS_PSP::set_environment(const String &p_var, const String &p_value) const {
	return setenv(p_var.utf8().get_data(), p_value.utf8().get_data(), 1) == 0;
}

/* Time */

OS::Date OS_PSP::get_date(bool utc) const {
	time_t t = time(nullptr);
	struct tm lt;
	if (utc) {
		gmtime_r(&t, &lt);
	} else {
		localtime_r(&t, &lt);
	}
	Date ret;
	ret.year = 1900 + lt.tm_year;
	ret.month = (Month)(lt.tm_mon + 1);
	ret.day = lt.tm_mday;
	ret.weekday = (Weekday)lt.tm_wday;
	ret.dst = lt.tm_isdst;
	return ret;
}

OS::Time OS_PSP::get_time(bool utc) const {
	time_t t = time(nullptr);
	struct tm lt;
	if (utc) {
		gmtime_r(&t, &lt);
	} else {
		localtime_r(&t, &lt);
	}
	Time ret;
	ret.hour = lt.tm_hour;
	ret.min = lt.tm_min;
	ret.sec = lt.tm_sec;
	return ret;
}

OS::TimeZoneInfo OS_PSP::get_time_zone_info() const {
	time_t t = time(nullptr);
	struct tm lt;
	localtime_r(&t, &lt);

	char name[16];
	strftime(name, 16, "%Z", &lt);
	name[15] = 0;

	char bias_buf[16];
	strftime(bias_buf, 16, "%z", &lt);
	bias_buf[15] = 0;
	int bias = 0;
	sscanf(bias_buf, "%d", &bias);

	// ISO 8601 (+hhmm) to minutes.
	int hour = bias / 100;
	int minutes = bias % 100;

	TimeZoneInfo ret;
	ret.name = name;
	ret.bias = bias < 0 ? hour * 60 - minutes : hour * 60 + minutes;
	return ret;
}

uint64_t OS_PSP::get_unix_time() const {
	return time(nullptr);
}

uint64_t OS_PSP::get_system_time_secs() const {
	struct timeval tv;
	gettimeofday(&tv, nullptr);
	return uint64_t(tv.tv_sec);
}

uint64_t OS_PSP::get_system_time_msecs() const {
	struct timeval tv;
	gettimeofday(&tv, nullptr);
	return uint64_t(tv.tv_sec) * 1000 + uint64_t(tv.tv_usec) / 1000;
}

double OS_PSP::get_subsecond_unix_time() const {
	// Base returns 0, which would make Time.get_unix_time_from_system() return 0.
	struct timeval tv;
	gettimeofday(&tv, nullptr);
	return (double)tv.tv_sec + (double)tv.tv_usec / 1000000.0;
}

void OS_PSP::delay_usec(uint32_t p_usec) const {
	sceKernelDelayThread(p_usec);
}

uint64_t OS_PSP::get_ticks_usec() const {
	return uint64_t(sceKernelGetSystemTimeWide()) - ticks_start;
}

/* Power */

OS::PowerState OS_PSP::get_power_state() {
	if (!scePowerIsBatteryExist()) {
		return POWERSTATE_NO_BATTERY;
	}
	if (scePowerIsBatteryCharging()) {
		return POWERSTATE_CHARGING;
	}
	if (scePowerIsPowerOnline()) {
		return POWERSTATE_CHARGED;
	}
	return POWERSTATE_ON_BATTERY;
}

int OS_PSP::get_power_seconds_left() {
	int minutes = scePowerGetBatteryLifeTime();
	return minutes >= 0 ? minutes * 60 : -1;
}

int OS_PSP::get_power_percent_left() {
	int percent = scePowerGetBatteryLifePercent();
	return percent >= 0 ? percent : -1;
}

OS_PSP::OS_PSP() {
	Vector<Logger *> loggers;
	loggers.push_back(memnew(StdLogger));
#ifdef PSP_DEBUG_SCREEN_ENABLED
	loggers.push_back(memnew(PSPDebugScreenLogger));
#endif
	_set_logger(memnew(CompositeLogger(loggers)));

	AudioDriverManager::add_driver(&audio_driver);
}

OS_PSP::~OS_PSP() {
}
