// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>
#include <utility>

namespace FilePanel {
	// Return the width and height left for the standard boxes.
	std::pair<int, int> layout(int columns, int height, const std::string& boxes);
	std::string draw(bool refresh);
	void stop_dropbox();
}
