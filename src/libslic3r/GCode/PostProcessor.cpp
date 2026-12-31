#include "PostProcessor.hpp"
#include "libslic3r/AgentTestMode.hpp"

#include "libslic3r/Utils.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/PrintBase.hpp"
#include "libslic3r/format.hpp"
#include "libslic3r/I18N.hpp"

#include <boost/algorithm/string.hpp>
#include <boost/log/trivial.hpp>
#include <boost/format.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>

// BBS
#include <iostream>
#include <new>
#include <fstream>
#include <algorithm>
#include <chrono>
#include <mutex>

namespace {

std::mutex                       s_gcode_post_process_plugin_mutex;
Slic3r::GCodePostProcessPluginFn s_gcode_post_process_plugin_fn;

// A copy, so replacing or clearing the dispatcher while an export runs is safe.
Slic3r::GCodePostProcessPluginFn gcode_post_process_plugin_fn()
{
    std::lock_guard<std::mutex> lock(s_gcode_post_process_plugin_mutex);
    return s_gcode_post_process_plugin_fn;
}

}

void Slic3r::set_gcode_post_process_plugin_fn(Slic3r::GCodePostProcessPluginFn fn)
{
    std::lock_guard<std::mutex> lock(s_gcode_post_process_plugin_mutex);
    s_gcode_post_process_plugin_fn = std::move(fn);
}

// The output (stdout and stderr) of a post-processing script: the last k_script_output_cap bytes.
static constexpr size_t k_script_output_cap = 64 * 1024;
struct ScriptOutput
{
    std::string data;
    bool        truncated { false };
    void append(const char *p, size_t n)
    {
        data.append(p, n);
        if (data.size() > k_script_output_cap) {
            data.erase(0, data.size() - k_script_output_cap);
            truncated = true;
        }
    }
};

#ifdef WIN32

// The standard Windows includes.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <shellapi.h>

// https://blogs.msdn.microsoft.com/twistylittlepassagesallalike/2011/04/23/everyone-quotes-command-line-arguments-the-wrong-way/
// This routine appends the given argument to a command line such that CommandLineToArgvW will return the argument string unchanged.
// Arguments in a command line should be separated by spaces; this function does not add these spaces.
// Argument    - Supplies the argument to encode.
// CommandLine - Supplies the command line to which we append the encoded argument string.
static void quote_argv_winapi(const std::wstring &argument, std::wstring &commmand_line_out)
{
	// Don't quote unless we actually need to do so --- hopefully avoid problems if programs won't parse quotes properly.
	if (argument.empty() == false && argument.find_first_of(L" \t\n\v\"") == argument.npos)
		commmand_line_out.append(argument);
	else {
		commmand_line_out.push_back(L'"');
		for (auto it = argument.begin(); ; ++ it) {
			unsigned number_backslashes = 0;
			while (it != argument.end() && *it == L'\\') {
				++ it;
				++ number_backslashes;
			}
			if (it == argument.end()) {
				// Escape all backslashes, but let the terminating double quotation mark we add below be interpreted as a metacharacter.
				commmand_line_out.append(number_backslashes * 2, L'\\');
				break;
			} else if (*it == L'"') {
				// Escape all backslashes and the following double quotation mark.
				commmand_line_out.append(number_backslashes * 2 + 1, L'\\');
				commmand_line_out.push_back(*it);
			} else {
				// Backslashes aren't special here.
				commmand_line_out.append(number_backslashes, L'\\');
				commmand_line_out.push_back(*it);
			}
		}
		commmand_line_out.push_back(L'"');
	}
}

// EdgeSlicer (owner D12, 2026-12-01): a script runs with its stdout and stderr captured (the last
// k_script_output_cap bytes), its console window hidden, and in a job object, so a cancel ends it and every
// process it started. The output is read while the script runs (PeekNamedPipe in the wait loop), so a chatty
// script never blocks on a full pipe, and a process the script leaves running in the background with the pipe
// open never blocks the slicer either.
static void close_handle(HANDLE &h)
{
	if (h != nullptr && h != INVALID_HANDLE_VALUE)
		::CloseHandle(h);
	h = nullptr;
}

static void drain_pipe(HANDLE pipe, ScriptOutput &output)
{
	char buffer[4096];
	for (;;) {
		DWORD available = 0;
		if (! ::PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) || available == 0)
			return;
		DWORD read = 0;
		if (! ::ReadFile(pipe, buffer, std::min<DWORD>(available, DWORD(sizeof(buffer))), &read, nullptr) || read == 0)
			return;
		output.append(buffer, read);
	}
}

static DWORD execute_process_winapi(const std::wstring &command_line, ScriptOutput &output, const std::function<bool()> &canceled)
{
    // Extract the current environment to be passed to the child process.
	std::wstring envstr;
	{
		wchar_t *env = GetEnvironmentStrings();
		assert(env != nullptr);
		const wchar_t* var = env;
		size_t totallen = 0;
		size_t len;
		while ((len = wcslen(var)) > 0) {
			totallen += len + 1;
			var += len + 1;
		}
		envstr = std::wstring(env, totallen);
		FreeEnvironmentStrings(env);
	}

	// One pipe for stdout and stderr (the child's end inheritable), stdin from NUL.
	SECURITY_ATTRIBUTES inheritable;
	memset(&inheritable, 0, sizeof(inheritable));
	inheritable.nLength        = sizeof(inheritable);
	inheritable.bInheritHandle = TRUE;
	HANDLE pipe_read = nullptr, pipe_write = nullptr, null_in = nullptr, job = nullptr;
	PROCESS_INFORMATION process_info;
	memset(&process_info, 0, sizeof(process_info));
	LPPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;
	auto cleanup = [&]() {
		if (attributes != nullptr) {
			::DeleteProcThreadAttributeList(attributes);
			::HeapFree(::GetProcessHeap(), 0, attributes);
			attributes = nullptr;
		}
		close_handle(process_info.hThread);
		close_handle(process_info.hProcess);
		close_handle(pipe_write);
		close_handle(pipe_read);
		close_handle(null_in);
		close_handle(job);
	};
	auto fail = [&](const std::string &what) {
		const DWORD err = ::GetLastError();
		cleanup();
		throw Slic3r::RuntimeError("Failed starting the script " + boost::nowide::narrow(command_line) + ": " + what + ", Win32 error: " + std::to_string(int(err)));
	};
	if (! ::CreatePipe(&pipe_read, &pipe_write, &inheritable, 64 * 1024))
		fail("CreatePipe");
	::SetHandleInformation(pipe_read, HANDLE_FLAG_INHERIT, 0);
	null_in = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, 0, nullptr);
	if (null_in == INVALID_HANDLE_VALUE) {
		null_in = nullptr;
		fail("open NUL");
	}

	// A job object that kills the script and everything it started when the job is closed on cancel.
	job = ::CreateJobObjectW(nullptr, nullptr);
	if (job == nullptr)
		fail("CreateJobObject");
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
	memset(&limits, 0, sizeof(limits));
	limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (! ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
		fail("SetInformationJobObject");

	// Only the two standard handles are inherited, not every inheritable handle of the slicer.
	SIZE_T attributes_size = 0;
	::InitializeProcThreadAttributeList(nullptr, 1, 0, &attributes_size);
	attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(::HeapAlloc(::GetProcessHeap(), 0, attributes_size));
	if (attributes == nullptr || ! ::InitializeProcThreadAttributeList(attributes, 1, 0, &attributes_size)) {
		if (attributes != nullptr)
			::HeapFree(::GetProcessHeap(), 0, attributes);
		attributes = nullptr;
		fail("InitializeProcThreadAttributeList");
	}
	HANDLE inherit[2] = { pipe_write, null_in };
	if (! ::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr))
		fail("UpdateProcThreadAttribute");

	STARTUPINFOEXW startup_info;
	memset(&startup_info, 0, sizeof(startup_info));
	startup_info.StartupInfo.cb         = sizeof(startup_info);
	startup_info.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
	startup_info.StartupInfo.hStdInput  = null_in;
	startup_info.StartupInfo.hStdOutput = pipe_write;
	startup_info.StartupInfo.hStdError  = pipe_write;
	startup_info.lpAttributeList        = attributes;
	// Suspended until it is in the job, so nothing it starts escapes the job.
	if (! ::CreateProcessW(
            nullptr /* lpApplicationName */, (LPWSTR)command_line.c_str(), nullptr /* lpProcessAttributes */, nullptr /* lpThreadAttributes */, TRUE /* bInheritHandles */,
			CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, (LPVOID)envstr.c_str(), nullptr /* lpCurrentDirectory */,
			&startup_info.StartupInfo, &process_info))
		fail("CreateProcess");
	if (! ::AssignProcessToJobObject(job, process_info.hProcess)) {
		// Should not happen on Windows 8 and later (nested jobs); a cancel then ends the script process only.
		BOOST_LOG_TRIVIAL(warning) << "Post-processing script not in a job object, Win32 error " << ::GetLastError();
		close_handle(job);
	}
	::ResumeThread(process_info.hThread);
	// The child has its copies; close ours, so the pipe ends when the script (and what it started) closes it.
	close_handle(pipe_write);
	close_handle(null_in);

	for (;;) {
		const DWORD wait = ::WaitForSingleObject(process_info.hProcess, 50);
		drain_pipe(pipe_read, output);
		if (wait == WAIT_OBJECT_0)
			break;
		if (canceled && canceled()) {
			// Kill the script and every process it started, then hand the cancel on.
			if (job != nullptr)
				::TerminateJobObject(job, 1);
			else
				::TerminateProcess(process_info.hProcess, 1);
			::WaitForSingleObject(process_info.hProcess, 5000);
			drain_pipe(pipe_read, output);
			BOOST_LOG_TRIVIAL(info) << "Post-processing script canceled: " << boost::nowide::narrow(command_line);
			cleanup();
			throw Slic3r::CanceledException();
		}
	}
	ULONG rc = 0;
	::GetExitCodeProcess(process_info.hProcess, &rc);
	// A finished script may have started a program on purpose (an uploader, a viewer): closing the job must not
	// kill it, so drop KILL_ON_JOB_CLOSE first.
	if (job != nullptr) {
		limits.BasicLimitInformation.LimitFlags = 0;
		::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
	}
	cleanup();
	return rc;
}

// Run the script. If it is a perl script, run it through the bundled perl interpreter.
// If it is a batch file, run it through the cmd.exe.
// Otherwise run it directly.
static int run_script(const std::string &script, const std::string &gcode, ScriptOutput &output, const std::function<bool()> &canceled)
{
    // Unpack the argument list provided by the user.
    int     nArgs;
    LPWSTR *szArglist = CommandLineToArgvW(boost::nowide::widen(script).c_str(), &nArgs);
    if (szArglist == nullptr || nArgs <= 0) {
        // CommandLineToArgvW failed. Maybe the command line escapment is invalid?
		throw Slic3r::RuntimeError(std::string("Post processing script ") + script + " on file " + gcode + " failed. CommandLineToArgvW() refused to parse the command line path.");
    }

    std::wstring command_line;
    std::wstring command = szArglist[0];
	if (! boost::filesystem::exists(boost::filesystem::path(command)))
		throw Slic3r::RuntimeError(std::string("The configured post-processing script does not exist: ") + boost::nowide::narrow(command));
    if (boost::iends_with(command, L".pl")) {
        // This is a perl script. Run it through the perl interpreter.
        // The current process may be slic3r.exe or slic3r-console.exe.
        // Find the path of the process:
        wchar_t wpath_exe[_MAX_PATH + 1];
        ::GetModuleFileNameW(nullptr, wpath_exe, _MAX_PATH);
        boost::filesystem::path path_exe(wpath_exe);
        boost::filesystem::path path_perl = path_exe.parent_path() / "perl" / "perl.exe";
        if (! boost::filesystem::exists(path_perl)) {
			LocalFree(szArglist);
			throw Slic3r::RuntimeError(std::string("Perl interpreter ") + path_perl.string() + " does not exist.");
        }
        // Replace it with the current perl interpreter.
        quote_argv_winapi(boost::nowide::widen(path_perl.string()), command_line);
        command_line += L" ";
    } else if (boost::iends_with(command, ".bat")) {
        // Run a batch file through the command line interpreter.
        command_line = L"cmd.exe /C ";
    }

    for (int i = 0; i < nArgs; ++ i) {
        quote_argv_winapi(szArglist[i], command_line);
        command_line += L" ";
    }
    LocalFree(szArglist);
	quote_argv_winapi(boost::nowide::widen(gcode), command_line);
    return (int)execute_process_winapi(command_line, output, canceled);
}

#else
    // POSIX

#include <cstdlib>   // getenv()
#include <sstream>
#include <boost/process.hpp>
#include <thread>

namespace process = boost::process;

// EdgeSlicer (owner D12, 2026-12-01): the script runs in its own process group with stdout and stderr going to a
// temp file (no pipe a background process could keep open), polled for its end; a cancel kills the whole group.
// The last k_script_output_cap bytes of its output are kept.
static int run_script(const std::string &script, const std::string &gcode, ScriptOutput &output, const std::function<bool()> &canceled)
{
    // Try to obtain user's default shell
    const char *shell = ::getenv("SHELL");
    if (shell == nullptr) { shell = "/bin/sh"; }

    // Quote and escape the gcode path argument
    std::string command { script };
    command.append(" '");
    for (char c : gcode) {
        if (c == '\'') { command.append("'\\''"); }
        else { command.push_back(c); }
    }
    command.push_back('\'');

    BOOST_LOG_TRIVIAL(debug) << boost::format("Executing script, shell: %1%, command: %2%") % shell % command;

    const boost::filesystem::path log_path = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("edgeslicer_pp_%%%%-%%%%-%%%%.log");
    auto read_log = [&log_path, &output]() {
        boost::system::error_code ec;
        const uintmax_t size = boost::filesystem::file_size(log_path, ec);
        if (ec)
            return;
        boost::nowide::ifstream in(log_path.string().c_str(), std::ios::binary);
        if (size > k_script_output_cap) {
            in.seekg(std::streamoff(size - k_script_output_cap));
            output.truncated = true;
        }
        std::string tail((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        output.append(tail.data(), tail.size());
    };
    auto remove_log = [&log_path]() {
        boost::system::error_code ec;
        boost::filesystem::remove(log_path, ec);
    };

    process::group  group;
    process::child  child(shell, "-c", command, process::std_in < process::null,
                          (process::std_out & process::std_err) > log_path, group);
    while (child.running()) {
        if (canceled && canceled()) {
            // Kill the script and every process it started, then hand the cancel on.
            std::error_code ec;
            group.terminate(ec);
            child.wait(ec);
            read_log();
            remove_log();
            BOOST_LOG_TRIVIAL(info) << "Post-processing script canceled: " << command;
            throw Slic3r::CanceledException();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    child.wait();
    // A finished script may have started a program on purpose; the group is detached, not killed.
    group.detach();
    read_log();
    remove_log();
    return child.exit_code();
}

#endif

// A script's output for the error dialog and the log: valid UTF-8 (bytes that are not, such as a Windows console
// program's OEM code page, become '?'), surrounding blank lines trimmed, and at most max_chars from the end (the
// error is usually last).
static std::string script_output_text(const ScriptOutput &output, size_t max_chars)
{
    std::string text;
    text.reserve(output.data.size());
    const std::string &in = output.data;
    for (size_t i = 0; i < in.size();) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        const size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        bool ok = len > 0 && i + len <= in.size();
        for (size_t k = 1; ok && k < len; ++k)
            ok = (static_cast<unsigned char>(in[i + k]) & 0xC0) == 0x80;
        if (ok) {
            text.append(in, i, len);
            i += len;
        } else {
            text.push_back('?');
            ++i;
        }
    }
    boost::replace_all(text, "\r\n", "\n");
    boost::trim(text);
    bool cut = output.truncated;
    if (text.size() > max_chars) {
        size_t start = text.size() - max_chars;
        // Not in the middle of a UTF-8 sequence, and at a line start when one is near.
        while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80)
            ++start;
        const size_t nl = text.find('\n', start);
        if (nl != std::string::npos && nl - start < 200)
            start = nl + 1;
        text = text.substr(start);
        cut = true;
    }
    return cut ? "...\n" + text : text;
}

namespace Slic3r {

//! macro used to mark string used at localization,
//! return same string
#define L(s) (s)
#define _(s) Slic3r::I18N::translate(s)

// BBS
void gcode_add_line_number(const std::string& path, const DynamicPrintConfig& config)
{
    const ConfigOptionBool* opt = config.opt<ConfigOptionBool>("gcode_add_line_number");
    if (!opt->getBool())
        return;

    auto gcode_file = boost::filesystem::path(path);
    if (!boost::filesystem::exists(gcode_file))
        return;

    std::fstream fs;
    std::string new_gcode;
    fs.open(gcode_file.c_str(), std::fstream::in | std::fstream::out);

    size_t line_number = 1;
    std::string gcode_line;
    while (std::getline(fs, gcode_line)) {
        char num_str[128];
        memset(num_str, 0, sizeof(num_str));
        snprintf(num_str, sizeof(num_str), "%zd", line_number);
        new_gcode += std::string("N") + num_str + " " + gcode_line + "\n";
        line_number++;
    }

    fs.clear();
    fs.seekp(0, std::ios_base::beg);
    fs.write(new_gcode.c_str(), new_gcode.length());
    fs.close();
}

// Run post processing script / scripts if defined.
// Returns true if a post-processing script was executed.
// Returns false if no post-processing script was defined.
// Throws an exception on error.
// host is one of "File", "PrusaLink", "Repetier", "SL1Host", "OctoPrint", "FlashAir", "Duet", "AstroBox" ...
// For a "File" target, a temp file will be created for src_path by adding a ".pp" suffix and src_path will be updated.
// In that case the caller is responsible to delete the temp file created.
// output_name is the final name of the G-code on SD card or when uploaded to PrusaLink or OctoPrint.
// If uploading to PrusaLink or OctoPrint, then the file will be renamed to output_name first on the target host.
// The post-processing script may change the output_name.
static bool run_post_process_scripts_impl(std::string &src_path, bool make_copy, const std::string &host, std::string &output_name, const DynamicPrintConfig &config, const std::function<bool()> &canceled)
{
    const auto *post_process = config.opt<ConfigOptionStrings>("post_process");
    const auto *slicing_pipeline_plugin = config.opt<ConfigOptionStrings>("slicing_pipeline_plugin");
    const bool  have_scripts = post_process != nullptr && !post_process->values.empty();
    const Slic3r::GCodePostProcessPluginFn plugin_fn = gcode_post_process_plugin_fn();
    const bool  have_plugins = plugin_fn && slicing_pipeline_plugin != nullptr &&
                              !slicing_pipeline_plugin->values.empty();
    if (!have_scripts && !have_plugins)
        return false;
    // Agent test mode starts no other program; a profile with scripts fails loudly.
    if (have_scripts && Slic3r::AgentTestMode::refuse("running post-processing scripts"))
        throw Slic3r::RuntimeError(Slic3r::AgentTestMode::refusal("running post-processing scripts"));
    // A slicing pipeline plugin is code as well: refused the same way.
    if (have_plugins && Slic3r::AgentTestMode::refuse("running a slicing pipeline plugin"))
        throw Slic3r::RuntimeError(Slic3r::AgentTestMode::refusal("running a slicing pipeline plugin"));

    std::string path;
    if (make_copy) {
        // Don't run the post-processing script on the input file, it will be memory mapped by the G-code viewer.
        // Make a copy.
        path = src_path + ".pp";
        // First delete an old file if it exists.
        try {
            if (boost::filesystem::exists(path))
                boost::filesystem::remove(path);
        } catch (const std::exception &err) {
            BOOST_LOG_TRIVIAL(error) << Slic3r::format("Failed deleting an old temporary file %1% before running a post-processing script: %2%", path, err.what());
        }
        // Second make a copy.
        std::string error_message;
        if (copy_file(src_path, path, error_message, false) != SUCCESS)
            throw Slic3r::RuntimeError(Slic3r::format(_(L("Failed making a temporary copy of G-code file %1% before running a post-processing script: %2%")), src_path, error_message));
    } else {
        // Don't make a copy of the G-code before running the post-processing script.
        path = src_path;
    }

    auto delete_copy = [&path, &src_path, make_copy]() {
        if (make_copy)
            try {
                if (boost::filesystem::exists(path))
                    boost::filesystem::remove(path);
            } catch (const std::exception &err) {
                BOOST_LOG_TRIVIAL(error) << Slic3r::format("Failed deleting a temporary copy %1% of a G-code file %2% : %3%", path, src_path, err.what());
            }
    };

    auto gcode_file = boost::filesystem::path(path);
    if (! boost::filesystem::exists(gcode_file))
        throw Slic3r::RuntimeError(_(L("Post-processor can't find exported gcode file")));

    // Store print configuration into environment variables.
    config.setenv_();
    // Let the post-processing script know the target host ("File", "PrusaLink", "Repetier", "SL1Host", "OctoPrint", "FlashAir", "Duet", "AstroBox" ...)
    boost::nowide::setenv("SLIC3R_PP_HOST", host.c_str(), 1);
    // Let the post-processing script know the final file name. For "File" host, it is a full path of the target file name and its location, for example pointing to an SD card.
    // For "PrusaLink" or "OctoPrint", it is a file name optionally with a directory on the target host.
    boost::nowide::setenv("SLIC3R_PP_OUTPUT_NAME", output_name.c_str(), 1);

    // Path to an optional file that the post-processing script may create and populate it with a single line containing the output_name replacement.
    std::string path_output_name = path + ".output_name";
    auto remove_output_name_file = [&path_output_name, &src_path]() {
        try {
            if (boost::filesystem::exists(path_output_name))
                boost::filesystem::remove(path_output_name);
        } catch (const std::exception &err) {
            BOOST_LOG_TRIVIAL(error) << Slic3r::format("Failed deleting a file %1% carrying the final name / path of a G-code file %2%: %3%", path_output_name, src_path, err.what());
        }
    };
    // Remove possible stalled path_output_name of the previous run.
    remove_output_name_file();

    try {
        if (have_scripts) {
            for (const std::string &scripts : post_process->values) {
        		std::vector<std::string> lines;
        		boost::split(lines, scripts, boost::is_any_of("\r\n"));
                for (std::string script : lines) {
                    // Ignore empty post processing script lines.
                    boost::trim(script);
                    if (script.empty())
                        continue;
                    if (canceled && canceled())
                        throw CanceledException();
                    BOOST_LOG_TRIVIAL(info) << "Executing script " << script << " on file " << path;
                    // A cancel ends the script and its children and throws CanceledException (the copy and the
                    // rename file are removed below; the caller of an in-place run invalidates the export).
                    ScriptOutput output;
                    const int    result = run_script(script, gcode_file.string(), output, canceled);
                    if (! output.data.empty())
                        BOOST_LOG_TRIVIAL(info) << "Post-processing script " << script << " exited with " << result << ", output:\n"
                                                << script_output_text(output, 8192);
                    const std::string std_err = result != 0 ? script_output_text(output, 4000) : std::string();
                    if (result != 0) {
                        const std::string msg = std_err.empty() ? (boost::format(_(L("Post-processing script %1% on file %2% failed.\nError code: %3%"))) % script % path % result).str()
                            : (boost::format(_(L("Post-processing script %1% on file %2% failed.\nError code: %3%\nOutput:\n%4%"))) % script % path % result % std_err).str();
                        BOOST_LOG_TRIVIAL(error) << msg;
                        delete_copy();
                        throw Slic3r::RuntimeError(msg);
                    }
                    if (! boost::filesystem::exists(gcode_file)) {
                        const std::string msg = (boost::format(_(L(
                            "Post-processing script %1% failed.\n\n"
                            "The post-processing script is expected to change the G-code file %2% in place, but the G-code file was deleted and likely saved under a new name.\n"
                            "Please adjust the post-processing script to change the G-code in place and consult the manual on how to optionally rename the post-processed G-code file.\n")))
                            % script % path).str();
                        BOOST_LOG_TRIVIAL(error) << msg;
                        throw Slic3r::RuntimeError(msg);
                    }
                }
            }
        }
        if (have_plugins) {
            if (canceled && canceled())
                throw CanceledException();
            plugin_fn(path, host, output_name, config, canceled);
        }
        if (boost::filesystem::exists(path_output_name)) {
            try {
                // Read a single line from path_output_name, which should contain the new output name of the post-processed G-code.
                boost::nowide::fstream f;
                f.open(path_output_name, std::ios::in);
                std::string new_output_name;
                std::getline(f, new_output_name);
                f.close();

                if (host == "File") {
                    namespace fs = boost::filesystem;
                    fs::path op(new_output_name);
                    if (op.is_relative() && op.has_filename() && op.parent_path().empty()) {
                        // Is this just a filename? Make it an absolute path.
                        auto outpath = fs::path(output_name).parent_path();
                        outpath /= op.string();
                        new_output_name = outpath.string();
                    }
                    else {
                        if (! op.is_absolute() || ! op.has_filename())
                            throw Slic3r::RuntimeError(_(L("Unable to parse desired new path from output name file")));
                    }
                    if (! fs::exists(fs::path(new_output_name).parent_path()))
                        throw Slic3r::RuntimeError(Slic3r::format(_(L("Output directory does not exist: %1%")),
                                                                  fs::path(new_output_name).parent_path().string()));
                }

                BOOST_LOG_TRIVIAL(trace) << "Post-processing script changed the file name from " << output_name << " to " << new_output_name;
                output_name = new_output_name;
            } catch (const std::exception &err) {
                throw Slic3r::RuntimeError(Slic3r::format("run_post_process_scripts: Failed reading a file %1% "
                                                          "carrying the final name / path of a G-code file: %2%",
                                                          path_output_name, err.what()));
            }
            remove_output_name_file();
        }
    } catch (...) {
        remove_output_name_file();
        delete_copy();
        throw;
    }

    src_path = std::move(path);
    return true;
}

// One run at a time in the whole process: the print config and SLIC3R_PP_* go into the process environment, which
// every run shares. With post-processing after slicing on every printer, plates and projects (project strip, a hidden
// project slicing on) can reach this from several background threads at once. A run that waits still honours a cancel.
static std::timed_mutex s_post_process_run_mutex;

// Orca #17095: post-processing works on G-code that is already generated, so whatever fails in it (a script or
// plugin, starting the shell, the file work around them) fails the export or upload, not the slice. It is
// reported as an ExportError, which does not invalidate the plater, so the user can retry (see
// SlicingProcessCompletedEvent::invalidate_plater()). A cancel, a fatal error and running out of memory keep
// their own handling.
bool run_post_process_scripts(std::string &src_path, bool make_copy, const std::string &host, std::string &output_name, const DynamicPrintConfig &config, std::function<bool()> canceled)
{
    // Nothing to run (blank lines only count as nothing): no copy, no lock.
    if (!has_post_processing(config))
        return false;
    std::unique_lock<std::timed_mutex> run_lock(s_post_process_run_mutex, std::defer_lock);
    while (!run_lock.try_lock_for(std::chrono::milliseconds(100)))
        if (canceled && canceled())
            throw CanceledException();
    try {
        return run_post_process_scripts_impl(src_path, make_copy, host, output_name, config, canceled);
    } catch (const CanceledException &) {
        throw;
    } catch (const HardCrash &) {
        throw;
    } catch (const std::bad_alloc &) {
        throw;
    } catch (const std::exception &ex) {
        throw ExportError(ex.what());
    }
}

bool has_post_processing(const DynamicPrintConfig &config)
{
    if (const auto *post_process = config.opt<ConfigOptionStrings>("post_process"))
        for (const std::string &value : post_process->values)
            if (value.find_first_not_of(" \t\r\n") != std::string::npos)
                return true;
    const auto *slicing_pipeline_plugin = config.opt<ConfigOptionStrings>("slicing_pipeline_plugin");
    return slicing_pipeline_plugin != nullptr && !slicing_pipeline_plugin->values.empty() &&
           static_cast<bool>(gcode_post_process_plugin_fn());
}

bool run_post_process_after_slicing(const std::string &gcode_path, const std::string &seen_output_name, const DynamicPrintConfig &config,
                                    std::function<bool()> canceled, std::string &requested_output_name)
{
    std::string path        = gcode_path;
    std::string output_name = seen_output_name.empty() ? gcode_path : seen_output_name;
    requested_output_name   = output_name;
    if (!run_post_process_scripts(path, false, "File", output_name, config, std::move(canceled)))
        return false;
    requested_output_name = output_name;
    return true;
}

std::string apply_slice_time_rename(const std::string &target, const std::string &seen, const std::string &requested, bool target_is_file)
{
    namespace fs = boost::filesystem;
    if (requested.empty() || requested == seen)
        return target;
    const fs::path req(requested);
    if (!req.has_filename())
        return target;
    if (target_is_file && req.is_absolute() && !seen.empty() && req.parent_path() != fs::path(seen).parent_path())
        // The script moved the file to a folder of its own (an absolute path whose folder existed at slice time).
        return requested;
    // A new file name in the folder the script saw: keep the folder of the export or upload.
    if (!target_is_file) {
        // A name on the print host: keep its own '/' separators.
        const size_t slash = target.find_last_of('/');
        return (slash == std::string::npos ? std::string() : target.substr(0, slash + 1)) + req.filename().string();
    }
    const fs::path folder = fs::path(target).parent_path();
    return folder.empty() ? req.filename().string() : (folder / req.filename()).string();
}

bool should_post_process_packed_gcode(bool with_gcode, bool skip_static, PrinterTechnology tech, bool is_bbl_printer)
{
    return with_gcode && !skip_static && tech == ptFFF && !is_bbl_printer;
}

void post_process_packed_gcodes(std::vector<PackedGcodePlate> &plates, const std::string &output_name, std::vector<std::string> &tmp_files)
{
    for (PackedGcodePlate &plate : plates) {
        if (plate.gcode_file == nullptr || plate.gcode_file->empty() || plate.config == nullptr || plate.post_processed)
            continue;
        std::string src_path = *plate.gcode_file;
        std::string name     = output_name;
        if (run_post_process_scripts(src_path, true, "File", name, *plate.config)) {
            tmp_files.push_back(src_path);
            *plate.gcode_file = src_path;
        }
    }
}

} // namespace Slic3r
