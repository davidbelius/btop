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
#endif

#include "btop_config.hpp"
#include "btop_draw.hpp"
#include "btop_theme.hpp"
#include "btop_tools.hpp"

namespace FilePanel {
	using namespace std::chrono_literals;
	using std::string;

	namespace {
		int top = 0, rows = 0;
		string path, title;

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
		string line(std::string_view input, int columns) {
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
			return out;
		}
	}

	int layout(int height, int minimum) {
		path = Config::getS("file_panel_path");
		title = Config::getS("file_panel_title");
		rows = Config::getI("file_panel_rows");
		// A wide terminal may fit the file panel by rearranging the other boxes.
		if (not path.empty()) {
			const auto layout = Term::compact_layout(Config::getS("shown_boxes"), Term::width, height - rows - 2);
			if (layout) minimum = layout.min_height;
		}
		if (path.empty() or minimum == 0 or height - minimum < rows + 2) {
			rows = 0;
			return height;
		}
		top = height - rows - 1;
		return top - 1;
	}

	string draw(bool refresh) {
		if (rows == 0) return {};
		const int width = Term::width;
		string out = Draw::createBox(1, top, width, rows + 2, Theme::c("mem_box"), true, line(title, width - 6));
		bool privileged = getuid() != geteuid() or getgid() != getegid();
#ifdef __linux__
		privileged |= getauxval(AT_SECURE) != 0;
#endif
		std::string_view text;
		if (privileged) text = "[File panel unavailable with elevated privileges]";
		else text = snapshot(refresh);
		out += Theme::c("main_fg");
		for (int i = 0; i < rows and not text.empty(); ++i) {
			const auto end = text.find('\n');
			out += Mv::to(top + i + 1, 3) + line(text.substr(0, end), width - 4);
			if (end == string::npos) break;
			text.remove_prefix(end + 1);
		}
		return out + Fx::reset;
	}
}
