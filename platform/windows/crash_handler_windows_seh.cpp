/**************************************************************************/
/*  crash_handler_windows_seh.cpp                                         */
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

#include "crash_handler_windows.h"

#include "core/config/project_settings.h"
#include "core/object/script_language.h"
#include "core/os/main_loop.h"
#include "core/os/main_loop_watchdog.h"
#include "core/os/os.h"
#include "core/string/print_string.h"
#include "core/version.h"
#include "main/main.h"

#ifdef CRASH_HANDLER_EXCEPTION

#include <psapi.h>
#include <wchar.h>
#include <cstdlib>

#ifdef DEBUG_ENABLED

// Backtrace code based on: https://stackoverflow.com/questions/6205981/windows-c-stack-trace-from-a-running-app

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

#include <psapi.h>

// Some versions of imagehlp.dll lack the proper packing directives themselves
// so we need to do it.
#pragma pack(push, before_imagehlp, 8)
#include <imagehlp.h>
#pragma pack(pop, before_imagehlp)

struct module_data {
	std::string image_name;
	std::string module_name;
	void *base_address = nullptr;
	DWORD load_size;
};

class symbol {
	typedef IMAGEHLP_SYMBOL64 sym_type;
	sym_type *sym;
	static const int max_name_len = 1024;

public:
	symbol(HANDLE process, DWORD64 address) :
			sym((sym_type *)::operator new(sizeof(*sym) + max_name_len)) {
		memset(sym, '\0', sizeof(*sym) + max_name_len);
		sym->SizeOfStruct = sizeof(*sym);
		sym->MaxNameLength = max_name_len;
		DWORD64 displacement;

		SymGetSymFromAddr64(process, address, &displacement, sym);
	}

	std::string name() { return std::string(sym->Name); }
	std::string undecorated_name() {
		if (*sym->Name == '\0') {
			return "<couldn't map PC to fn name>";
		}
		std::vector<char> und_name(max_name_len);
		UnDecorateSymbolName(sym->Name, &und_name[0], max_name_len, UNDNAME_COMPLETE);
		return std::string(&und_name[0], strlen(&und_name[0]));
	}
};

class get_mod_info {
	HANDLE process;

public:
	get_mod_info(HANDLE h) :
			process(h) {}

	module_data operator()(HMODULE module) {
		module_data ret;
		char temp[4096];
		MODULEINFO mi;

		GetModuleInformation(process, module, &mi, sizeof(mi));
		ret.base_address = mi.lpBaseOfDll;
		ret.load_size = mi.SizeOfImage;

		GetModuleFileNameEx(process, module, temp, sizeof(temp));
		ret.image_name = temp;
		GetModuleBaseName(process, module, temp, sizeof(temp));
		ret.module_name = temp;
		std::vector<char> img(ret.image_name.begin(), ret.image_name.end());
		std::vector<char> mod(ret.module_name.begin(), ret.module_name.end());
		SymLoadModule64(process, nullptr, &img[0], &mod[0], (DWORD64)ret.base_address, ret.load_size);
		return ret;
	}
};

static void dump_backtrace(EXCEPTION_POINTERS *ep) {
	HANDLE process = GetCurrentProcess();
	HANDLE hThread = GetCurrentThread();
	DWORD offset_from_symbol = 0;
	IMAGEHLP_LINE64 line = {};
	std::vector<module_data> modules;
	DWORD cbNeeded;
	std::vector<HMODULE> module_handles(1);

	String msg;
	if (ProjectSettings::get_singleton()) {
		msg = GLOBAL_GET("debug/settings/crash_handler/message");
	}

	print_error("\n================================================================");
	print_error(vformat("%s: Program crashed", __FUNCTION__));

	// Print the engine version just before, so that people are reminded to include the version in backtrace reports.
	if (String(GODOT_VERSION_HASH).is_empty()) {
		print_error(vformat("Engine version: %s", GODOT_VERSION_FULL_NAME));
	} else {
		print_error(vformat("Engine version: %s (%s)", GODOT_VERSION_FULL_NAME, GODOT_VERSION_HASH));
	}
	print_error(vformat("Dumping the backtrace. %s", msg));

	// Load the symbols:
	if (!SymInitialize(process, nullptr, false)) {
		return;
	}

	SymSetOptions(SymGetOptions() | SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_EXACT_SYMBOLS);
	EnumProcessModules(process, &module_handles[0], module_handles.size() * sizeof(HMODULE), &cbNeeded);
	module_handles.resize(cbNeeded / sizeof(HMODULE));
	EnumProcessModules(process, &module_handles[0], module_handles.size() * sizeof(HMODULE), &cbNeeded);
	std::transform(module_handles.begin(), module_handles.end(), std::back_inserter(modules), get_mod_info(process));
	void *base = modules[0].base_address;

	// Setup stuff:
	CONTEXT *context = ep->ContextRecord;
	STACKFRAME64 frame;
	bool skip_first = false;

	frame.AddrPC.Mode = AddrModeFlat;
	frame.AddrStack.Mode = AddrModeFlat;
	frame.AddrFrame.Mode = AddrModeFlat;

#if defined(_M_X64)
	frame.AddrPC.Offset = context->Rip;
	frame.AddrStack.Offset = context->Rsp;
	frame.AddrFrame.Offset = context->Rbp;
#elif defined(_M_ARM64) || defined(_M_ARM64EC)
	frame.AddrPC.Offset = context->Pc;
	frame.AddrStack.Offset = context->Sp;
	frame.AddrFrame.Offset = context->Fp;
#elif defined(_M_ARM)
	frame.AddrPC.Offset = context->Pc;
	frame.AddrStack.Offset = context->Sp;
	frame.AddrFrame.Offset = context->R11;
#else
	frame.AddrPC.Offset = context->Eip;
	frame.AddrStack.Offset = context->Esp;
	frame.AddrFrame.Offset = context->Ebp;

	// Skip the first one to avoid a duplicate on 32-bit mode
	skip_first = true;
#endif

	line.SizeOfStruct = sizeof(line);
	IMAGE_NT_HEADERS *h = ImageNtHeader(base);
	DWORD image_type = h->FileHeader.Machine;

	int n = 0;
	do {
		if (skip_first) {
			skip_first = false;
		} else {
			if (frame.AddrPC.Offset != 0) {
				std::string fnName = symbol(process, frame.AddrPC.Offset).undecorated_name();

				if (SymGetLineFromAddr64(process, frame.AddrPC.Offset, &offset_from_symbol, &line)) {
					print_error(vformat("[%d] %s (%s:%d)", n, fnName.c_str(), (char *)line.FileName, (int)line.LineNumber));
				} else {
					print_error(vformat("[%d] %s", n, fnName.c_str()));
				}
			} else {
				print_error(vformat("[%d] ???", n));
			}

			n++;
		}

		if (!StackWalk64(image_type, process, hThread, &frame, context, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr)) {
			break;
		}
	} while (frame.AddrReturn.Offset != 0 && n < 256);

	print_error("-- END OF C++ BACKTRACE --");
	print_error("================================================================");

	SymCleanup(process);

	for (const Ref<ScriptBacktrace> &backtrace : ScriptServer::capture_script_backtraces(false)) {
		if (!backtrace->is_empty()) {
			print_error(backtrace->format());
			print_error(vformat("-- END OF %s BACKTRACE --", backtrace->get_language_name().to_upper()));
			print_error("================================================================");
		}
	}
}

#endif // DEBUG_ENABLED

#ifndef TOOLS_ENABLED

typedef LONG(NTAPI *LdrLockLoaderLockFn)(ULONG p_flags, ULONG *r_disposition, PVOID *r_cookie);
typedef LONG(NTAPI *LdrUnlockLoaderLockFn)(ULONG p_flags, PVOID p_cookie);
static constexpr ULONG LDR_LOCK_LOADER_LOCK_FLAG_TRY_ONLY = 0x2;
static constexpr ULONG LDR_LOCK_LOADER_LOCK_DISPOSITION_LOCK_ACQUIRED = 1;

static LdrLockLoaderLockFn ldr_lock_loader_lock = nullptr;
static LdrUnlockLoaderLockFn ldr_unlock_loader_lock = nullptr;

static bool loader_lock_held_by_other_thread() {
	if (!ldr_lock_loader_lock || !ldr_unlock_loader_lock) {
		return false;
	}
	ULONG disposition = 0;
	PVOID cookie = nullptr;
	if (ldr_lock_loader_lock(LDR_LOCK_LOADER_LOCK_FLAG_TRY_ONLY, &disposition, &cookie) < 0) {
		return false;
	}
	if (disposition != LDR_LOCK_LOADER_LOCK_DISPOSITION_LOCK_ACQUIRED) {
		return true;
	}
	ldr_unlock_loader_lock(0, cookie);
	return false;
}

static WCHAR crash_reporter_exe_path[MAX_PATH] = {};
static volatile LONG crash_reporter_launched = 0;

static void launch_crash_reporter(bool p_from_stall) {
	const WCHAR *own_cmdline = GetCommandLineW();
	if (own_cmdline != nullptr && wcsstr(own_cmdline, L"--crash_report") != nullptr) {
		return;
	}

	WCHAR exe_path[MAX_PATH];
	if (crash_reporter_exe_path[0] != 0) {
		wcscpy_s(exe_path, crash_reporter_exe_path);
	} else {
		if (p_from_stall) {
			return;
		}
		const DWORD exe_len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
		if (exe_len == 0 || exe_len >= MAX_PATH) {
			return;
		}
	}

	if (p_from_stall && loader_lock_held_by_other_thread()) {
		return;
	}
	if (InterlockedExchange(&crash_reporter_launched, 1) != 0) {
		return;
	}

	WCHAR cmdline[MAX_PATH + 256];
	swprintf_s(cmdline, L"\"%s\" --rendering-method gl_compatibility -- --crash_report --crash_pid=%lu", exe_path, GetCurrentProcessId());

	STARTUPINFOW si = {};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi = {};

	if (CreateProcessW(exe_path, cmdline, nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
}

#endif // !TOOLS_ENABLED

static DWORD crash_handler_report(EXCEPTION_POINTERS *ep, bool p_from_stall) {
	if (OS::get_singleton() == nullptr || OS::get_singleton()->is_disable_crash_handler() || IsDebuggerPresent()) {
		return EXCEPTION_CONTINUE_SEARCH;
	}

	if (OS::get_singleton()->is_crash_handler_silent()) {
		std::_Exit(0);
	}

	// Tell MainLoop about the crash. This can be handled by users too in Node.
	if (!p_from_stall && OS::get_singleton()->get_main_loop()) {
		OS::get_singleton()->get_main_loop()->notification(MainLoop::NOTIFICATION_CRASH);
	}

#ifdef DEBUG_ENABLED
	dump_backtrace(ep);
#else
	(void)ep;
#endif

#ifndef TOOLS_ENABLED
	launch_crash_reporter(p_from_stall);
#endif

	// Pass the exception to the OS
	return EXCEPTION_CONTINUE_SEARCH;
}

DWORD CrashHandlerException(EXCEPTION_POINTERS *ep) {
	return crash_handler_report(ep, false);
}

static constexpr DWORD MAIN_LOOP_STALL_EXCEPTION = 0xE57A11ED;
static constexpr DWORD STALL_HIJACK_WAIT_MS = 5000;
static constexpr DWORD STALL_MAIN_CRASH_WAIT_MS = 30000;

static HANDLE stall_main_thread = nullptr;
static DWORD stall_main_thread_id = 0;
static ULONG_PTR stall_main_stack_low = 0;
static ULONG_PTR stall_main_stack_high = 0;
static CONTEXT stall_main_context;
static volatile LONG stall_stub_entered = 0;
static double stall_seconds = 0.0;
static EXCEPTION_RECORD stall_record;
static CONTEXT stall_crash_context;
static EXCEPTION_POINTERS stall_pointers;

static void stall_build_pointers(const CONTEXT *p_context) {
	stall_crash_context = *p_context;
	stall_record = {};
	stall_record.ExceptionCode = MAIN_LOOP_STALL_EXCEPTION;
	stall_record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
#if defined(_M_X64)
	stall_record.ExceptionAddress = (PVOID)stall_crash_context.Rip;
#endif
	stall_record.NumberParameters = 1;
	stall_record.ExceptionInformation[0] = (ULONG_PTR)(stall_seconds * 1000.0);
	stall_pointers.ExceptionRecord = &stall_record;
	stall_pointers.ContextRecord = &stall_crash_context;
}

static void stall_crash_current_thread(bool p_main_thread) {
	if (p_main_thread) {
		crash_handler_report(&stall_pointers, true);
	}
#ifndef TOOLS_ENABLED
	else if (!OS::get_singleton()->is_disable_crash_handler() && !IsDebuggerPresent()) {
		launch_crash_reporter(true);
	}
#endif

	UnhandledExceptionFilter(&stall_pointers);
	TerminateProcess(GetCurrentProcess(), MAIN_LOOP_STALL_EXCEPTION);
}

static LONG stall_stub_filter() {
	UnhandledExceptionFilter(&stall_pointers);
	TerminateProcess(GetCurrentProcess(), MAIN_LOOP_STALL_EXCEPTION);
	return EXCEPTION_EXECUTE_HANDLER;
}

static void stall_hijack_stub() {
	InterlockedExchange(&stall_stub_entered, 1);
	__try {
		stall_crash_current_thread(true);
	} __except (stall_stub_filter()) {
	}
	TerminateProcess(GetCurrentProcess(), MAIN_LOOP_STALL_EXCEPTION);
}

#if defined(_M_X64)
static int stall_unwind(CONTEXT *p_context, uint64_t *r_frames, int p_max) {
	volatile int count = 0;
	__try {
		while (count < p_max && p_context->Rip != 0) {
			r_frames[count] = p_context->Rip;
			count = count + 1;
			const DWORD64 rsp = p_context->Rsp;
			if (rsp < stall_main_stack_low || rsp >= stall_main_stack_high) {
				break;
			}
			DWORD64 image_base = 0;
			PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(p_context->Rip, &image_base, nullptr);
			if (function) {
				PVOID handler_data = nullptr;
				DWORD64 establisher_frame = 0;
				RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, p_context->Rip, function, p_context, &handler_data, &establisher_frame, nullptr);
			} else {
				p_context->Rip = *(DWORD64 *)rsp;
				p_context->Rsp = rsp + 8;
			}
			if (p_context->Rsp <= rsp) {
				break;
			}
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
	return count;
}
#endif

static int stall_capture_main_thread(uint64_t *r_frames, int p_max) {
	int count = 0;
#if defined(_M_X64)
	if (!stall_main_thread) {
		return 0;
	}
	if (SuspendThread(stall_main_thread) != (DWORD)-1) {
		CONTEXT context = {};
		context.ContextFlags = CONTEXT_FULL;
		if (GetThreadContext(stall_main_thread, &context)) {
			count = stall_unwind(&context, r_frames, p_max);
		}
		ResumeThread(stall_main_thread);
	}
#endif
	return count;
}

static String stall_describe_frames(const uint64_t *p_frames, int p_count) {
	String result;
	for (int i = 0; i < p_count; i++) {
		MEMORY_BASIC_INFORMATION info = {};
		WCHAR path[MAX_PATH];
		result += "\n  ";
		if (VirtualQuery((LPCVOID)p_frames[i], &info, sizeof(info)) == sizeof(info) && info.Type == MEM_IMAGE && info.AllocationBase && GetMappedFileNameW(GetCurrentProcess(), info.AllocationBase, path, MAX_PATH)) {
			result += String::utf16((const char16_t *)path).get_file() + "+0x" + String::num_uint64(p_frames[i] - (uint64_t)info.AllocationBase, 16);
		} else {
			result += "0x" + String::num_uint64(p_frames[i], 16);
		}
	}
	return result;
}

static bool stall_hijack_main_thread() {
#if defined(_M_X64)
	if (SuspendThread(stall_main_thread) == (DWORD)-1) {
		return false;
	}
	stall_main_context = {};
	stall_main_context.ContextFlags = CONTEXT_FULL;
	if (!GetThreadContext(stall_main_thread, &stall_main_context)) {
		ResumeThread(stall_main_thread);
		return false;
	}
	stall_build_pointers(&stall_main_context);
	CONTEXT redirected = stall_main_context;
	redirected.Rsp = ((stall_main_context.Rsp - 256) & ~(DWORD64)15) - 8;
	redirected.Rip = (DWORD64)&stall_hijack_stub;
	redirected.EFlags &= ~(DWORD)0x500;
	redirected.MxCsr = 0x1F80;
	redirected.FltSave.MxCsr = 0x1F80;
	const bool redirected_ok = SetThreadContext(stall_main_thread, &redirected);
	ResumeThread(stall_main_thread);
	if (!redirected_ok) {
		return false;
	}

	for (DWORD waited = 0; waited < STALL_HIJACK_WAIT_MS && !stall_stub_entered; waited += 50) {
		Sleep(50);
	}
	if (stall_stub_entered || SuspendThread(stall_main_thread) == (DWORD)-1) {
		return true;
	}
	CONTEXT current = {};
	current.ContextFlags = CONTEXT_CONTROL;
	const bool pending = !stall_stub_entered && GetThreadContext(stall_main_thread, &current) && current.Rip == redirected.Rip;
	if (pending) {
		SetThreadContext(stall_main_thread, &stall_main_context);
	}
	ResumeThread(stall_main_thread);
	return !pending;
#else
	return false;
#endif
}

static bool stall_is_debugger_attached() {
	return IsDebuggerPresent();
}

static bool stall_is_main_thread_modal() {
	if (!stall_main_thread_id) {
		return false;
	}
	GUITHREADINFO info = {};
	info.cbSize = sizeof(info);
	if (!GetGUIThreadInfo(stall_main_thread_id, &info)) {
		return false;
	}
	return (info.flags & (GUI_INMENUMODE | GUI_SYSTEMMENUMODE | GUI_POPUPMENUMODE | GUI_INMOVESIZE)) != 0;
}

static void stall_trigger_crash(double p_stalled_sec, const String &p_message) {
	(void)p_message;
	stall_seconds = p_stalled_sec;
	if (stall_main_thread && !IsDebuggerPresent() && stall_hijack_main_thread()) {
		Sleep(STALL_MAIN_CRASH_WAIT_MS);
	}
	CONTEXT context = {};
	RtlCaptureContext(&context);
	stall_build_pointers(&context);
	stall_crash_current_thread(false);
}

static void stall_watchdog_initialize() {
	if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &stall_main_thread, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0)) {
		stall_main_thread = nullptr;
	}
	stall_main_thread_id = GetCurrentThreadId();
	GetCurrentThreadStackLimits(&stall_main_stack_low, &stall_main_stack_high);

#ifndef TOOLS_ENABLED
	HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	if (ntdll) {
		ldr_lock_loader_lock = (LdrLockLoaderLockFn)(void *)GetProcAddress(ntdll, "LdrLockLoaderLock");
		ldr_unlock_loader_lock = (LdrUnlockLoaderLockFn)(void *)GetProcAddress(ntdll, "LdrUnlockLoaderLock");
	}
	const DWORD exe_len = GetModuleFileNameW(nullptr, crash_reporter_exe_path, MAX_PATH);
	if (exe_len == 0 || exe_len >= MAX_PATH) {
		crash_reporter_exe_path[0] = 0;
	}
#endif

	MainLoopWatchdog::PlatformHooks hooks;
	hooks.is_debugger_attached = stall_is_debugger_attached;
	hooks.is_main_thread_modal = stall_is_main_thread_modal;
	hooks.capture_main_thread = stall_capture_main_thread;
	hooks.describe_frames = stall_describe_frames;
	hooks.trigger_crash = stall_trigger_crash;
	MainLoopWatchdog::set_platform_hooks(hooks);
}
#endif

CrashHandler::CrashHandler() {
	disabled = false;
}

CrashHandler::~CrashHandler() {
}

void CrashHandler::disable() {
	if (disabled) {
		return;
	}

	disabled = true;
}

void CrashHandler::initialize() {
#ifdef CRASH_HANDLER_EXCEPTION
	stall_watchdog_initialize();
#endif
}
