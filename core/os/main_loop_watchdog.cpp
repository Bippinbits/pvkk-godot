/**************************************************************************/
/*  main_loop_watchdog.cpp                                                */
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

#include "main_loop_watchdog.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/debugger/engine_debugger.h"
#include "core/os/os.h"

static constexpr uint64_t POLL_SLICE_USEC = 50000;
static constexpr int POLL_SLICES = 5;
static constexpr uint64_t MAX_COUNTED_STEP_USEC = 1000000;
static constexpr uint64_t ANNOUNCE_WAIT_USEC = 3000000;
static constexpr uint64_t TEST_STALL_AFTER_FRAMES = 120;

MainLoopWatchdog::PlatformHooks MainLoopWatchdog::hooks;

void MainLoopWatchdog::_bind_methods() {
	ClassDB::bind_method(D_METHOD("start", "timeout_sec"), &MainLoopWatchdog::start, DEFVAL(-1.0));
	ClassDB::bind_method(D_METHOD("stop"), &MainLoopWatchdog::stop);
	ClassDB::bind_method(D_METHOD("is_running"), &MainLoopWatchdog::is_running);
	ClassDB::bind_method(D_METHOD("set_timeout", "timeout_sec"), &MainLoopWatchdog::set_timeout);
	ClassDB::bind_method(D_METHOD("get_timeout"), &MainLoopWatchdog::get_timeout);
	ClassDB::bind_method(D_METHOD("pause"), &MainLoopWatchdog::pause);
	ClassDB::bind_method(D_METHOD("resume"), &MainLoopWatchdog::resume);
	ClassDB::bind_method(D_METHOD("is_paused"), &MainLoopWatchdog::is_paused);
	ClassDB::bind_method(D_METHOD("notify_progress"), &MainLoopWatchdog::notify_progress);

	ADD_SIGNAL(MethodInfo("stall_detected", PropertyInfo(Variant::FLOAT, "stalled_sec"), PropertyInfo(Variant::STRING, "message")));
	ADD_SIGNAL(MethodInfo("stall_recovered", PropertyInfo(Variant::FLOAT, "stalled_sec")));
}

void MainLoopWatchdog::set_test_stall(double p_seconds, bool p_wait) {
	test_stall_sec = p_seconds;
	test_stall_wait = p_wait;
	test_stall_pending = p_seconds > 0.0;
}

void MainLoopWatchdog::_run_test_stall() {
	if (!singleton || !singleton->is_running() || frame_counter.get() - singleton->start_frame < TEST_STALL_AFTER_FRAMES) {
		return;
	}
	test_stall_pending = false;
	const uint64_t duration = uint64_t(test_stall_sec * 1000000.0);
	print_line(vformat("Testing main loop stall watchdog: blocking the main thread for %.1f s (%s).", test_stall_sec, test_stall_wait ? "wait" : "busy"));
	if (test_stall_wait) {
		OS::get_singleton()->delay_usec(duration);
		return;
	}
	const uint64_t begin = OS::get_singleton()->get_ticks_usec();
	while (OS::get_singleton()->get_ticks_usec() - begin < duration) {
	}
}

bool MainLoopWatchdog::_is_externally_paused() const {
	if (pause_count.get() > 0 || platform_modal_depth.get() > 0) {
		return true;
	}
	if (hooks.is_debugger_attached && hooks.is_debugger_attached()) {
		return true;
	}
	return hooks.is_main_thread_modal && hooks.is_main_thread_modal();
}

void MainLoopWatchdog::_thread_func(void *p_userdata) {
	MainLoopWatchdog *wd = static_cast<MainLoopWatchdog *>(p_userdata);
	uint64_t last_frame = frame_counter.get();
	uint64_t last_tick = OS::get_singleton()->get_ticks_usec();
	uint64_t stalled_usec = 0;

	while (!wd->exit_requested.is_set()) {
		for (int i = 0; i < POLL_SLICES && !wd->exit_requested.is_set(); i++) {
			OS::get_singleton()->delay_usec(POLL_SLICE_USEC);
		}
		if (wd->exit_requested.is_set()) {
			break;
		}

		const uint64_t now = OS::get_singleton()->get_ticks_usec();
		const uint64_t step = MIN(now - last_tick, MAX_COUNTED_STEP_USEC);
		last_tick = now;

		const uint64_t frame = frame_counter.get();
		if (frame != last_frame || wd->_is_externally_paused()) {
			last_frame = frame;
			stalled_usec = 0;
			continue;
		}

		stalled_usec += step;
		if (stalled_usec < wd->timeout_usec.get()) {
			continue;
		}
		if (frame_counter.get() != last_frame) {
			last_frame = frame_counter.get();
			stalled_usec = 0;
			continue;
		}
		if (!wd->_fire(stalled_usec, last_frame)) {
			return;
		}
		last_frame = frame_counter.get();
		last_tick = OS::get_singleton()->get_ticks_usec();
		stalled_usec = 0;
	}
}

void MainLoopWatchdog::_announce_func(void *p_userdata) {
	MainLoopWatchdog *wd = static_cast<MainLoopWatchdog *>(p_userdata);
	String message = wd->announce_message;
	if (hooks.describe_frames && wd->announce_frame_count > 0) {
		const String stack = hooks.describe_frames(wd->announce_frames, wd->announce_frame_count);
		if (!stack.is_empty()) {
			message += "\nMain thread stack: " + stack;
		}
	}
	wd->announce_message = message;
	ERR_PRINT(message);
	wd->emit_signal(SNAME("stall_detected"), wd->announce_stalled_sec, message);
	wd->announce_done.set();
}

bool MainLoopWatchdog::_fire(uint64_t p_stalled_usec, uint64_t p_frame) {
	const double stalled_sec = p_stalled_usec / 1000000.0;
	const String base_message = vformat("Main loop stall: no frame for %.1f s (stall watchdog timeout %.0f s).", stalled_sec, get_timeout());
	announce_stalled_sec = stalled_sec;
	announce_message = base_message;
	announce_frame_count = hooks.capture_main_thread ? CLAMP(hooks.capture_main_thread(announce_frames, MAX_STACK_FRAMES), 0, MAX_STACK_FRAMES) : 0;
	announce_done.clear();

	announce_thread.start(_announce_func, this);
	const uint64_t begin = OS::get_singleton()->get_ticks_usec();
	while (!announce_done.is_set() && OS::get_singleton()->get_ticks_usec() - begin < ANNOUNCE_WAIT_USEC) {
		OS::get_singleton()->delay_usec(POLL_SLICE_USEC);
	}

	const String message = announce_done.is_set() ? announce_message : base_message;
	if (frame_counter.get() == p_frame && !exit_requested.is_set()) {
		if (hooks.trigger_crash) {
			hooks.trigger_crash(stalled_sec, message);
		}
		CRASH_NOW_MSG(message);
	}

	while (!announce_done.is_set() && !exit_requested.is_set()) {
		OS::get_singleton()->delay_usec(POLL_SLICE_USEC);
	}
	if (!announce_done.is_set()) {
		return false;
	}
	announce_thread.wait_to_finish();
	print_line(vformat("Main loop stall recovered after %.1f s or more.", stalled_sec));
	emit_signal(SNAME("stall_recovered"), stalled_sec);
	return !exit_requested.is_set();
}

bool MainLoopWatchdog::start(double p_timeout_sec) {
	ERR_FAIL_COND_V_MSG(!Thread::is_main_thread(), false, "MainLoopWatchdog.start() must be called from the main thread.");
	if (!allowed || Engine::get_singleton()->is_editor_hint() || Engine::get_singleton()->is_project_manager_hint() || EngineDebugger::is_active()) {
		return false;
	}
	if (hooks.is_debugger_attached && hooks.is_debugger_attached()) {
		return false;
	}
	const double timeout = p_timeout_sec >= 0.0 ? p_timeout_sec : double(GLOBAL_GET("application/run/stall_watchdog_timeout_sec"));
	if (timeout <= 0.0) {
		return false;
	}
	timeout_usec.set(uint64_t(timeout * 1000000.0));
	frame_counter.increment();
	if (thread.is_started()) {
		return true;
	}
	start_frame = frame_counter.get();
	exit_requested.clear();
	Thread::Settings settings;
	settings.priority = Thread::PRIORITY_HIGH;
	thread.start(_thread_func, this, settings);
	print_verbose(vformat("Main loop stall watchdog started (timeout %.0f s).", timeout));
	return true;
}

void MainLoopWatchdog::stop() {
	if (!thread.is_started()) {
		return;
	}
	exit_requested.set();
	thread.wait_to_finish();
}

void MainLoopWatchdog::stop_if_running() {
	if (singleton) {
		singleton->stop();
	}
}

bool MainLoopWatchdog::is_running() const {
	return thread.is_started() && !exit_requested.is_set();
}

void MainLoopWatchdog::set_timeout(double p_timeout_sec) {
	ERR_FAIL_COND_MSG(p_timeout_sec <= 0.0, "Stall watchdog timeout must be positive; use stop() or pause() to disable it.");
	frame_counter.increment();
	timeout_usec.set(uint64_t(p_timeout_sec * 1000000.0));
}

double MainLoopWatchdog::get_timeout() const {
	return timeout_usec.get() / 1000000.0;
}

void MainLoopWatchdog::pause() {
	pause_count.increment();
}

void MainLoopWatchdog::resume() {
	ERR_FAIL_COND_MSG(pause_count.get() <= 0, "MainLoopWatchdog.resume() called without a matching pause().");
	frame_counter.increment();
	pause_count.decrement();
}

bool MainLoopWatchdog::is_paused() const {
	return pause_count.get() > 0;
}

void MainLoopWatchdog::notify_progress() {
	frame_counter.increment();
}

MainLoopWatchdog::MainLoopWatchdog() {
	singleton = this;
	timeout_usec.set(15 * 1000000ULL);
}

MainLoopWatchdog::~MainLoopWatchdog() {
	stop();
	singleton = nullptr;
}
