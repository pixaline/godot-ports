/**************************************************************************/
/*  os_psp.h                                                              */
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


#ifndef OS_PSP_H
#define OS_PSP_H

#include "audio_driver_psp.h"
#include "joypad_psp.h"

#include "core/os/os.h"
#include "core/safe_refcount.h"
#include "drivers/dummy/texture_loader_dummy.h"
#include "main/input_default.h"
#include "servers/audio_server.h"
#include "servers/visual_server.h"

class OS_PSP : public OS {
	enum {
		SCREEN_WIDTH = 480,
		SCREEN_HEIGHT = 272,
	};

	VisualServer *visual_server = nullptr;
	VideoMode current_videomode;
	MainLoop *main_loop = nullptr;
	InputDefault *input = nullptr;
	JoypadPSP *joypad = nullptr;
	AudioDriverPSP audio_driver;
	Ref<ResourceFormatDummyTexture> resource_loader_dummy;

	uint64_t ticks_start = 0;

	static SafeFlag exit_requested;
	const char *executable_path = nullptr;

protected:
	virtual int get_video_driver_count() const;
	virtual const char *get_video_driver_name(int p_driver) const;
	virtual int get_current_video_driver() const;

	virtual void initialize_core();
	virtual Error initialize(const VideoMode &p_desired, int p_video_driver, int p_audio_driver);
	virtual void finalize();
	virtual void finalize_core();

	virtual void set_main_loop(MainLoop *p_main_loop);
	virtual void delete_main_loop();

	virtual bool _check_internal_feature_support(const String &p_feature);

public:
	// Called from the HOME-menu exit callback (another thread).
	static void request_exit();
	// Before the OS/log is usable: print on the debug screen and wait.
	static void show_fatal_error(const char *p_message);
	void set_executable_path(const char *p_path) { executable_path = p_path; }
	virtual String get_executable_path() const;

	virtual String get_name() const;
	virtual String get_model_name() const;

	virtual void alert(const String &p_alert, const String &p_title = "ALERT!");
	virtual String get_stdin_string();

	virtual Point2 get_mouse_position() const;
	virtual int get_mouse_button_state() const;
	virtual void set_window_title(const String &p_title);

	virtual void set_video_mode(const VideoMode &p_video_mode, int p_screen = 0);
	virtual VideoMode get_video_mode(int p_screen = 0) const;
	virtual void get_fullscreen_mode_list(List<VideoMode> *p_list, int p_screen = 0) const;
	virtual Size2 get_window_size() const;
	virtual bool can_draw() const;

	virtual MainLoop *get_main_loop() const;

	virtual Error execute(const String &p_path, const List<String> &p_arguments, bool p_blocking = true, ProcessID *r_child_id = nullptr, String *r_pipe = nullptr, int *r_exitcode = nullptr, bool read_stderr = false, Mutex *p_pipe_mutex = nullptr, bool p_open_console = false);
	virtual Error kill(const ProcessID &p_pid);
	virtual bool is_process_running(const ProcessID &p_pid) const;

	virtual bool has_environment(const String &p_var) const;
	virtual String get_environment(const String &p_var) const;
	virtual bool set_environment(const String &p_var, const String &p_value) const;

	virtual Date get_date(bool utc = false) const;
	virtual Time get_time(bool utc = false) const;
	virtual TimeZoneInfo get_time_zone_info() const;
	virtual uint64_t get_unix_time() const;
	virtual uint64_t get_system_time_secs() const;
	virtual uint64_t get_system_time_msecs() const;
	virtual double get_subsecond_unix_time() const;

	virtual void delay_usec(uint32_t p_usec) const;
	virtual uint64_t get_ticks_usec() const;

	virtual String get_locale() const;
	virtual String get_user_data_dir() const;
	virtual String get_data_path() const;
	virtual String get_config_path() const;
	virtual String get_cache_path() const;
	virtual Error set_cwd(const String &p_cwd);
	virtual int get_processor_count() const;

	virtual PowerState get_power_state();
	virtual int get_power_seconds_left();
	virtual int get_power_percent_left();

	void run();

	OS_PSP();
	~OS_PSP();
};

#endif // OS_PSP_H
