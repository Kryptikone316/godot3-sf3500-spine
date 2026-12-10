/* SF3500 platform for Godot 3.3.4: no X11, no GL. The software rasterizer draws
 * into an RGB565 frame that is handed to the device's display driver (glue/hwdisp);
 * the pad comes from cubevol's shared word (glue/joykey) and is fed to the input
 * system as joypad button events. */
#ifndef OS_SF3500_H
#define OS_SF3500_H

#include "audio_driver_sf3500.h"
#include "drivers/unix/os_unix.h"
#include "main/input_default.h"
#include "servers/visual/rasterizer.h"
#include "servers/visual_server.h"

class OS_SF3500 : public OS_Unix {

	VisualServer *visual_server;
	VideoMode current_videomode;
	List<String> args;
	MainLoop *main_loop;

	bool grab;
	bool force_quit;

	InputDefault *input;
	AudioDriverSF3500 driver_sf3500;

	int video_driver_index;

	// pad
	unsigned int pad_prev;
	uint64_t frame_count;
	uint64_t last_script_ms;
	bool perf_enabled;
	bool test_hook_done;
	// frame burst capture (diagnostics): hold L1+R1, the next frames are kept in memory and written to capture/ afterwards
	bool capture_enabled;
	bool capture_prev_combo;
	int capture_left, capture_taken, capture_max;
	uint8_t *capture_buf;
	int capture_w, capture_h;
	void _capture_begin();
	void _capture_frame(const uint16_t *px, int w, int h);
	void _capture_write();
	bool gui_hook_done;
	uint64_t gui_hook_after_ms;

	void _poll_pad();
	void _scripted_pad();
	void _apply_pad(unsigned int now);
	unsigned int _mouse_filter(unsigned int now);
	void _cursor_draw(uint16_t *fb, int w, int h);
	void _cursor_restore(uint16_t *fb, int w, int h);
	bool scene_hook_done;

	virtual void delete_main_loop();

protected:
	virtual int get_video_driver_count() const;
	virtual const char *get_video_driver_name(int p_driver) const;
	virtual int get_current_video_driver() const;
	virtual int get_audio_driver_count() const;
	virtual const char *get_audio_driver_name(int p_driver) const;

	virtual void initialize_core();
	virtual Error initialize(const VideoMode &p_desired, int p_video_driver, int p_audio_driver);
	virtual void finalize();

	virtual void set_main_loop(MainLoop *p_main_loop);

public:
	virtual String get_name() const;

	virtual void set_mouse_show(bool p_show);
	virtual void set_mouse_grab(bool p_grab);
	virtual bool is_mouse_grab_enabled() const;
	virtual Point2 get_mouse_position() const;
	virtual int get_mouse_button_state() const;
	virtual void set_window_title(const String &p_title);

	virtual MainLoop *get_main_loop() const;

	virtual bool can_draw() const;
	virtual void swap_buffers();

	virtual void set_video_mode(const VideoMode &p_video_mode, int p_screen = 0);
	virtual VideoMode get_video_mode(int p_screen = 0) const;
	virtual void get_fullscreen_mode_list(List<VideoMode> *p_list, int p_screen = 0) const;

	virtual Size2 get_window_size() const;

	virtual void move_window_to_foreground();

	void run();

	virtual bool _check_internal_feature_support(const String &p_feature);

	virtual String get_config_path() const;
	virtual String get_data_path() const;
	virtual String get_cache_path() const;

	virtual String get_system_dir(SystemDir p_dir, bool p_shared_storage = true) const;

	OS_SF3500();
};

#endif
