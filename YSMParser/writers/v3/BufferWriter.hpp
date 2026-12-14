#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace YSMV3 {

class BufferWriter {
public:
	void byte(uint8_t value) { m_data.push_back(value); }

	void varint(uint64_t value) {
		while (value >= 0x80) {
			m_data.push_back(static_cast<uint8_t>(value | 0x80));
			value >>= 7;
		}
		m_data.push_back(static_cast<uint8_t>(value));
	}

	void u32(uint32_t value) {
		for (int i = 0; i < 4; ++i) {
			m_data.push_back(static_cast<uint8_t>(value >> (i * 8)));
		}
	}

	void f32(float value) {
		uint32_t bits = 0;
		std::memcpy(&bits, &value, sizeof(bits));
		u32(bits);
	}

	void vec3(const std::array<float, 3>& value) {
		f32(value[0]);
		f32(value[1]);
		f32(value[2]);
	}

	void str(std::string_view text) {
		varint(text.size());
		m_data.insert(m_data.end(), text.begin(), text.end());
	}

	void bytes(const std::vector<uint8_t>& data) {
		varint(data.size());
		m_data.insert(m_data.end(), data.begin(), data.end());
	}

	void flag(bool value) { varint(value ? 1 : 0); }

	std::vector<uint8_t>& data() { return m_data; }

private:
	std::vector<uint8_t> m_data;
};

}
