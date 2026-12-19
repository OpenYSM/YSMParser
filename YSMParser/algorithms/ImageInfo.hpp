#pragma once
#include <webp/decode.h>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace YSMV3 {
struct ImageInfo {
	uint32_t format, width, height;
};

inline ImageInfo encodedImageInfo(const std::vector<uint8_t>& data) {
	const auto size = data.size();
	auto be16 = [&](size_t i) -> uint32_t { return (uint32_t(data[i]) << 8) | data[i + 1]; };
	auto be32 = [&](size_t i) { return (be16(i) << 16) | be16(i + 2); };
	auto tag = [&](size_t i, const char* value) { return std::memcmp(data.data() + i, value, 4) == 0; };
	if (size >= 33 && tag(0, "\x89PNG") && tag(4, "\r\n\x1a\n") && be32(8) == 13 && tag(12, "IHDR")) {
		for (size_t pos = 33; pos + 12 <= size; ) {
			const auto length = be32(pos);
			if (length > size - pos - 12 || tag(pos + 4, "acTL")) break;
			if (tag(pos + 4, "IDAT")) return { 2, be32(16), be32(20) };
			pos += length + 12;
		}
	} else if (size >= 4 && be16(0) == 0xffd8) {
		for (size_t pos = 2; pos + 4 <= size && data[pos] == 0xff; ) {
			const auto marker = data[pos + 1];
			if (marker == 0xff) { ++pos; continue; }
			const auto length = be16(pos + 2);
			if (length < 2 || length > size - pos - 2) break;
			if (length >= 8 && marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc)
				return { 3, be16(pos + 7), be16(pos + 5) };
			pos += 2 + length;
		}
	} else if (size >= 12 && tag(0, "RIFF") && tag(8, "WEBP")) {
		WebPBitstreamFeatures features{};
		if (WebPGetFeatures(data.data(), size, &features) == VP8_STATUS_OK && !features.has_animation)
			return { 4, static_cast<uint32_t>(features.width), static_cast<uint32_t>(features.height) };
	} else if (size >= 16 && tag(4, "ftyp") && be32(0) >= 16 && be32(0) <= size) {
		bool avif = tag(8, "avif");
		for (size_t pos = 16; pos + 4 <= be32(0); pos += 4) avif |= tag(pos, "avif");
		for (size_t pos = be32(0); avif && pos + 20 <= size; ++pos) {
			if (be32(pos) == 20 && tag(pos + 4, "ispe")) return { 5, be32(pos + 12), be32(pos + 16) };
		}
	}
	throw std::runtime_error("Invalid or unsupported static image");
}

inline void validateImageSize(uint32_t width, uint32_t height) {
	if (!width || !height || width > 4096 || height > 4096)
		throw std::runtime_error("Invalid image size " + std::to_string(width) + "x" + std::to_string(height));
}
}
