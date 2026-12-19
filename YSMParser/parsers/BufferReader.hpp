#pragma once
#include "YSMParser.hpp"
#include <cstdint>
#include <cstring>
#include <vector>
#include <string>
#include <cstdio>
#include <cmath>
#include <stdexcept>
#include "exceptions/ParserException.hpp"

struct Vector3D {
	float x, y, z;
	Vector3D operator-(const Vector3D& o) const { return { x - o.x, y - o.y, z - o.z }; }
	Vector3D operator+(const Vector3D& o) const { return { x + o.x, y + o.y, z + o.z }; }
	Vector3D operator*(float s) const { return { x * s, y * s, z * s }; }
	Vector3D operator/(float s) const { return { x / s, y / s, z / s }; }
	Vector3D operator*(const Vector3D& o) const { return { x * o.x, y * o.y, z * o.z }; }

	bool operator==(const Vector3D& o) const { return std::abs(x - o.x) < 1e-4 && std::abs(y - o.y) < 1e-4 && std::abs(z - o.z) < 1e-4; }
	bool operator<(const Vector3D& o) const {
		if (std::abs(x - o.x) >= 1e-4) return x < o.x;
		if (std::abs(y - o.y) >= 1e-4) return y < o.y;
		if (std::abs(z - o.z) >= 1e-4) return z < o.z;
		return false;
	}
};

struct BufferReader {
	const uint8_t* data;
	size_t size;
	size_t offset = 0;
	uint8_t seeByte() {
		if (offset >= size)
		{
			throw ParserIndexOutOfBoundException();
		}
		return data[offset];
	}
	uint8_t readByte() {
		if (offset >= size)
		{
			throw ParserIndexOutOfBoundException();
		}
		return data[offset++];
	}
	uint16_t readWordLE() {
		if (remaining() < 2)
		{
			throw ParserIndexOutOfBoundException();
		}
		uint16_t result = 0;
		result |= static_cast<uint16_t>(data[offset]);
		result |= static_cast<uint16_t>(data[offset + 1]) << 8;
		offset += 2;
		return result;
	}

	size_t remaining() const {
		if (offset > size) throw ParserIndexOutOfBoundException();
		return size - offset;
	}

	uint64_t readVarint() {
		uint64_t value = 0;
		for (unsigned i = 0; i < 10; ++i) {
			const auto byte = readByte();
			if (i == 9 && byte > 1) throw std::runtime_error("Varint overflow");
			value |= uint64_t(byte & 0x7f) << (7 * i);
			if (!(byte & 0x80)) {
				if (i && byte == 0) throw std::runtime_error("Non-canonical varint");
				return value;
			}
		}
		throw ParserCorruptedDataException();
	}

	uint32_t readU32(uint32_t maxValue = UINT32_MAX) {
		const auto value = readVarint();
		if (value > maxValue) throw std::runtime_error("Unexpected value at byte " + std::to_string(offset));
		return static_cast<uint32_t>(value);
	}

	uint32_t readCount(size_t minBytes = 1) {
		const auto count = readU32();
		if (count > remaining() / minBytes) throw ParserIndexOutOfBoundException();
		return count;
	}

	bool readBool() {
		const auto value = readByte();
		if (value > 1) throw std::runtime_error("Invalid boolean at byte " + std::to_string(offset - 1));
		return value != 0;
	}

	Vector3D readVector3D() {
		Vector3D vec{};
		vec.x = readFloat();
		vec.y = readFloat();
		vec.z = readFloat();
		return vec;
	}

	float readFloat(bool allowPositiveInfinity = false) {
		const auto bits = readDword();
		float f;
		std::memcpy(&f, &bits, sizeof(f));
		if (!std::isfinite(f) && !(allowPositiveInfinity && f > 0))
			throw std::runtime_error("Invalid float at byte " + std::to_string(offset - 4));
		return f;
	}

	uint32_t readDword() {
		if (remaining() < 4) throw ParserIndexOutOfBoundException();
		const auto value = MemoryUtils::readLE<uint32_t>(reinterpret_cast<const char*>(data), offset);
		offset += 4;
		return value;
	}

	std::string readStringBytes() {
		const auto len = readU32(16u << 20);
		if (len > remaining()) throw ParserIndexOutOfBoundException();
		std::string s(reinterpret_cast<const char*>(data + offset), len);
		offset += len;
		return s;
	}

	std::string readString() {
		auto text = readStringBytes();
		for (size_t i = 0; i < text.size();) {
			const auto first = static_cast<uint8_t>(text[i++]);
			if (first < 0x80) continue;
			if (first < 0xc2 || first > 0xf4) throw std::runtime_error("Invalid UTF-8 prefix");
			const size_t length = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
			if (length > text.size() - i) throw std::runtime_error("Truncated UTF-8 sequence");
			const auto second = static_cast<uint8_t>(text[i]);
			if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
				(first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
				throw std::runtime_error("Invalid UTF-8 code point");
			for (size_t j = 0; j < length; ++j) {
				if ((text[i++] & 0xc0) != 0x80) throw std::runtime_error("Invalid UTF-8 continuation");
			}
		}
		return text;
	}

	std::vector<uint8_t> readByteSequence(uint32_t limit = UINT32_MAX) {
		return readBytesExactly(readU32(limit));
	}

	std::vector<uint8_t> readBytesExactly(uint64_t len) {
		if (len > remaining()) throw ParserIndexOutOfBoundException();
		if (!len) return {};
		std::vector<uint8_t> bytes(data + offset, data + offset + len);
		offset += static_cast<size_t>(len);
		return bytes;
	}

	bool isEOF() { return offset >= size; }
};
