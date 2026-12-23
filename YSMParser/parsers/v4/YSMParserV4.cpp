#include "YSMParserV4.hpp"
#include "MolangDecompiler.hpp"
#include "ProtoReader.hpp"
#include "../CubeRestore.hpp"
#include "../exceptions/ParserException.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <fpng.h>
#include <zstd.h>
#include <webp/decode.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace {

using json = nlohmann::ordered_json;

constexpr unsigned char kMagic[] = { 0xEF, 0xBB, 0xBF, 'Y', 'S', 'G', 'P', '2', '\n', '\n' };
constexpr size_t kMagicSize = sizeof(kMagic);
constexpr size_t kBaseHeaderSize = 64;
constexpr size_t kMaxDecodedChunk = 512u * 1024u * 1024u;

class ByteCursor {
public:
	ByteCursor(const char* data, size_t size, size_t offset) : m_data(data), m_size(size), m_pos(offset) {}

	size_t position() const { return m_pos; }

	void require(size_t count) const {
		if (count > m_size || m_pos > m_size - count) {
			throw ParserIndexOutOfBoundException();
		}
	}

	template <typename T>
	T read() {
		require(sizeof(T));
		T value = MemoryUtils::readLE<T>(m_data, m_pos);
		m_pos += sizeof(T);
		return value;
	}

	std::string fixedString(size_t width) {
		require(width);
		const char* start = m_data + m_pos;
		size_t length = 0;
		while (length < width && start[length] != '\0') {
			++length;
		}
		m_pos += width;
		return std::string(start, length);
	}

	std::string shortString() {
		const auto length = read<uint8_t>();
		require(length);
		std::string value(m_data + m_pos, length);
		m_pos += length;
		return value;
	}

	void skip(size_t count) {
		require(count);
		m_pos += count;
	}

private:
	const char* m_data;
	size_t m_size;
	size_t m_pos;
};

std::string sanitizeSegment(std::string name) {
	static const std::string invalid = "\\/:*?\"<>|";
	for (char& c : name) {
		if (invalid.find(c) != std::string::npos || static_cast<unsigned char>(c) < 0x20) {
			c = '_';
		}
	}
	while (!name.empty() && (name.back() == ' ' || name.back() == '.')) {
		name.pop_back();
	}
	if (name.empty()) {
		return "unnamed";
	}
	return name;
}

std::string sanitizePath(const std::string& path) {
	std::string result;
	size_t start = 0;
	while (start <= path.size()) {
		size_t end = path.find_first_of("/\\", start);
		if (end == std::string::npos) {
			end = path.size();
		}
		std::string segment = path.substr(start, end - start);
		if (!segment.empty() && segment != "." && segment != "..") {
			if (!result.empty()) {
				result += '/';
			}
			result += sanitizeSegment(segment);
		}
		start = end + 1;
	}
	return result.empty() ? "unnamed" : result;
}

std::string toUpper(std::string value) {
	for (char& c : value) {
		if (c >= 'a' && c <= 'z') {
			c = static_cast<char>(c - 'a' + 'A');
		}
	}
	return value;
}

float cleanNumber(float value) {
	if (!std::isfinite(value)) {
		return 0.0f;
	}
	if (std::abs(value) < 1e-9f) {
		return 0.0f;
	}
	const float rounded = std::round(value);
	if (std::abs(value - rounded) < 1e-6f) {
		return rounded;
	}
	return std::round(value * 100000.0f) / 100000.0f;
}

json jsonFloat(float value) {
	if (!std::isfinite(value)) {
		return 0;
	}
	if (value == std::trunc(value) && std::abs(value) < 1e9f) {
		return static_cast<int64_t>(value);
	}
	return std::strtod(Molang::formatFloat(value).c_str(), nullptr);
}

json jsonVector(const Vector3D& vec) {
	return json::array({ jsonFloat(cleanNumber(vec.x)), jsonFloat(cleanNumber(vec.y)), jsonFloat(cleanNumber(vec.z)) });
}

std::string secondsKey(float ticks) {
	const double seconds = static_cast<double>(ticks) / 20.0;
	if (std::abs(seconds) < 1e-6) {
		return "0.0";
	}
	char buffer[64];
	std::snprintf(buffer, sizeof(buffer), "%.6f", seconds);
	std::string text = buffer;
	while (!text.empty() && text.back() == '0') {
		text.pop_back();
	}
	if (!text.empty() && text.back() == '.') {
		text.push_back('0');
	}
	return text;
}

std::string dump(const json& value, bool pretty) {
	return pretty ? value.dump(4, ' ', false, json::error_handler_t::replace) : value.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::vector<uint8_t> toBytes(const std::string& text) {
	return std::vector<uint8_t>(text.begin(), text.end());
}

std::vector<uint8_t> encodePng(const uint8_t* rgba, uint32_t width, uint32_t height) {
	static std::once_flag initFlag;
	std::call_once(initFlag, []() { fpng::fpng_init(); });
	std::vector<uint8_t> png;
	if (!fpng::fpng_encode_image_to_memory(rgba, width, height, 4, png)) {
		throw std::runtime_error("PNG encoding failed");
	}
	return png;
}

void appendPrograms(json& target, const std::string& text) {
	if (!text.empty()) {
		target.push_back(text);
	}
}

class ProgramWriter {
public:
	explicit ProgramWriter(std::set<std::string>& warnings) : m_warnings(warnings) {}

	std::string operator()(const Proto::Message& program, Molang::Style style) const {
		if (program.has(3)) {
			return program.string(3);
		}
		const auto bytecode = program.bytes(2);
		if (bytecode.empty()) {
			return style == Molang::Style::Expression ? "0" : "";
		}
		const auto format = program.varint(1);
		if (format != 1) {
			m_warnings.insert("Unsupported program format " + std::to_string(format));
			return style == Molang::Style::Expression ? "0" : "";
		}
		try {
			return Molang::decompile(bytecode, style);
		}
		catch (const std::exception& e) {
			m_warnings.insert(std::string("Failed to decompile Molang program: ") + e.what());
			return style == Molang::Style::Expression ? "0" : "";
		}
	}

	json expressionValue(const Proto::Message& value) const {
		if (value.has(1)) {
			return jsonFloat(cleanNumber(value.f32(1)));
		}
		if (value.has(2)) {
			return (*this)(value.message(2), Molang::Style::Expression);
		}
		return 0;
	}

	json vector(const std::vector<Proto::Message>& values) const {
		if (values.size() == 1) {
			return expressionValue(values.front());
		}
		json result = json::array();
		for (const auto& value : values) {
			result.push_back(expressionValue(value));
		}
		return result;
	}

private:
	std::set<std::string>& m_warnings;
};

bool hasVarintField(const Proto::Message& message, uint32_t number) {
	const auto* field = message.find(number);
	return field != nullptr && field->type == Proto::WireType::Varint;
}

bool hasFloatField(const Proto::Message& message, uint32_t number) {
	const auto* field = message.find(number);
	return field != nullptr && field->type == Proto::WireType::Fixed32;
}

bool hasMessageField(const Proto::Message& message, uint32_t number) {
	const auto* field = message.find(number);
	return field != nullptr && field->type == Proto::WireType::Bytes;
}

json rotationJson(const Proto::Message& rotation) {
	json result = json::array();
	for (uint32_t axis = 1; axis <= 4; ++axis) {
		result.push_back(hasFloatField(rotation, axis) ? jsonFloat(rotation.f32(axis)) : json(axis == 4 ? 1 : 0));
	}
	return result;
}

class PhysicsRestorer {
public:
	PhysicsRestorer(const Proto::Message& model, std::set<std::string>& warnings)
		: m_warnings(warnings), m_program(warnings) {
		const auto sources = model.messages(5);
		for (size_t i = 0; i < sources.size(); ++i) {
			const auto& source = sources[i];
			if (source.has(4)) {
				m_warnings.insert("Physics max_pull_frequency_hz is not represented in raw physics JSON");
			}
			const std::string text = m_program(source.message(1), Molang::Style::Expression);
			for (const auto& target : source.messages(3)) {
				const int kind = static_cast<int>(target.varint(1));
				const int index = target.has(2) ? static_cast<int>(target.varint(2)) : -1;
				const int field = static_cast<int>(target.varint(3));
				const int axis = target.has(4) ? static_cast<int>(target.varint(4)) : -1;
				if (target.has(5)) {
					m_warnings.insert("Physics source curve base is not represented in raw physics JSON");
				}
				m_sources[slotKey(kind, index, field, axis)] = SourceSlot{ text, static_cast<int>(i) };
			}
		}
	}

	json convert(const Proto::Message& model) const {
		json result = json::object();
		if (hasMessageField(model, 1)) {
			result["gravity"] = vectorValue(1, -1, 2, model.message(1));
		}
		json bodies = json::array();
		const auto rigidBodies = model.messages(2);
		for (size_t i = 0; i < rigidBodies.size(); ++i) {
			bodies.push_back(convertBody(rigidBodies[i], static_cast<int>(i)));
		}
		if (!bodies.empty()) {
			result["rigid_bodies"] = std::move(bodies);
		}
		json joints = json::array();
		const auto modelJoints = model.messages(3);
		for (size_t i = 0; i < modelJoints.size(); ++i) {
			joints.push_back(convertJoint(modelJoints[i], static_cast<int>(i)));
		}
		if (!joints.empty()) {
			result["joints"] = std::move(joints);
		}
		json distances = json::array();
		const auto distanceJoints = model.messages(4);
		for (size_t i = 0; i < distanceJoints.size(); ++i) {
			distances.push_back(convertDistanceJoint(distanceJoints[i], static_cast<int>(i)));
		}
		if (!distances.empty()) {
			result["distance_joints"] = std::move(distances);
		}
		return result;
	}

private:
	struct SourceSlot {
		std::string text;
		int sourceIndex = -1;
	};

	static std::string slotKey(int kind, int index, int field, int axis) {
		return std::to_string(kind) + ":" + std::to_string(index) + ":" + std::to_string(field) + ":" + std::to_string(axis);
	}

	const SourceSlot* findSource(int kind, int index, int field, int axis = -1) const {
		const auto found = m_sources.find(slotKey(kind, index, field, axis));
		return found == m_sources.end() ? nullptr : &found->second;
	}

	static std::string modeName(uint64_t mode) {
		switch (mode) {
		case 0: return "MODE_0_BONE";
		case 1: return "MODE_1_PHYSICS";
		case 2: return "MODE_2_PHYSICS_BONE";
		default: return std::to_string(mode);
		}
	}

	static std::string poseName(uint64_t pose) {
		return pose == 1 ? "ANIMATION" : "REST_POSE";
	}

	static json jsonDegrees(float radians) {
		return jsonFloat(static_cast<float>(static_cast<double>(radians) * 180.0 / M_PI));
	}

	void putScalar(json& out, const char* key, int kind, int index, int quantity,
		const Proto::Message& owner, uint32_t field) const {
		if (const auto* source = findSource(kind, index, quantity)) {
			out[key] = source->text;
		}
		else if (hasFloatField(owner, field)) {
			out[key] = jsonFloat(owner.f32(field));
		}
	}

	void putBoolScalar(json& out, const char* key, int kind, int index, int quantity,
		const Proto::Message& owner, uint32_t field) const {
		if (const auto* source = findSource(kind, index, quantity)) {
			out[key] = source->text;
		}
		else if (hasVarintField(owner, field)) {
			out[key] = owner.boolean(field);
		}
	}

	void putAngle(json& out, const char* key, int index, int quantity,
		const Proto::Message& owner, uint32_t field) const {
		if (const auto* source = findSource(3, index, quantity)) {
			out[key] = source->text;
		}
		else if (hasFloatField(owner, field)) {
			out[key] = jsonDegrees(owner.f32(field));
		}
	}

	json vectorValue(int kind, int index, int quantity, const Proto::Message& vector) const {
		json result = json::array();
		for (int axis = 0; axis < 3; ++axis) {
			if (const auto* source = findSource(kind, index, quantity, axis)) {
				result.push_back(source->text);
			}
			else if (hasFloatField(vector, static_cast<uint32_t>(axis + 1))) {
				result.push_back(jsonFloat(vector.f32(static_cast<uint32_t>(axis + 1))));
			}
			else {
				result.push_back(0);
			}
		}
		return result;
	}

	static json completeVector(const Proto::Message& vector) {
		json result = json::array();
		for (uint32_t axis = 1; axis <= 3; ++axis) {
			result.push_back(hasFloatField(vector, axis) ? jsonFloat(vector.f32(axis)) : json(0));
		}
		return result;
	}

	json dampingValue(int jointIndex, int quantity, const Proto::Message& damping) const {
		const SourceSlot* first = nullptr;
		bool sameSource = true;
		for (int axis = 0; axis < 3; ++axis) {
			const auto* source = findSource(3, jointIndex, quantity, axis);
			if (source == nullptr) {
				sameSource = false;
				break;
			}
			if (axis == 0) {
				first = source;
			}
			else if (source->sourceIndex != first->sourceIndex || source->text != first->text) {
				sameSource = false;
				break;
			}
		}
		if (sameSource && first != nullptr) {
			return first->text;
		}
		static const char* names[] = { "x", "y", "z" };
		json result = json::object();
		for (int axis = 0; axis < 3; ++axis) {
			if (const auto* source = findSource(3, jointIndex, quantity, axis)) {
				result[names[axis]] = source->text;
			}
			else if (hasFloatField(damping, static_cast<uint32_t>(axis + 1))) {
				result[names[axis]] = jsonFloat(damping.f32(static_cast<uint32_t>(axis + 1)));
			}
		}
		return result;
	}

	json convertBody(const Proto::Message& body, int bodyIndex) const {
		json result = json::object();
		if (hasMessageField(body, 1)) {
			result["name"] = body.string(1);
		}
		result["mode"] = modeName(body.varint(2));
		if (hasMessageField(body, 3)) {
			result["bone"] = body.string(3);
		}
		putBoolScalar(result, "active", 2, bodyIndex, 1, body, 23);
		putScalar(result, "gravity_scale", 2, bodyIndex, 3, body, 17);
		putScalar(result, "gravity_falloff", 2, bodyIndex, 4, body, 18);
		putScalar(result, "linear_damping", 2, bodyIndex, 5, body, 13);
		putScalar(result, "angular_damping", 2, bodyIndex, 6, body, 14);
		putScalar(result, "immobile", 2, bodyIndex, 7, body, 19);
		putScalar(result, "friction", 2, bodyIndex, 8, body, 16);
		putScalar(result, "restitution", 2, bodyIndex, 9, body, 15);

		json shape = json::object();
		if (hasMessageField(body, 5)) {
			shape["type"] = "SPHERE";
			const auto sphere = body.message(5);
			putScalar(shape, "radius", 2, bodyIndex, 32, sphere, 1);
		}
		else if (hasMessageField(body, 6)) {
			shape["type"] = "BOX";
			const auto box = body.message(6);
			if (hasMessageField(box, 1)) {
				shape["half_extents"] = vectorValue(2, bodyIndex, 34, box.message(1));
			}
		}
		else if (hasMessageField(body, 7)) {
			shape["type"] = "CAPSULE";
			const auto capsule = body.message(7);
			putScalar(shape, "radius", 2, bodyIndex, 32, capsule, 1);
			putScalar(shape, "half_height", 2, bodyIndex, 33, capsule, 2);
		}
		else {
			shape["type"] = "NONE";
		}
		result["shape"] = std::move(shape);
		if (hasMessageField(body, 8)) {
			result["local_position"] = vectorValue(2, bodyIndex, 35, body.message(8));
		}
		if (hasMessageField(body, 9)) {
			result["local_rotation"] = rotationJson(body.message(9));
		}
		if (hasVarintField(body, 10)) {
			result["collision_group"] = body.varint(10);
		}
		if (hasVarintField(body, 11)) {
			result["non_collision_mask"] = body.varint(11);
		}
		if (hasMessageField(body, 20)) {
			result["immobile_ref_bone"] = body.string(20);
		}
		if (hasVarintField(body, 21)) {
			result["disable_when_hidden"] = body.boolean(21);
		}
		if (hasVarintField(body, 22)) {
			result["non_collision_set"] = body.varint(22);
		}
		putScalar(result, "mass", 2, bodyIndex, 36, body, 12);
		if (hasFloatField(body, 24)) {
			m_warnings.insert("Physics additional_inertia is not represented in raw physics JSON");
		}
		return result;
	}

	json convertJoint(const Proto::Message& joint, int jointIndex) const {
		json result = json::object();
		if (hasMessageField(joint, 1)) {
			result["name"] = joint.string(1);
		}
		if (hasVarintField(joint, 2)) {
			result["body_a"] = joint.varint(2);
		}
		if (hasVarintField(joint, 3)) {
			result["body_b"] = joint.varint(3);
		}
		if (hasMessageField(joint, 4)) {
			result["anchor_position"] = completeVector(joint.message(4));
		}
		if (hasMessageField(joint, 5)) {
			result["anchor_rotation"] = rotationJson(joint.message(5));
		}
		if (hasMessageField(joint, 6)) {
			result["translation_limit_min"] = completeVector(joint.message(6));
		}
		if (hasMessageField(joint, 7)) {
			result["translation_limit_max"] = completeVector(joint.message(7));
		}
		if (hasMessageField(joint, 8)) {
			const auto swing = joint.message(8);
			json limit = json::object();
			limit["type"] = "SWING_TWIST";
			putAngle(limit, "twist_min", jointIndex, 37, swing, 1);
			putAngle(limit, "twist_max", jointIndex, 38, swing, 2);
			putAngle(limit, "swing_y_min", jointIndex, 39, swing, 3);
			putAngle(limit, "swing_y_max", jointIndex, 40, swing, 4);
			putAngle(limit, "swing_z_min", jointIndex, 41, swing, 5);
			putAngle(limit, "swing_z_max", jointIndex, 42, swing, 6);
			result["rotation_limit"] = std::move(limit);
		}
		else if (hasMessageField(joint, 9)) {
			const auto cone = joint.message(9);
			json limit = json::object();
			limit["type"] = "CONE";
			putAngle(limit, "twist_min", jointIndex, 37, cone, 1);
			putAngle(limit, "twist_max", jointIndex, 38, cone, 2);
			putAngle(limit, "cone_half_angle", jointIndex, 11, cone, 3);
			result["rotation_limit"] = std::move(limit);
		}
		if (hasMessageField(joint, 10)) {
			const auto stiffness = joint.message(10);
			json spring = json::object();
			spring["type"] = "STIFFNESS";
			if (hasMessageField(stiffness, 1)) {
				spring["linear_stiffness"] = vectorValue(3, jointIndex, 16, stiffness.message(1));
			}
			if (hasMessageField(stiffness, 2)) {
				spring["angular_stiffness"] = vectorValue(3, jointIndex, 17, stiffness.message(2));
			}
			if (hasMessageField(stiffness, 3)) {
				spring["linear_damping"] = dampingValue(jointIndex, 18, stiffness.message(3));
			}
			if (hasMessageField(stiffness, 4)) {
				spring["angular_damping"] = dampingValue(jointIndex, 19, stiffness.message(4));
			}
			result["spring"] = std::move(spring);
		}
		else if (hasMessageField(joint, 11)) {
			const auto frequency = joint.message(11);
			json spring = json::object();
			spring["type"] = "FREQUENCY";
			if (hasMessageField(frequency, 1)) {
				spring["linear_frequency_hz"] = vectorValue(3, jointIndex, 12, frequency.message(1));
			}
			if (hasMessageField(frequency, 2)) {
				spring["angular_frequency_hz"] = vectorValue(3, jointIndex, 13, frequency.message(2));
			}
			if (hasMessageField(frequency, 3)) {
				spring["linear_damping_ratio"] = vectorValue(3, jointIndex, 14, frequency.message(3));
			}
			if (hasMessageField(frequency, 4)) {
				spring["angular_damping_ratio"] = vectorValue(3, jointIndex, 15, frequency.message(4));
			}
			result["spring"] = std::move(spring);
		}
		putBoolScalar(result, "active", 3, jointIndex, 1, joint, 14);
		if (const auto* source = findSource(3, jointIndex, 10)) {
			json targetPose = json::object();
			targetPose["animation_if"] = source->text;
			result["target_pose"] = std::move(targetPose);
		}
		else if (hasVarintField(joint, 12)) {
			result["target_pose"] = poseName(joint.varint(12));
		}
		if (hasVarintField(joint, 13)) {
			result["disable_collisions"] = joint.boolean(13);
		}
		if (hasVarintField(joint, 15)) {
			result["limit_pose"] = poseName(joint.varint(15));
		}
		return result;
	}

	json convertDistanceJoint(const Proto::Message& joint, int distanceIndex) const {
		json result = json::object();
		if (hasMessageField(joint, 1)) {
			result["name"] = joint.string(1);
		}
		if (hasVarintField(joint, 2)) {
			result["body_a"] = joint.varint(2);
		}
		if (hasVarintField(joint, 3)) {
			result["body_b"] = joint.varint(3);
		}
		if (hasMessageField(joint, 4)) {
			result["anchor_a"] = completeVector(joint.message(4));
		}
		if (hasMessageField(joint, 5)) {
			result["anchor_b"] = completeVector(joint.message(5));
		}
		putScalar(result, "min_distance", 4, distanceIndex, 20, joint, 6);
		putScalar(result, "max_distance", 4, distanceIndex, 21, joint, 7);
		if (hasMessageField(joint, 8)) {
			const auto stiffness = joint.message(8);
			json spring = json::object();
			spring["type"] = "STIFFNESS";
			putScalar(spring, "stiffness", 4, distanceIndex, 24, stiffness, 1);
			putScalar(spring, "damping", 4, distanceIndex, 25, stiffness, 2);
			result["spring"] = std::move(spring);
		}
		else if (hasMessageField(joint, 9)) {
			const auto frequency = joint.message(9);
			json spring = json::object();
			spring["type"] = "FREQUENCY";
			putScalar(spring, "frequency_hz", 4, distanceIndex, 22, frequency, 1);
			putScalar(spring, "damping_ratio", 4, distanceIndex, 23, frequency, 2);
			result["spring"] = std::move(spring);
		}
		putBoolScalar(result, "active", 4, distanceIndex, 1, joint, 11);
		if (hasVarintField(joint, 10)) {
			result["disable_collisions"] = joint.boolean(10);
		}
		return result;
	}

	std::set<std::string>& m_warnings;
	ProgramWriter m_program;
	std::map<std::string, SourceSlot> m_sources;
};

}

bool YSMParserV4::isContainer(const char* data, size_t size) {
	if (size < kMagicSize || std::memcmp(data, kMagic, kMagicSize) != 0) {
		return false;
	}
	const size_t limit = std::min(size, kMagicSize + 16384 + 1);
	const std::string_view head(data + kMagicSize, limit - kMagicSize);
	const size_t terminator = head.find('\0');
	if (terminator == std::string_view::npos) {
		return false;
	}
	return head.substr(0, terminator).find("<format>") == std::string_view::npos;
}

std::vector<uint8_t> YSMParserV4::getDecryptedData() {
	if (!hasChunk("manifest")) {
		return {};
	}
	return chunkData("manifest");
}

bool YSMParserV4::hasChunk(const std::string& type) const {
	return m_chunkIndex.contains(type);
}

void YSMParserV4::readContainer() {
	const char* data = m_buffer.get();
	if (!isContainer(data, m_size)) {
		throw ParserInvalidFileFormatException();
	}
	const char* summaryStart = data + kMagicSize;
	const size_t summaryLength = std::strlen(summaryStart);
	m_summary.assign(summaryStart, summaryLength);
	const size_t headerOffset = kMagicSize + summaryLength + 1;

	ByteCursor header(data, m_size, headerOffset);
	const auto headerSize = header.read<uint16_t>();
	if (headerSize < kBaseHeaderSize) {
		throw ParserInvalidFileFormatException();
	}
	const auto major = header.read<uint8_t>();
	const auto minor = header.read<uint16_t>();
	const auto patch = header.read<uint16_t>();
	const std::string qualifier = header.fixedString(13);
	m_version = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch) + (qualifier.empty() ? "" : "-" + qualifier);
	m_schema = header.fixedString(32);
	const auto propertyCount = header.read<int16_t>();
	const auto chunkCount = header.read<int16_t>();
	const auto propertySize = header.read<int32_t>();
	const auto tableSize = header.read<int32_t>();
	if (propertyCount < 0 || chunkCount <= 0 || propertySize < 0 || tableSize < 0) {
		throw ParserInvalidFileFormatException();
	}

	const size_t propertyOffset = headerOffset + headerSize;
	const size_t tableOffset = propertyOffset + static_cast<size_t>(propertySize);
	const size_t dataOffset = tableOffset + static_cast<size_t>(tableSize);
	if (dataOffset > m_size) {
		throw ParserInvalidFileFormatException();
	}

	ByteCursor properties(data, tableOffset, propertyOffset);
	for (int16_t i = 0; i < propertyCount; ++i) {
		const auto type = properties.read<int16_t>();
		m_properties[type] = properties.shortString();
	}

	ByteCursor table(data, dataOffset, tableOffset);
	size_t cursor = dataOffset;
	for (int16_t i = 0; i < chunkCount; ++i) {
		Chunk chunk;
		chunk.type = table.shortString();
		chunk.encoding = table.shortString();
		const auto size = table.read<int32_t>();
		chunk.decodeSize = table.read<int32_t>();
		chunk.flags = table.read<int32_t>();
		const auto shift = table.read<uint8_t>();
		table.skip(32);
		if (size < 0 || shift > 8) {
			throw ParserInvalidFileFormatException();
		}
		const size_t alignment = size_t{ 1 } << shift;
		chunk.offset = cursor + (alignment - cursor % alignment) % alignment;
		chunk.size = static_cast<size_t>(size);
		if (chunk.offset > m_size || chunk.size > m_size - chunk.offset) {
			throw ParserCorruptedDataException();
		}
		cursor = chunk.offset + chunk.size;
		m_chunkIndex[chunk.type] = m_chunks.size();
		m_chunks.push_back(std::move(chunk));
	}

	if (m_schema != "mixel/character") {
		m_warnings.insert("Unexpected container schema: " + m_schema);
	}
	if (cursor != m_size) {
		m_warnings.insert("Container length does not match its chunk table");
	}
}

const std::vector<uint8_t>& YSMParserV4::chunkData(const std::string& type) {
	if (auto cached = m_chunkCache.find(type); cached != m_chunkCache.end()) {
		return cached->second;
	}
	const auto found = m_chunkIndex.find(type);
	if (found == m_chunkIndex.end()) {
		throw std::runtime_error("Missing chunk: " + type);
	}
	const Chunk& chunk = m_chunks[found->second];
	const auto* stored = reinterpret_cast<const uint8_t*>(m_buffer.get() + chunk.offset);
	std::vector<uint8_t> result;
	if (chunk.encoding == "zstd") {
		if (chunk.decodeSize < 0 || static_cast<size_t>(chunk.decodeSize) > kMaxDecodedChunk) {
			throw ParserCorruptedDataException();
		}
		result.resize(static_cast<size_t>(chunk.decodeSize));
		const size_t written = ZSTD_decompress(result.data(), result.size(), stored, chunk.size);
		if (ZSTD_isError(written) || written != result.size()) {
			throw std::runtime_error("Failed to decompress chunk: " + type);
		}
	}
	else {
		result.assign(stored, stored + chunk.size);
	}
	return m_chunkCache.emplace(type, std::move(result)).first->second;
}

const std::vector<uint8_t>& YSMParserV4::blobData(uint32_t blobId) {
	return chunkData("blob-" + std::to_string(blobId));
}

std::string YSMParserV4::addFile(const std::string& relativePath, std::vector<uint8_t> data) {
	std::string path = sanitizePath(relativePath);
	if (m_usedPaths.contains(path)) {
		const auto slash = path.find_last_of('/');
		const auto dot = path.find('.', slash == std::string::npos ? 0 : slash + 1);
		const std::string stem = dot == std::string::npos ? path : path.substr(0, dot);
		const std::string extension = dot == std::string::npos ? "" : path.substr(dot);
		for (int index = 1;; ++index) {
			std::string candidate = stem + "_" + std::to_string(index) + extension;
			if (!m_usedPaths.contains(candidate)) {
				path = std::move(candidate);
				break;
			}
		}
	}
	m_usedPaths.insert(path);
	m_files.emplace_back(path, std::move(data));
	return path;
}

std::string YSMParserV4::addJson(const std::string& relativePath, const json& value) {
	return addFile(relativePath, toBytes(dump(value, isFormatJson())));
}

std::string YSMParserV4::writeImage(const std::vector<uint8_t>& data, std::string format, uint32_t width, uint32_t height, const std::string& basePath) {
	format = toUpper(format);
	if (format.empty()) {
		if (data.size() >= 8 && std::memcmp(data.data(), "\x89PNG", 4) == 0) {
			format = "PNG";
		}
		else if (data.size() >= 12 && std::memcmp(data.data(), "RIFF", 4) == 0 && std::memcmp(data.data() + 8, "WEBP", 4) == 0) {
			format = "WEBP";
		}
		else if (data.size() >= 4 && std::memcmp(data.data(), "ztx1", 4) == 0) {
			format = "ZTX";
		}
	}
	try {
		if (format == "PNG") {
			return addFile(basePath + ".png", data);
		}
		if (format == "RGBA") {
			if (width == 0 || height == 0 || data.size() != static_cast<size_t>(width) * height * 4) {
				throw std::runtime_error("RGBA image size mismatch");
			}
			return addFile(basePath + ".png", encodePng(data.data(), width, height));
		}
		if (format == "ZTX") {
			if (data.size() <= 12 || std::memcmp(data.data(), "ztx1", 4) != 0) {
				throw std::runtime_error("Invalid ZTX header");
			}
			const uint32_t w = MemoryUtils::readLE<uint32_t>(reinterpret_cast<const char*>(data.data()), 4);
			const uint32_t h = MemoryUtils::readLE<uint32_t>(reinterpret_cast<const char*>(data.data()), 8);
			const uint64_t bytes = static_cast<uint64_t>(w) * h * 4;
			if (w == 0 || h == 0 || bytes > kMaxDecodedChunk) {
				throw std::runtime_error("Invalid ZTX dimensions");
			}
			std::vector<uint8_t> pixels(static_cast<size_t>(bytes));
			const size_t written = ZSTD_decompress(pixels.data(), pixels.size(), data.data() + 12, data.size() - 12);
			if (ZSTD_isError(written) || written != pixels.size()) {
				throw std::runtime_error("Invalid ZTX payload");
			}
			return addFile(basePath + ".png", encodePng(pixels.data(), w, h));
		}
		if (format == "WEBP") {
			// Preserve author avatars byte-for-byte. Decoding WEBP to PNG here makes
			// MxcCompile re-encode the avatar as AVIF, losing the original lossy bytes.
			if (basePath.rfind("avatar/", 0) == 0) {
				return addFile(basePath + ".webp", data);
			}
			int w = 0;
			int h = 0;
			uint8_t* pixels = WebPDecodeRGBA(data.data(), data.size(), &w, &h);
			if (pixels == nullptr) {
				throw std::runtime_error("WebP decoding failed");
			}
			std::vector<uint8_t> png;
			try {
				png = encodePng(pixels, static_cast<uint32_t>(w), static_cast<uint32_t>(h));
			}
			catch (...) {
				WebPFree(pixels);
				throw;
			}
			WebPFree(pixels);
			return addFile(basePath + ".png", std::move(png));
		}
	}
	catch (const std::exception& e) {
		m_warnings.insert("Image " + basePath + " kept in original encoding: " + e.what());
	}
	if (format == "JPEG") {
		return addFile(basePath + ".jpg", data);
	}
	if (format == "AVIF") {
		return addFile(basePath + ".avif", data);
	}
	if (format == "WEBP") {
		return addFile(basePath + ".webp", data);
	}
	if (format == "ZTX") {
		return addFile(basePath + ".ztx", data);
	}
	m_warnings.insert("Unknown image format '" + format + "' for " + basePath);
	return addFile(basePath + ".bin", data);
}

std::string YSMParserV4::exportImage(const Proto::Message& image, const std::string& basePath) {
	const auto blobId = static_cast<uint32_t>(image.varint(1));
	if (blobId == 0) {
		return {};
	}
	const std::string chunkType = "blob-" + std::to_string(blobId);
	if (!hasChunk(chunkType)) {
		m_warnings.insert("Missing image chunk " + chunkType);
		return {};
	}
	std::string format = image.string(2);
	if (format.empty()) {
		format = m_chunks[m_chunkIndex.at(chunkType)].encoding;
	}
	return writeImage(chunkData(chunkType), format, static_cast<uint32_t>(image.varint(3)), static_cast<uint32_t>(image.varint(4)), basePath);
}

std::string YSMParserV4::exportNamedImage(const std::string& chunkType, const std::string& basePath) {
	if (!hasChunk(chunkType)) {
		return {};
	}
	const Chunk& chunk = m_chunks[m_chunkIndex.at(chunkType)];
	const auto packed = static_cast<uint32_t>(chunk.decodeSize);
	return writeImage(chunkData(chunkType), chunk.encoding, packed >> 16, packed & 0xFFFF, basePath);
}

json YSMParserV4::convertGeometry(const Proto::Message& geo, const std::string& name) {
	const Proto::Message geoProperties = geo.message(2);
	float textureHeight = geoProperties.f32(1);
	float textureWidth = geoProperties.f32(2);
	if (textureWidth <= 0.0f) {
		textureWidth = 64.0f;
	}
	if (textureHeight <= 0.0f) {
		textureHeight = 64.0f;
	}

	const Proto::Message cubesMessage(geo.bytes(3));
	const std::vector<Proto::Message> cubes = cubesMessage.messages(1);
	size_t cubeCursor = 0;
	size_t failedCubes = 0;

	json bones = json::array();
	for (const auto& bone : geo.messages(1)) {
		json boneJson = json::object();
		boneJson["name"] = bone.string(1);
		const std::string parent = bone.string(2);
		if (!parent.empty()) {
			boneJson["parent"] = parent;
		}
		std::vector<float> pivot = bone.floats(3);
		std::vector<float> rotate = bone.floats(4);
		pivot.resize(3, 0.0f);
		rotate.resize(3, 0.0f);
		boneJson["pivot"] = jsonVector({ -pivot[0], pivot[1], pivot[2] });
		const float toDegrees = static_cast<float>(180.0 / M_PI);
		const Vector3D rotation{ -rotate[0] * toDegrees, -rotate[1] * toDegrees, rotate[2] * toDegrees };
		if (std::abs(rotation.x) > 1e-6f || std::abs(rotation.y) > 1e-6f || std::abs(rotation.z) > 1e-6f) {
			boneJson["rotation"] = jsonVector(rotation);
		}

		json cubesJson = json::array();
		const auto cubeCount = static_cast<size_t>(bone.varint(6));
		for (size_t i = 0; i < cubeCount && cubeCursor < cubes.size(); ++i, ++cubeCursor) {
			const Proto::Message& cube = cubes[cubeCursor];
			const auto faceCount = static_cast<size_t>(cube.varint(1));
			const std::vector<float> positions = cube.floats(2);
			const std::vector<uint32_t> positionIndices = cube.uint32s(3);
			const std::vector<float> uvs = cube.floats(4);
			const std::vector<uint32_t> uvIndices = cube.uint32s(5);
			const std::vector<float> normals = cube.floats(6);
			if (faceCount == 0) {
				json emptyCube = json::object();
				emptyCube["origin"] = json::array({ 0, 0, 0 });
				emptyCube["size"] = json::array({ 0, 0, 0 });
				emptyCube["uv"] = json::object();
				cubesJson.push_back(std::move(emptyCube));
				continue;
			}
			if (positionIndices.size() < faceCount * 4 || uvIndices.size() < faceCount * 4 || normals.size() < faceCount * 3) {
				++failedCubes;
				continue;
			}
			std::vector<Face> faces;
			bool valid = true;
			for (size_t f = 0; f < faceCount && valid; ++f) {
				Face face{};
				face.normal = { normals[f * 3], normals[f * 3 + 1], normals[f * 3 + 2] };
				for (size_t v = 0; v < 4; ++v) {
					const size_t pi = static_cast<size_t>(positionIndices[f * 4 + v]) * 3;
					const size_t ui = static_cast<size_t>(uvIndices[f * 4 + v]) * 2;
					if (pi + 2 >= positions.size() || ui + 1 >= uvs.size()) {
						valid = false;
						break;
					}
					face.vertices[v].vec = { positions[pi], positions[pi + 1], positions[pi + 2] };
					face.vertices[v].u = uvs[ui];
					face.vertices[v].v = uvs[ui + 1];
				}
				faces.push_back(face);
			}
			if (!valid) {
				++failedCubes;
				continue;
			}
			try {
				const BlockbenchCube restored = restore_blockbench_cube(faces, 0.0f, static_cast<int>(textureWidth), static_cast<int>(textureHeight));
				json cubeJson = json::object();
				cubeJson["origin"] = jsonVector(restored.origin);
				cubeJson["size"] = jsonVector(restored.size);
				cubeJson["pivot"] = jsonVector(restored.pivot);
				cubeJson["rotation"] = jsonVector(restored.rotation);
				json uvJson = json::object();
				for (const auto& [faceName, box] : restored.uv) {
					uvJson[faceName] = {
						{ "uv", { jsonFloat(cleanNumber(box.u)), jsonFloat(cleanNumber(box.v)) } },
						{ "uv_size", { jsonFloat(cleanNumber(box.u_size)), jsonFloat(cleanNumber(box.v_size)) } }
					};
				}
				cubeJson["uv"] = uvJson;
				cubesJson.push_back(std::move(cubeJson));
			}
			catch (...) {
				++failedCubes;
			}
		}
		if (!cubesJson.empty()) {
			boneJson["cubes"] = std::move(cubesJson);
		}
		bones.push_back(std::move(boneJson));
	}
	if (failedCubes > 0) {
		m_warnings.insert("Model '" + name + "': " + std::to_string(failedCubes) + " cube(s) could not be restored");
	}

	json description = json::object();
	description["identifier"] = "geometry." + name;
	description["texture_width"] = jsonFloat(cleanNumber(textureWidth));
	description["texture_height"] = jsonFloat(cleanNumber(textureHeight));

	json geometry = json::object();
	geometry["description"] = std::move(description);
	geometry["bones"] = std::move(bones);

	json root = json::object();
	root["format_version"] = "1.12.0";
	root["minecraft:geometry"] = json::array({ std::move(geometry) });
	return root;
}

json YSMParserV4::convertAnimationFile(const Proto::Message& file) {
	const ProgramWriter program(m_warnings);
	json animations = json::object();
	for (const auto& animation : file.messages(1)) {
		json animationJson = json::object();
		const auto loop = animation.varint(3);
		if (loop == 1) {
			animationJson["loop"] = true;
		}
		else if (loop == 3) {
			animationJson["loop"] = "hold_on_last_frame";
		}
		const float length = animation.f32(2);
		if (std::isfinite(length) && length >= 0.0f && length < 1e30f) {
			animationJson["animation_length"] = jsonFloat(cleanNumber(length / 20.0f));
		}
		if (animation.has(4)) {
			animationJson["blend_weight"] = program.expressionValue(animation.message(4));
		}

		json bones = json::object();
		for (const auto& boneAnimation : animation.messages(5)) {
			json boneJson = json::object();
			const std::pair<uint32_t, const char*> channels[] = { { 2, "rotation" }, { 3, "position" }, { 4, "scale" } };
			for (const auto& [field, channelName] : channels) {
				const std::vector<Proto::Message> frames = boneAnimation.messages(field);
				if (frames.empty()) {
					continue;
				}
				auto frameValue = [&](const Proto::Message& frame) -> json {
					const json pre = program.vector(frame.messages(3));
					const auto postValues = frame.messages(4);
					const bool catmull = frame.varint(2) == 2;
					if (postValues.empty() && !catmull) {
						return pre;
					}
					json value = json::object();
					if (postValues.empty()) {
						value["post"] = pre;
					}
					else {
						value["pre"] = pre;
						value["post"] = program.vector(postValues);
					}
					if (catmull) {
						value["lerp_mode"] = "catmullrom";
					}
					return value;
				};
				if (frames.size() == 1 && std::abs(frames[0].f32(1)) < 1e-6f && frames[0].messages(4).empty() && frames[0].varint(2) != 2) {
					boneJson[channelName] = frameValue(frames[0]);
					continue;
				}
				json keyed = json::object();
				for (const auto& frame : frames) {
					keyed[secondsKey(frame.f32(1))] = frameValue(frame);
				}
				boneJson[channelName] = std::move(keyed);
			}
			if (!boneJson.empty()) {
				bones[boneAnimation.string(1)] = std::move(boneJson);
			}
		}
		if (!bones.empty()) {
			animationJson["bones"] = std::move(bones);
		}

		json timeline = json::object();
		for (const auto& keyframe : animation.messages(6)) {
			const std::string key = secondsKey(keyframe.f32(2));
			if (!timeline.contains(key)) {
				timeline[key] = json::array();
			}
			for (const auto& item : keyframe.messages(1)) {
				appendPrograms(timeline[key], program(item, Molang::Style::Instructions));
			}
		}
		if (!timeline.empty()) {
			animationJson["timeline"] = std::move(timeline);
		}

		json soundEffects = json::object();
		for (const auto& keyframe : animation.messages(7)) {
			const std::string key = secondsKey(keyframe.f32(2));
			json effect = { { "effect", keyframe.string(1) } };
			if (!soundEffects.contains(key)) {
				soundEffects[key] = std::move(effect);
			}
			else {
				if (!soundEffects[key].is_array()) {
					soundEffects[key] = json::array({ soundEffects[key] });
				}
				soundEffects[key].push_back(std::move(effect));
			}
		}
		if (!soundEffects.empty()) {
			animationJson["sound_effects"] = std::move(soundEffects);
		}

		animations[animation.string(1)] = std::move(animationJson);
	}

	json root = json::object();
	root["format_version"] = "1.8.0";
	root["animations"] = std::move(animations);
	return root;
}

json YSMParserV4::convertControllerFile(const Proto::Message& file) {
	const ProgramWriter program(m_warnings);
	json controllers = json::object();
	for (const auto& controller : file.messages(1)) {
		json controllerJson = json::object();
		if (controller.has(2)) {
			controllerJson["initial_state"] = controller.string(2);
		}
		json states = json::object();
		for (const auto& state : controller.messages(3)) {
			json stateJson = json::object();

			json animations = json::array();
			for (const auto& reference : state.messages(2)) {
				const std::string name = reference.string(1);
				const std::string condition = reference.has(2) ? program(reference.message(2), Molang::Style::Expression) : "true";
				if (condition == "true" || condition.empty()) {
					animations.push_back(name);
				}
				else {
					animations.push_back(json{ { name, condition } });
				}
			}
			if (!animations.empty()) {
				stateJson["animations"] = std::move(animations);
			}

			json transitions = json::array();
			for (const auto& transition : state.messages(3)) {
				transitions.push_back(json{ { transition.string(1), program(transition.message(2), Molang::Style::Expression) } });
			}
			if (!transitions.empty()) {
				stateJson["transitions"] = std::move(transitions);
			}

			const std::pair<uint32_t, const char*> hooks[] = { { 4, "on_entry" }, { 5, "on_exit" } };
			for (const auto& [field, hookName] : hooks) {
				json hook = json::array();
				for (const auto& item : state.messages(field)) {
					appendPrograms(hook, program(item, Molang::Style::Instructions));
				}
				if (!hook.empty()) {
					stateJson[hookName] = std::move(hook);
				}
			}

			if (state.has(6)) {
				const Proto::Message blend = state.message(6);
				if (blend.has(1)) {
					stateJson["blend_transition"] = jsonFloat(cleanNumber(blend.f32(1)));
				}
				else {
					json points = json::object();
					for (const auto& point : blend.messages(2)) {
						points[Molang::formatFloat(point.f32(1))] = jsonFloat(cleanNumber(point.f32(2)));
					}
					if (!points.empty()) {
						stateJson["blend_transition"] = std::move(points);
					}
				}
			}

			if (state.boolean(7)) {
				stateJson["blend_via_shortest_path"] = true;
			}

			json sounds = json::array();
			for (const auto& sound : state.strings(8)) {
				sounds.push_back(json{ { "effect", sound } });
			}
			if (!sounds.empty()) {
				stateJson["sound_effects"] = std::move(sounds);
			}

			states[state.string(1)] = std::move(stateJson);
		}
		controllerJson["states"] = std::move(states);
		controllers[controller.string(1)] = std::move(controllerJson);
	}

	json root = json::object();
	root["format_version"] = "1.19.0";
	root["animation_controllers"] = std::move(controllers);
	return root;
}

json YSMParserV4::convertTextureSet(const Proto::Message& set, const std::string& basePath) {
	const std::string uv = exportImage(set.message(1), basePath);
	std::string normal;
	std::string specular;
	if (set.has(2)) {
		normal = exportImage(set.message(2), basePath + "_normal");
	}
	if (set.has(3)) {
		specular = exportImage(set.message(3), basePath + "_specular");
	}
	json result = json::object();
	result["uv"] = uv;
	if (!normal.empty()) {
		result["normal"] = normal;
	}
	if (!specular.empty()) {
		result["specular"] = specular;
	}
	return result;
}

json YSMParserV4::convertTarget(const Proto::Message& target, bool isPlayer, const std::string& slug) {
	const auto blobId = static_cast<uint32_t>(target.varint(4));
	const Proto::Message modelData(blobData(blobId));
	json entry = json::object();

	if (!isPlayer) {
		json match = json::array();
		for (const auto& item : target.strings(3)) {
			match.push_back(item);
		}
		entry["match"] = std::move(match);
	}

	json models = json::object();
	for (const auto& [key, value] : modelData.mapEntries(1)) {
		const Proto::Message geo(value.bytes(2));
		const std::string name = isPlayer ? key : (key == "main" ? slug : slug + "_" + key);
		models[key] = addJson("models/" + name + ".json", convertGeometry(geo, sanitizeSegment(isPlayer ? key : slug + "_" + key)));
	}
	if (isPlayer) {
		entry["model"] = std::move(models);
	}
	else if (models.contains("main")) {
		entry["model"] = models["main"];
	}

	json animations = json::object();
	for (const auto& [key, value] : modelData.mapEntries(2)) {
		const std::string name = isPlayer ? key : (key == "main" ? slug : slug + "_" + key);
		animations[key] = addJson("animations/" + name + ".animation.json", convertAnimationFile(value.message(2)));
	}
	if (isPlayer) {
		if (!animations.empty()) {
			entry["animation"] = std::move(animations);
		}
	}
	else if (animations.contains("main")) {
		entry["animation"] = animations["main"];
	}

	json controllers = json::array();
	for (const auto& [key, value] : modelData.mapEntries(3)) {
		const std::string name = isPlayer ? key : (key == "main" ? slug : slug + "_" + key);
		controllers.push_back(addJson("controller/" + name + ".json", convertControllerFile(value.message(2))));
	}
	if (isPlayer) {
		entry["animation_controllers"] = std::move(controllers);
	}
	else if (!controllers.empty()) {
		entry["controller"] = controllers[0];
	}

	json textures = json::array();
	for (const auto& [key, value] : target.mapEntries(5)) {
		const std::string base = "textures/" + (isPlayer ? key : (key == "default" ? slug : slug + "_" + key));
		textures.push_back(convertTextureSet(value.message(2), base));
	}
	if (isPlayer) {
		entry["texture"] = std::move(textures);
	}
	else if (!textures.empty()) {
		entry["texture"] = textures[0];
	}

	if (isPlayer) {
		for (const auto& [key, value] : modelData.mapEntries(4)) {
			if (key != "main") {
				m_warnings.insert("Skipped non-main physics definition '" + key + "'");
				continue;
			}
			const Proto::Message physics(value.message(2));
			PhysicsRestorer restorer(physics, m_warnings);
			entry["physics"] = addJson("physics/" + sanitizeSegment(key) + ".json", restorer.convert(physics));
		}
	}
	return entry;
}

json YSMParserV4::convertMetadata(const Proto::Message& metadata) {
	json result = json::object();
	result["name"] = metadata.string(1);
	if (metadata.has(2)) {
		result["tips"] = metadata.string(2);
	}
	const Proto::Message license = metadata.message(3);
	json licenseJson = json::object();
	licenseJson["type"] = license.string(1);
	if (license.has(2)) {
		licenseJson["desc"] = license.string(2);
	}
	result["license"] = std::move(licenseJson);

	json authors = json::array();
	for (const auto& author : metadata.messages(4)) {
		json authorJson = json::object();
		const std::string name = author.string(1);
		authorJson["name"] = name;
		authorJson["role"] = author.string(2);
		json contact = json::object();
		for (const auto& pair : author.messages(3)) {
			contact[pair.string(1)] = pair.string(2);
		}
		if (!contact.empty()) {
			authorJson["contact"] = std::move(contact);
		}
		if (author.has(4)) {
			authorJson["comment"] = author.string(4);
		}
		if (author.has(5)) {
			const std::string avatar = exportImage(author.message(5), "avatar/" + sanitizeSegment(name));
			if (!avatar.empty()) {
				authorJson["avatar"] = avatar;
			}
		}
		authors.push_back(std::move(authorJson));
	}
	result["authors"] = std::move(authors);

	json links = json::object();
	for (const auto& pair : metadata.messages(5)) {
		links[pair.string(1)] = pair.string(2);
	}
	if (!links.empty()) {
		result["link"] = std::move(links);
	}
	return result;
}

json YSMParserV4::convertProperties(const Proto::Message& info, const Proto::Message& playerTarget) {
	const ProgramWriter program(m_warnings);
	const Proto::Message modelSettings = playerTarget.message(6);
	const Proto::Message settings = info.message(3);
	const Proto::Message modelProperties = info.message(2);

	json result = json::object();
	result["height_scale"] = jsonFloat(cleanNumber(modelSettings.f32(1)));
	result["width_scale"] = jsonFloat(cleanNumber(modelSettings.f32(2)));

	const std::vector<Proto::Message> extraAnimation = settings.messages(1);
	bool placeholderOnly = extraAnimation.size() == 8;
	for (size_t i = 0; i < extraAnimation.size() && placeholderOnly; ++i) {
		placeholderOnly = extraAnimation[i].string(1) == "extra" + std::to_string(i) && extraAnimation[i].string(2).empty();
	}
	if (!placeholderOnly && !extraAnimation.empty()) {
		json extra = json::object();
		for (const auto& pair : extraAnimation) {
			extra[pair.string(1)] = pair.string(2);
		}
		result["extra_animation"] = std::move(extra);
	}

	json buttons = json::array();
	for (const auto& button : settings.messages(2)) {
		json buttonJson = json::object();
		buttonJson["id"] = button.string(1);
		buttonJson["name"] = button.string(2);
		const std::string sound = button.string(3);
		if (!sound.empty()) {
			buttonJson["sound"] = sound;
		}
		json forms = json::array();
		for (const auto& form : button.messages(4)) {
			json formJson = json::object();
			formJson["type"] = form.string(1);
			formJson["title"] = form.string(2);
			formJson["description"] = form.string(3);
			const std::string write = program(form.message(9), Molang::Style::Instructions);
			// Action-only radio forms have an empty `value` (write program is a bare `return;`).
			// Emitting "0" makes the compiler treat `value` as an assignment target and degrade labels.
			formJson["value"] = write == "return;" ? std::string() : program(form.message(4), Molang::Style::Expression);
			formJson["step"] = jsonFloat(cleanNumber(form.f32(5)));
			formJson["min"] = jsonFloat(cleanNumber(form.f32(6)));
			formJson["max"] = jsonFloat(cleanNumber(form.f32(7)));
			json labels = json::object();
			for (const auto& label : form.messages(8)) {
				labels[label.string(1)] = program(label.message(2), Molang::Style::Instructions);
			}
			if (!labels.empty()) {
				formJson["labels"] = std::move(labels);
			}
			forms.push_back(std::move(formJson));
		}
		if (!forms.empty()) {
			buttonJson["config_forms"] = std::move(forms);
		}
		buttons.push_back(std::move(buttonJson));
	}
	if (!buttons.empty()) {
		result["extra_animation_buttons"] = std::move(buttons);
	}

	json classify = json::array();
	for (const auto& item : settings.messages(3)) {
		json itemJson = json::object();
		itemJson["id"] = item.string(1);
		json extra = json::object();
		for (const auto& pair : item.messages(2)) {
			extra[pair.string(1)] = pair.string(2);
		}
		itemJson["extra_animation"] = std::move(extra);
		classify.push_back(std::move(itemJson));
	}
	result["extra_animation_classify"] = std::move(classify);

	if (const std::string value = settings.string(4); !value.empty()) {
		result["default_texture"] = value;
	}
	if (const std::string value = settings.string(5); !value.empty()) {
		result["preview_animation"] = value;
	}
	result["render_layers_first"] = modelSettings.boolean(3);
	result["all_cutout"] = modelSettings.boolean(4);
	result["disable_preview_rotation"] = settings.boolean(6);
	result["gui_no_lighting"] = modelSettings.boolean(5);
	result["merge_multiline_expr"] = modelSettings.boolean(6);
	result["free"] = modelProperties.boolean(2);
	if (const std::string value = modelProperties.string(3); !value.empty()) {
		result["origin_ver"] = value;
	}

	if (settings.has(7)) {
		if (const std::string path = exportImage(settings.message(7), "textures/gui/foreground"); !path.empty()) {
			result["gui_foreground"] = path;
		}
	}
	if (settings.has(8)) {
		if (const std::string path = exportImage(settings.message(8), "textures/gui/background"); !path.empty()) {
			result["gui_background"] = path;
		}
	}
	if (const std::string path = exportNamedImage("thumb-icon", "icon"); !path.empty()) {
		result["icon"] = path;
	}
	if (const std::string path = exportNamedImage("thumb-button", "thumbnail"); !path.empty()) {
		result["thumbnail"] = path;
	}
	return result;
}

void YSMParserV4::convertCommonAssets(const Proto::Message& common) {
	for (const auto& sound : common.messages(1)) {
		const std::string name = sound.string(1);
		std::vector<uint8_t> data(sound.bytes(6).begin(), sound.bytes(6).end());
		bool complete = true;
		for (const uint32_t chunkId : sound.uint32s(7)) {
			const std::string chunkType = "blob-" + std::to_string(chunkId);
			if (!hasChunk(chunkType)) {
				complete = false;
				break;
			}
			const auto& part = chunkData(chunkType);
			data.insert(data.end(), part.begin(), part.end());
		}
		if (!complete) {
			m_warnings.insert("Sound '" + name + "' references missing chunks");
			continue;
		}
		addFile("sounds/" + name + ".ogg", std::move(data));
	}

	const auto stringsBlob = static_cast<uint32_t>(common.varint(2));
	if (stringsBlob != 0 && hasChunk("blob-" + std::to_string(stringsBlob))) {
		const ProgramWriter program(m_warnings);
		const Proto::Message strings(blobData(stringsBlob));
		for (const auto& function : strings.messages(1)) {
			addFile("functions/" + function.string(1) + ".molang", toBytes(program(function.message(2), Molang::Style::Function)));
		}
	}
}

void YSMParserV4::convertLanguages(const Proto::Message& info) {
	for (const auto& language : info.messages(1)) {
		std::map<std::string, std::string> entries;
		for (const auto& entry : language.messages(2)) {
			entries[entry.string(1)] = entry.string(2);
		}
		json content = json::object();
		for (const auto& [key, value] : entries) {
			content[key] = value;
		}
		addJson("lang/" + language.string(1) + ".json", content);
	}
}

void YSMParserV4::parse() {
	m_files.clear();
	m_usedPaths.clear();
	m_warnings.clear();
	m_chunkCache.clear();
	m_chunks.clear();
	m_chunkIndex.clear();
	m_properties.clear();

	readContainer();
	ParserLog::info("container " + m_version + ", schema " + m_schema + ", " + std::to_string(m_chunks.size()) + " chunks");
	if (isVerbose()) {
		std::cout << "Container version " << m_version << ", schema " << m_schema << ", " << m_chunks.size() << " chunk(s)\n";
	}

	const Proto::Message manifest(chunkData("manifest"));
	const Proto::Message common = manifest.message(2);
	const Proto::Message info = manifest.message(3);

	std::vector<Proto::Message> targets = manifest.messages(1);
	const Proto::Message* player = nullptr;
	for (const auto& target : targets) {
		if (target.string(1) == "player" || target.varint(2) == 1) {
			player = &target;
			break;
		}
	}
	if (player == nullptr) {
		throw std::runtime_error("Container has no player render target");
	}

	json files = json::object();
	files["player"] = convertTarget(*player, true, "player");
	json projectiles = json::array();
	json vehicles = json::array();
	for (const auto& target : targets) {
		if (&target == player) {
			continue;
		}
		const auto kind = target.varint(2);
		const std::string id = target.string(1);
		const std::vector<std::string> matches = target.strings(3);
		std::string slug = matches.empty() ? id : matches.front();
		const auto colon = slug.find(':');
		if (colon != std::string::npos && slug.substr(0, colon) == "minecraft") {
			slug = slug.substr(colon + 1);
		}
		std::replace(slug.begin(), slug.end(), '/', '_');
		std::replace(slug.begin(), slug.end(), ':', '_');
		if (kind == 3 || kind == 4) {
			json entry = convertTarget(target, false, slug);
			if (!entry.contains("model")) {
				m_warnings.insert("Skipped render target '" + id + "' without geometry");
			}
			else if (kind == 3) {
				projectiles.push_back(std::move(entry));
			}
			else {
				vehicles.push_back(std::move(entry));
			}
		}
		else {
			m_warnings.insert("Skipped render target '" + id + "' with unknown kind " + std::to_string(kind));
		}
	}
	if (!projectiles.empty()) {
		files["projectiles"] = std::move(projectiles);
	}
	if (!vehicles.empty()) {
		files["vehicles"] = std::move(vehicles);
	}

	convertCommonAssets(common);
	convertLanguages(info);

	json root = json::object();
	root["spec"] = 2;
	std::string modelId = info.message(2).string(1);
	if (modelId.empty() && m_properties.contains(2)) {
		modelId = m_properties[2];
	}
	if (!modelId.empty() && !modelId.starts_with("hash:")) {
		const auto slash = modelId.find('/');
		const auto at = modelId.find('@');
		if (slash != std::string::npos) {
			root["owner"] = modelId.substr(0, slash);
			root["name"] = modelId.substr(slash + 1, at == std::string::npos ? std::string::npos : at - slash - 1);
			if (at != std::string::npos) {
				root["version"] = modelId.substr(at + 1);
			}
		}
	}
	if (info.has(4)) {
		root["metadata"] = convertMetadata(info.message(4));
	}
	root["properties"] = convertProperties(info, *player);
	root["files"] = std::move(files);
	addJson("ysm.json", root);

	if (isDebug()) {
		for (const auto& chunk : m_chunks) {
			if (chunk.type == "verification") {
				continue;
			}
			addFile("_debug/" + chunk.type + ".bin", chunkData(chunk.type));
		}
	}

	for (const auto& warning : m_warnings) {
		ParserLog::warn(warning);
	}
}

YSMParser::ExportedFiles YSMParserV4::exportFiles() {
	ExportedFiles files;
	for (const auto& entry : m_files) {
		if (!entry.first.starts_with("_debug/")) {
			files.push_back(entry);
		}
	}
	return files;
}

void YSMParserV4::saveToDirectory(std::string output_directory) {
	namespace fs = std::filesystem;
	const fs::path root = PathUtils::utf8_to_path(output_directory);
	for (const auto& [relativePath, data] : m_files) {
		const fs::path path = root / PathUtils::utf8_to_path(relativePath);
		if (path.has_parent_path()) {
			fs::create_directories(path.parent_path());
		}
		std::ofstream output(path, std::ios::out | std::ios::binary);
		if (!output.is_open()) {
			ParserLog::warn("Failed to open file: " + PathUtils::path_to_utf8(path));
			throw ParserPathNotSupported();
		}
		output.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
		ParserLog::trace_stream() << "[EXPORT] " << PathUtils::path_to_utf8(path) << "  (" << data.size() << " bytes)" << std::endl;
	}
}
