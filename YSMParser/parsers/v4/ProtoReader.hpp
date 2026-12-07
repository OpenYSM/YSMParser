#pragma once
#include <bit>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Proto {

enum class WireType : uint8_t {
	Varint = 0,
	Fixed64 = 1,
	Bytes = 2,
	Fixed32 = 5
};

struct Field {
	uint32_t number = 0;
	WireType type = WireType::Varint;
	uint64_t value = 0;
	std::string_view bytes;
};

inline uint64_t readVarint(std::string_view data, size_t& pos) {
	uint64_t result = 0;
	for (int shift = 0; shift < 64; shift += 7) {
		if (pos >= data.size()) {
			throw std::runtime_error("Truncated protobuf varint");
		}
		const auto byte = static_cast<uint8_t>(data[pos++]);
		result |= static_cast<uint64_t>(byte & 0x7F) << shift;
		if ((byte & 0x80) == 0) {
			return result;
		}
	}
	throw std::runtime_error("Protobuf varint overflow");
}

template <typename T>
inline T readFixed(std::string_view data, size_t& pos) {
	if (data.size() - pos < sizeof(T)) {
		throw std::runtime_error("Truncated protobuf fixed field");
	}
	T value = 0;
	for (size_t i = 0; i < sizeof(T); ++i) {
		value |= static_cast<T>(static_cast<uint8_t>(data[pos + i])) << (8 * i);
	}
	pos += sizeof(T);
	return value;
}

inline std::string_view view(const std::vector<uint8_t>& data) {
	return { reinterpret_cast<const char*>(data.data()), data.size() };
}

class Message {
public:
	Message() = default;

	explicit Message(std::string_view data) {
		size_t pos = 0;
		while (pos < data.size()) {
			const uint64_t key = readVarint(data, pos);
			Field field;
			field.number = static_cast<uint32_t>(key >> 3);
			field.type = static_cast<WireType>(key & 7);
			switch (field.type) {
			case WireType::Varint:
				field.value = readVarint(data, pos);
				break;
			case WireType::Fixed64:
				field.value = readFixed<uint64_t>(data, pos);
				break;
			case WireType::Fixed32:
				field.value = readFixed<uint32_t>(data, pos);
				break;
			case WireType::Bytes: {
				const uint64_t length = readVarint(data, pos);
				if (length > data.size() - pos) {
					throw std::runtime_error("Truncated protobuf length-delimited field");
				}
				field.bytes = data.substr(pos, static_cast<size_t>(length));
				pos += static_cast<size_t>(length);
				break;
			}
			default:
				throw std::runtime_error("Unsupported protobuf wire type");
			}
			m_fields.push_back(field);
		}
	}

	explicit Message(const std::vector<uint8_t>& data) : Message(view(data)) {}

	const std::vector<Field>& fields() const { return m_fields; }

	const Field* find(uint32_t number) const {
		const Field* result = nullptr;
		for (const auto& field : m_fields) {
			if (field.number == number) {
				result = &field;
			}
		}
		return result;
	}

	bool has(uint32_t number) const { return find(number) != nullptr; }

	uint64_t varint(uint32_t number, uint64_t fallback = 0) const {
		const Field* field = find(number);
		return field != nullptr && field->type != WireType::Bytes ? field->value : fallback;
	}

	bool boolean(uint32_t number, bool fallback = false) const {
		const Field* field = find(number);
		return field != nullptr && field->type == WireType::Varint ? field->value != 0 : fallback;
	}

	float f32(uint32_t number, float fallback = 0.0f) const {
		const Field* field = find(number);
		if (field == nullptr || field->type != WireType::Fixed32) {
			return fallback;
		}
		return std::bit_cast<float>(static_cast<uint32_t>(field->value));
	}

	std::string_view bytes(uint32_t number) const {
		const Field* field = find(number);
		return field != nullptr && field->type == WireType::Bytes ? field->bytes : std::string_view{};
	}

	std::string string(uint32_t number) const { return std::string(bytes(number)); }

	Message message(uint32_t number) const { return Message(bytes(number)); }

	std::vector<Message> messages(uint32_t number) const {
		std::vector<Message> result;
		for (const auto& field : m_fields) {
			if (field.number == number && field.type == WireType::Bytes) {
				result.emplace_back(field.bytes);
			}
		}
		return result;
	}

	std::vector<std::string> strings(uint32_t number) const {
		std::vector<std::string> result;
		for (const auto& field : m_fields) {
			if (field.number == number && field.type == WireType::Bytes) {
				result.emplace_back(field.bytes);
			}
		}
		return result;
	}

	std::vector<float> floats(uint32_t number) const {
		std::vector<float> result;
		for (const auto& field : m_fields) {
			if (field.number != number) {
				continue;
			}
			if (field.type == WireType::Fixed32) {
				result.push_back(std::bit_cast<float>(static_cast<uint32_t>(field.value)));
			}
			else if (field.type == WireType::Bytes) {
				size_t pos = 0;
				while (pos < field.bytes.size()) {
					result.push_back(std::bit_cast<float>(readFixed<uint32_t>(field.bytes, pos)));
				}
			}
		}
		return result;
	}

	std::vector<uint32_t> uint32s(uint32_t number) const {
		std::vector<uint32_t> result;
		for (const auto& field : m_fields) {
			if (field.number != number) {
				continue;
			}
			if (field.type == WireType::Varint) {
				result.push_back(static_cast<uint32_t>(field.value));
			}
			else if (field.type == WireType::Bytes) {
				size_t pos = 0;
				while (pos < field.bytes.size()) {
					result.push_back(static_cast<uint32_t>(readVarint(field.bytes, pos)));
				}
			}
		}
		return result;
	}

	std::vector<std::pair<std::string, Message>> mapEntries(uint32_t number) const {
		std::vector<std::pair<std::string, Message>> result;
		for (const auto& entry : messages(number)) {
			result.emplace_back(entry.string(1), entry);
		}
		return result;
	}

private:
	std::vector<Field> m_fields;
};

}
