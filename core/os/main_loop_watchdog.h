/**************************************************************************/
/*  main_loop_watchdog.h                                                  */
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

#pragma once

#include "core/object/class_db.h"
#include "core/os/thread.h"
#include "core/templates/safe_refcount.h"

class MainLoopWatchdog : public Object {
	GDCLASS(MainLoopWatchdog, Object);

public:
	static constexpr int MAX_STACK_FRAMES = 48;

	struct PlatformHooks {
		bool (*is_debugger_attached)() = nullptr;
		bool (*is_main_thread_modal)() = nullptr;
		int (*capture_main_thread)(uint64_t *r_frames, int p_max) = nullptr;
		String (*describe_frames)(const uint64_t *p_frames, int p_count) = nullptr;
		void (*trigger_crash)(double p_stalled_sec, const String &p_message) = nullptr;
	};

private:
	static inline MainLoopWatchdog *singleton = nullptr;
	static inline SafeNumeric<uint64_t> frame_counter{ 0 };
	static inline SafeNumeric<uint32_t> platform_modal_depth{ 0 };
	static PlatformHooks hooks;
	static inline bool allowed = true;
	static inline bool test_stall_pending = false;
	static inline bool test_stall_wait = false;
	static inline double test_stall_sec = 0.0;

	Thread thread;
	SafeFlag exit_requested;
	SafeNumeric<uint64_t> timeout_usec;
	SafeNumeric<int> pause_count;
	uint64_t start_frame = 0;

	Thread announce_thread;
	SafeFlag announce_done;
	double announce_stalled_sec = 0.0;
	String announce_message;
	uint64_t announce_frames[MAX_STACK_FRAMES] = {};
	int announce_frame_count = 0;

	static void _thread_func(void *p_userdata);
	static void _announce_func(void *p_userdata);
	bool _is_externally_paused() const;
	bool _fire(uint64_t p_stalled_usec, uint64_t p_frame);
	static void _run_test_stall();

protected:
	static void _bind_methods();

public:
	static MainLoopWatchdog *get_singleton() { return singleton; }

	_FORCE_INLINE_ static void frame_tick() {
		frame_counter.increment();
		if (unlikely(test_stall_pending)) {
			_run_test_stall();
		}
	}

	static void set_platform_hooks(const PlatformHooks &p_hooks) { hooks = p_hooks; }
	static void begin_platform_modal() { platform_modal_depth.increment(); }
	static void end_platform_modal() {
		frame_counter.increment();
		platform_modal_depth.decrement();
	}
	static void set_allowed(bool p_allowed) { allowed = p_allowed; }
	static void set_test_stall(double p_seconds, bool p_wait);
	static void stop_if_running();

	bool start(double p_timeout_sec = -1.0);
	void stop();
	bool is_running() const;

	void set_timeout(double p_timeout_sec);
	double get_timeout() const;

	void pause();
	void resume();
	bool is_paused() const;

	void notify_progress();

	MainLoopWatchdog();
	~MainLoopWatchdog();
};
