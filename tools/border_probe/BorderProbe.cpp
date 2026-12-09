// SPDX-License-Identifier: GPL-3.0-only
#include "BlackBorders.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

int wmain(int argc, wchar_t** argv) {
	if (argc != 2) {
		std::cerr << "Usage: BorderProbe <BGRA fixture>\n";
		return 2;
	}
	std::ifstream input(std::filesystem::path(argv[1]), std::ios::binary);
	std::array<uint32_t, 2> size{};
	input.read(reinterpret_cast<char*>(size.data()), sizeof(size));
	const auto [width, height] = size;
	if (!input || !width || !height || width > 16384 || height > 16384) {
		std::cerr << "Missing or invalid fixture dimensions\n";
		return 2;
	}
	std::vector<uint32_t> pixels(size_t(width) * height);
	input.read(reinterpret_cast<char*>(pixels.data()), pixels.size() * sizeof(uint32_t));
	if (!input || input.peek() != std::ifstream::traits_type::eof()) {
		std::cerr << "Unexpected fixture payload length\n";
		return 2;
	}
	const auto result = Vn::SuggestBlackBorderCrop(pixels, width, height);
	if (!result) {
		std::cout << "null\n";
		return 0;
	}
	const auto& r = *result;
	std::cout << '[' << std::lround(r[0] * width) << ',' << std::lround(r[1] * height)
			  << ',' << std::lround(r[2] * width) << ',' << std::lround(r[3] * height) << "]\n";
}
