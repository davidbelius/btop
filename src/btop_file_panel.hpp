// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>

namespace FilePanel {
	// Reserve space below the normal boxes, returning their available height.
	int layout(int height, int minimum);
	std::string draw(bool refresh);
}
