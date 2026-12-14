#pragma once
#include "ModelData.hpp"
#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace YSMV3 {

inline std::string asText(const json& value, std::string fallback = {}) {
	if (value.is_string()) return value.get<std::string>();
	if (value.is_boolean()) return value.get<bool>() ? "true" : "false";
	if (value.is_number_integer()) return std::to_string(value.get<int64_t>());
	if (value.is_number_unsigned()) return std::to_string(value.get<uint64_t>());
	if (value.is_number_float()) return value.dump();
	return fallback;
}

inline std::string textOf(const json& object, const char* key, std::string fallback = {}) {
	if (!object.is_object()) return fallback;
	const auto it = object.find(key);
	return it == object.end() ? fallback : asText(*it, fallback);
}

inline std::optional<double> parseNumber(std::string_view text) {
	while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
	while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
	if (!text.empty() && text.front() == '+') text.remove_prefix(1);
	double value = 0.0;
	const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
	if (result.ec != std::errc() || result.ptr != text.data() + text.size() || text.empty()) {
		return std::nullopt;
	}
	return value;
}

inline double asNumber(const json& value, double fallback) {
	if (value.is_number()) return value.get<double>();
	if (value.is_boolean()) return value.get<bool>() ? 1.0 : 0.0;
	if (value.is_string()) {
		if (const auto parsed = parseNumber(value.get_ref<const std::string&>())) return *parsed;
	}
	return fallback;
}

inline double numberOf(const json& object, const char* key, double fallback) {
	if (!object.is_object()) return fallback;
	const auto it = object.find(key);
	return it == object.end() ? fallback : asNumber(*it, fallback);
}

inline bool asFlag(const json& value, bool fallback) {
	if (value.is_boolean()) return value.get<bool>();
	if (value.is_number()) return value.get<double>() != 0.0;
	if (value.is_string()) return value.get_ref<const std::string&>() == "true";
	return fallback;
}

inline bool flagOf(const json& object, const char* key, bool fallback) {
	if (!object.is_object()) return fallback;
	const auto it = object.find(key);
	return it == object.end() ? fallback : asFlag(*it, fallback);
}

inline const json* member(const json& object, const char* key) {
	if (!object.is_object()) return nullptr;
	const auto it = object.find(key);
	return it == object.end() || it->is_null() ? nullptr : &*it;
}

inline std::vector<std::pair<std::string, std::string>> textPairs(const json* object) {
	std::vector<std::pair<std::string, std::string>> out;
	if (object != nullptr && object->is_object()) {
		for (const auto& [key, value] : object->items()) {
			out.emplace_back(key, asText(value));
		}
	}
	return out;
}

inline std::vector<std::string> textList(const json* value) {
	std::vector<std::string> out;
	if (value == nullptr) return out;
	if (value->is_array()) {
		for (const auto& item : *value) {
			out.push_back(asText(item));
		}
	}
	else {
		out.push_back(asText(*value));
	}
	return out;
}

}
