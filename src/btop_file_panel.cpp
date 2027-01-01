// SPDX-License-Identifier: Apache-2.0
#include "btop_file_panel.hpp"

#include <cerrno>
#include <chrono>
#include <cwchar>
#include <fcntl.h>
#include <future>
#include <poll.h>
#include <string_view>
#include <thread>
#include <unistd.h>
#ifdef __linux__
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <spawn.h>
#include <signal.h>
#include <filesystem>
namespace Global { extern std::filesystem::path self_path; }
#endif

#include "btop_config.hpp"
#include "btop_draw.hpp"
#include "btop_theme.hpp"
#include "btop_tools.hpp"

namespace FilePanel {
	using namespace std::chrono_literals;
	using std::string;

	namespace {
		int left = 1, top = 0, rows = 0, width = 0;
		string path, title;
		bool dropbox = false;
#ifdef __linux__
		// Poll a single fixed helper without blocking the render thread. Keep
		// filenames in memory and never interpret config values as commands.
		pid_t scanner = -1;
		int report_fd = -1;
		std::chrono::steady_clock::time_point started;
		string report;

		const string& dropbox_status() {
			const auto now = std::chrono::steady_clock::now();
			if (scanner > 0) {
				int status = 0;
				const auto done = waitpid(scanner, &status, WNOHANG);
				if (done == 0 or (done < 0 and errno == EINTR)) {
					if (now - started < 15s) return report;
					stop_dropbox();
					started = now;
					return report = "Dropbox activity timed out. Retrying…";
				}
				scanner = -1;
				report.resize(65536);
				const auto n = pread(report_fd, report.data(), report.size(), 0);
				close(report_fd);
				report_fd = -1;
				report.resize(n > 0 ? n : 0);
				if (report.empty()) report = "Dropbox activity unavailable.";
			}
			if (now - started < 3s and not report.empty()) return report;
			started = now;
			const auto helper = Global::self_path / "dropbox-activity";
			report_fd = memfd_create("btop-dropbox", MFD_CLOEXEC);
			posix_spawn_file_actions_t actions;
			if (report_fd < 0 or posix_spawn_file_actions_init(&actions) != 0) {
				stop_dropbox();
				started = now;
				return report = "Cannot prepare Dropbox monitor.";
			}
			char program[] = "dropbox-activity", once[] = "--once";
			char* args[] = {program, once, nullptr};
			pid_t child;
			const bool ok = helper.is_absolute()
				and posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0
				and posix_spawn_file_actions_adddup2(&actions, report_fd, STDOUT_FILENO) == 0
				and posix_spawn_file_actions_adddup2(&actions, report_fd, STDERR_FILENO) == 0
				and posix_spawn(&child, helper.c_str(), &actions, nullptr, args, environ) == 0;
			posix_spawn_file_actions_destroy(&actions);
			if (not ok) {
				close(report_fd);
				report_fd = -1;
				return report = "Cannot start dropbox-activity beside btop.";
			}
			scanner = child;
			if (report.empty()) report = "Checking Dropbox…";
			return report;
		}
#endif

		// Do not inspect size or seek. Many virtual files report zero bytes.
		string read_text(const string& source) {
			const int fd = open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
			if (fd < 0) return "[Cannot open file]";
			struct Descriptor {
				int value;
				~Descriptor() { close(value); }
			} guard{fd};
			// Give a waiting writer a chance to supply its first bytes before
			// closing the descriptor. Ordinary files are immediately ready.
			pollfd ready{fd, POLLIN, 0};
			poll(&ready, 1, 25);
			string text(65536, '\0');
			size_t used = 0;
			while (used < text.size()) {
				const auto n = read(fd, text.data() + used, text.size() - used);
				if (n == 0) break;
				if (n < 0) {
					if (errno == EINTR) continue;
					if (errno == EAGAIN or errno == EWOULDBLOCK) break;
					return "[Cannot read file]";
				}
				used += n;
			}
			text.resize(used);
			return text;
		}

		// One outstanding read, even across resizes and path changes. O_NONBLOCK
		// alone cannot guarantee prompt returns from a slow filesystem.
		const string& snapshot(bool refresh) {
			static std::future<string> pending;
			static string source, text;
			if (source != path) text.clear();
			if (pending.valid() and pending.wait_for(0ms) == std::future_status::ready) {
				auto result = pending.get();
				if (source == path) text = std::move(result);
			}
			if (not pending.valid() and (refresh or source != path)) {
				source = path;
				std::packaged_task<string(string)> task(read_text);
				pending = task.get_future();
				std::thread(std::move(task), source).detach();
				if (pending.wait_for(3ms) == std::future_status::ready) text = pending.get();
			}
			return text;
		}

		// Only render printable characters that fit in this row. In particular,
		// never pass escape sequences or malformed UTF-8 through to the terminal.
		string line(std::string_view input, int columns, size_t* consumed = nullptr) {
			const auto original_size = input.size();
			string out;
			std::mbstate_t state{};
			while (not input.empty() and columns > 0) {
				wchar_t ch{};
				auto n = std::mbrtowc(&ch, input.data(), input.size(), &state);
				if (n == std::size_t(-2)) break;
				if (n == std::size_t(-1) or n == 0) {
					state = {};
					n = 1;
					ch = 0;
				}
				const int width = wcwidth(ch);
				if (width > columns) break;
				if (width < 0 or ch == 0) {
					out += ' ';
					--columns;
				}
				else {
					out.append(input.substr(0, n));
					columns -= width;
				}
				input.remove_prefix(n);
			}
			if (consumed) *consumed = original_size - input.size();
			return out;
		}

		// Work backwards over sanitized UTF-8, counting terminal cells.
		std::string_view tail(std::string_view text, int columns) {
			size_t start = text.size();
			while (start > 0) {
				size_t pos = start - 1;
				while (pos > 0 and (text[pos] & 0xc0) == 0x80) --pos;
				std::mbstate_t state{};
				wchar_t ch{};
				if (std::mbrtowc(&ch, text.data() + pos, start - pos, &state) != start - pos) break;
				columns -= wcwidth(ch);
				if (columns < 0) break;
				start = pos;
			}
			return text.substr(start);
		}

		string compact_path(std::string_view input, int columns) {
			const string clean = line(input, input.size() * 2);
			const std::string_view full(clean);
			if (tail(full, columns) == full) return clean;
			// Retain as many complete trailing path components as fit.
			const auto suffix = tail(full, columns - 1);
			const auto slash = suffix.find('/');
			if (slash != string::npos and slash + 1 < suffix.size())
				return "…" + string(suffix.substr(slash));
			const auto name = full.substr(full.find_last_of('/') + 1);
			if (not name.empty() and tail(name, columns) == name) return string(name);
			const auto base = name.empty() ? full : name;
			return line(base, columns / 2) + "…" + string(tail(base, columns - 1 - columns / 2));
		}
	}

	void stop_dropbox() {
#ifdef __linux__
		if (scanner > 0) {
			kill(scanner, SIGKILL);
			while (waitpid(scanner, nullptr, 0) < 0 and errno == EINTR) {}
			scanner = -1;
		}
		if (report_fd >= 0) close(report_fd);
		report_fd = -1;
		report.clear();
#endif
	}

	std::pair<int, int> layout(int columns, int height, const string& boxes) {
		path = Config::getS("file_panel_path");
		dropbox = Config::getB("show_dropbox");
		if (not dropbox) stop_dropbox();
		title = dropbox ? "Dropbox" : Config::getS("file_panel_title");
		rows = 0;
		if ((not dropbox and path.empty()) or boxes.empty()) return {columns, height};
		const auto minimum = Term::get_min_size(boxes);
		const int requested = Config::getI("file_panel_width");
		if (requested > 0) {
			// A narrower layout may switch from three columns to stacked boxes.
			for (width = requested; width >= 20; --width) {
				const int remaining = columns - width;
				const auto compact = Term::compact_layout(boxes, remaining, height);
				if (compact ? height < compact.min_height or remaining < compact.min_width
				            : remaining < minimum[0] or height < minimum[1]) continue;
				left = remaining + 1;
				top = 1;
				rows = height - 2;
				return {remaining, height};
			}
			return {columns, height};
		}
		left = 1;
		width = columns;
		rows = Config::getI("file_panel_rows");
		int min_height = minimum[1];
		// A wide terminal may fit the file panel by rearranging the other boxes.
		if (const auto compact = Term::compact_layout(boxes, columns, height - rows - 2))
			min_height = compact.min_height;
		if (min_height == 0 or height - min_height < rows + 2) {
			rows = 0;
			return {columns, height};
		}
		top = height - rows - 1;
		return {columns, top - 1};
	}

	string draw(bool refresh) {
		if (rows == 0) { stop_dropbox(); return {}; }
		string out = Draw::createBox(left, top, width, rows + 2, Theme::c("mem_box"), true, line(title, width - 6));
		bool privileged = getuid() != geteuid() or getgid() != getegid();
#ifdef __linux__
		privileged |= getauxval(AT_SECURE) != 0;
#endif
		std::string_view text;
		if (privileged) text = "[File panel unavailable with elevated privileges]";
		else if (dropbox) {
#ifdef __linux__
			text = dropbox_status();
#else
			text = "Dropbox monitoring requires Linux.";
#endif
		}
		else text = snapshot(refresh);
		out += Theme::c("main_fg");
		// dropbox-activity separates its status and path list with a blank line.
		const auto gap = dropbox ? text.find("\n\n") : string::npos;
		auto paths = gap == string::npos ? std::string_view{} : text.substr(gap + 2);
		text = text.substr(0, gap);
		int i = 0;
		for (; i < rows and not text.empty(); ++i) {
			const auto end = text.find('\n');
			size_t consumed = 0;
			out += Mv::to(top + i + 1, left + 2) + line(text.substr(0, end), width - 4, &consumed);
			if (left > 1 and consumed < std::min(end, text.size())) {
				text.remove_prefix(consumed);
				continue;
			}
			text.remove_prefix(end == string::npos ? text.size() : end + 1);
		}
		for (; i < rows and not paths.empty(); ++i) {
			const auto end = paths.find('\n');
			out += Mv::to(top + i + 1, left + 2) + compact_path(paths.substr(0, end), width - 4);
			if (end == string::npos) break;
			paths.remove_prefix(end + 1);
		}
		return out + Fx::reset;
	}
}
