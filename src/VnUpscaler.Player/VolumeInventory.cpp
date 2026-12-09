// SPDX-License-Identifier: GPL-3.0-only
#include "../VnUpscaler/PlayerVolumes.h"
#include <cstdio>

int main() {
	try {
		const auto result = Vn::PlayerVolumes::Describe(true);
		if (result.status) return int(result.status);
		return std::fwrite(result.text.data(), 1, result.text.size(), stdout) == result.text.size()
			&& std::fflush(stdout) == 0 ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
	} catch (const std::exception&) {
		return ERROR_UNRECOGNIZED_VOLUME;
	}
}
