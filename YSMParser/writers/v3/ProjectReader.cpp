#include "ProjectReader.hpp"
#include "ProjectJson.hpp"
#include "../../algorithms/Digest.hpp"
#include "../../parsers/YSMParser.hpp"
#include "../../algorithms/ImageInfo.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <iterator>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace YSMV3 {
namespace {

using FileEntry = ProjectFiles::value_type;
constexpr float kPi = 3.14159265358979323846f;

float secondsToTicks(double seconds) {
	return static_cast<float>(seconds * 20.0);
}

float keyTicks(const std::string& key) {
	const auto parsed = parseNumber(key);
	if (!parsed) {
		throw std::runtime_error("Invalid keyframe time '" + key + "'");
	}
	return secondsToTicks(*parsed);
}

std::string normalizePath(std::string_view path) {
	std::string out(path);
	std::replace(out.begin(), out.end(), '\\', '/');
	while (out.starts_with("./")) out.erase(0, 2);
	while (out.starts_with("/")) out.erase(0, 1);
	return out;
}

std::string foldCase(std::string text) {
	std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return text;
}

std::string fileStem(std::string_view path) {
	std::string name = normalizePath(path);
	if (const auto slash = name.find_last_of('/'); slash != std::string::npos) name.erase(0, slash + 1);
	if (const auto dot = name.find_last_of('.'); dot != std::string::npos) name.erase(dot);
	return name;
}

std::string withoutExtension(std::string path) {
	const auto slash = path.find_last_of('/');
	const auto dot = path.find_last_of('.');
	if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) path.erase(dot);
	return path;
}

std::string windowsSeparators(std::string path) {
	std::replace(path.begin(), path.end(), '/', '\\');
	return path;
}

Image probeImage(std::string name, const std::vector<uint8_t>& data, const std::string& path) {
	Image image;
	image.name = std::move(name);
	image.hash = Digest::sha256Hex(data.data(), data.size());
	try {
		if (data.size() >= 54 && std::memcmp(data.data(), "BM", 2) == 0) {
			const auto* raw = reinterpret_cast<const char*>(data.data());
			const auto start = MemoryUtils::readLE<uint32_t>(raw, 10);
			const auto height = static_cast<int32_t>(MemoryUtils::readLE<uint32_t>(raw, 22));
			const auto bits = MemoryUtils::readLE<uint16_t>(raw, 28);
			if (start < 54 || start > data.size() || MemoryUtils::readLE<uint32_t>(raw, 14) < 40 ||
				(bits != 24 && bits != 32) || MemoryUtils::readLE<uint32_t>(raw, 30) != 0)
				throw std::runtime_error("Unsupported BMP layout");
			image.format = 1;
			image.width = MemoryUtils::readLE<uint32_t>(raw, 18);
			image.height = static_cast<uint32_t>(std::abs(int64_t(height)));
			validateImageSize(image.width, image.height);
			const auto stride = (image.width * (bits / 8) + 3u) & ~3u;
			if (stride * image.height > data.size() - start) throw std::runtime_error("Truncated BMP");
			image.data.reserve(image.width * image.height * 4u);
			for (uint32_t y = 0; y < image.height; ++y) {
				const auto row = start + (height < 0 ? y : image.height - 1 - y) * stride;
				for (uint32_t x = 0; x < image.width; ++x) {
					const auto i = row + x * (bits / 8);
					image.data.insert(image.data.end(), { data[i + 2], data[i + 1], data[i], bits == 32 ? data[i + 3] : uint8_t(255) });
				}
			}
		} else {
			const auto info = encodedImageInfo(data);
			validateImageSize(info.width, info.height);
			image.format = info.format;
			image.width = info.width;
			image.height = info.height;
			image.data = data;
		}
	} catch (const std::runtime_error& e) {
		throw std::runtime_error(path + ": " + e.what());
	}
	return image;
}

using Mat3 = std::array<std::array<float, 3>, 3>;

Mat3 multiply(const Mat3& a, const Mat3& b) {
	Mat3 out{};
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) {
			out[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c];
		}
	}
	return out;
}

Mat3 rotationX(float angle) {
	const float c = std::cos(angle), s = std::sin(angle);
	return Mat3{ { { 1, 0, 0 }, { 0, c, -s }, { 0, s, c } } };
}

Mat3 rotationY(float angle) {
	const float c = std::cos(angle), s = std::sin(angle);
	return Mat3{ { { c, 0, s }, { 0, 1, 0 }, { -s, 0, c } } };
}

Mat3 rotationZ(float angle) {
	const float c = std::cos(angle), s = std::sin(angle);
	return Mat3{ { { c, -s, 0 }, { s, c, 0 }, { 0, 0, 1 } } };
}

std::array<float, 3> apply(const Mat3& m, const std::array<float, 3>& v) {
	return { m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2], m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2], m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2] };
}

float radians(double degrees) {
	return static_cast<float>(degrees * 3.14159265358979323846 / 180.0);
}

class FolderReader {
public:
	explicit FolderReader(const ProjectFiles& files) : m_files(files) {
		for (const auto& entry : files) {
			const std::string path = normalizePath(entry.first);
			m_exact.emplace(path, &entry);
			m_folded.emplace(foldCase(path), &entry);
		}
	}

	Model read() {
		if (const auto* ysmJson = find("ysm.json")) {
			parseYsmJson(parseJson(*ysmJson, "ysm.json"));
		}
		else {
			parseLegacy();
		}
		parseGlobalResources();
		m_model.folderHash = folderHash();
		return std::move(m_model);
	}

private:
	const std::vector<uint8_t>* find(std::string_view path) const {
		const std::string normalized = normalizePath(path);
		if (normalized.empty()) return nullptr;
		if (const auto it = m_exact.find(normalized); it != m_exact.end()) return &it->second->second;
		if (const auto it = m_folded.find(foldCase(normalized)); it != m_folded.end()) return &it->second->second;
		return nullptr;
	}

	const std::vector<uint8_t>* require(std::string_view path, std::string_view what) {
		const auto* data = find(path);
		if (data == nullptr) {
			ParserLog::warn("Missing " + std::string(what) + ": " + std::string(path));
		}
		return data;
	}

	static json parseJson(const std::vector<uint8_t>& data, std::string_view path) {
		try {
			return json::parse(data.begin(), data.end(), nullptr, true, true);
		}
		catch (const std::exception& e) {
			throw std::runtime_error("Invalid JSON in " + std::string(path) + ": " + e.what());
		}
	}

	std::string folderHash() const {
		std::vector<const FileEntry*> sorted;
		for (const auto& entry : m_files) {
			if (!entry.first.starts_with("_debug")) sorted.push_back(&entry);
		}
		std::sort(sorted.begin(), sorted.end(), [](const FileEntry* a, const FileEntry* b) { return normalizePath(a->first) < normalizePath(b->first); });
		std::string material;
		for (const auto* entry : sorted) {
			material += normalizePath(entry->first);
			material += Digest::md5Hex(entry->second.data(), entry->second.size());
		}
		return Digest::md5Hex(material.data(), material.size());
	}

	static uint32_t animationType(const std::string& key) {
		static const std::unordered_map<std::string, uint32_t> kTypes = {
			{ "main", 1 }, { "arm", 2 }, { "extra", 3 }, { "tac", 4 }, { "arrow", 5 }, { "carryon", 6 }, { "parcool", 7 },
			{ "swem", 8 }, { "slashblade", 9 }, { "tlm", 10 }, { "fp.arm", 11 }, { "fp_arm", 11 }, { "im", 12 }, { "immersive_melodies", 12 },
			{ "irons_spell_books", 13 }, { "iss", 13 }
		};
		const auto it = kTypes.find(key);
		return it == kTypes.end() ? 0 : it->second;
	}

	Image loadImage(std::string name, std::string_view path, std::string_view what) {
		const auto* data = require(path, what);
		if (data == nullptr) {
			throw std::runtime_error("Missing " + std::string(what) + ": " + std::string(path));
		}
		return probeImage(std::move(name), *data, std::string(path));
	}

	std::optional<Texture> loadTexture(const json& element, std::string name) {
		std::string uvPath;
		const json* normal = nullptr;
		const json* specular = nullptr;
		if (element.is_object()) {
			uvPath = textOf(element, "uv");
			normal = member(element, "normal");
			specular = member(element, "specular");
		}
		else {
			uvPath = asText(element);
		}
		if (uvPath.empty() || require(uvPath, "texture") == nullptr) {
			return std::nullopt;
		}
		if (name.empty()) name = fileStem(uvPath);
		Texture texture;
		texture.base = loadImage(name, uvPath, "texture");
		const std::pair<uint32_t, const json*> layers[] = { { 1, normal }, { 2, specular } };
		for (const auto& [type, layer] : layers) {
			if (layer == nullptr) continue;
			const std::string path = asText(*layer);
			if (path.empty() || require(path, "texture layer") == nullptr) continue;
			texture.layers.emplace_back(type, loadImage(name, path, "texture layer"));
		}
		return texture;
	}

	Molang molang(const json& value) const {
		Molang out;
		if (value.is_number()) {
			out.number = static_cast<float>(value.get<double>());
		}
		else if (value.is_boolean()) {
			out.number = value.get<bool>() ? 1.0f : 0.0f;
		}
		else if (value.is_string()) {
			out.isText = true;
			out.text = value.get<std::string>();
		}
		return out;
	}

	Molang3 molang3(const json& value) const {
		Molang3 out{};
		if (value.is_array()) {
			for (size_t i = 0; i < 3 && i < value.size(); ++i) {
				out[i] = molang(value[i]);
			}
		}
		else if (value.is_object()) {
			if (const auto* vector = member(value, "vector")) return molang3(*vector);
		}
		else {
			out[0] = out[1] = out[2] = molang(value);
		}
		return out;
	}

	Keyframe keyframe(float ticks, const json& value) const {
		Keyframe frame;
		frame.ticks = ticks;
		if (!value.is_object() || member(value, "vector") != nullptr) {
			frame.post = molang3(value);
			return frame;
		}
		const std::string lerp = textOf(value, "lerp_mode");
		frame.lerp = lerp == "catmullrom" ? 2 : lerp == "linear" || lerp == "step" ? 1 : 0;
		const json* pre = member(value, "pre");
		const json* post = member(value, "post");
		if (pre != nullptr && post != nullptr) {
			frame.hasPre = true;
			frame.pre = molang3(*pre);
			frame.post = molang3(*post);
		}
		else if (post != nullptr) {
			frame.post = molang3(*post);
		}
		else if (pre != nullptr) {
			frame.post = molang3(*pre);
		}
		return frame;
	}

	std::vector<Keyframe> channel(const json& bone, const char* key) const {
		std::vector<Keyframe> frames;
		const json* value = member(bone, key);
		if (value == nullptr) return frames;
		if (!value->is_object() || member(*value, "vector") != nullptr) {
			frames.push_back(keyframe(0.0f, *value));
			return frames;
		}
		for (const auto& [time, frame] : value->items()) {
			frames.push_back(keyframe(keyTicks(time), frame));
		}
		std::stable_sort(frames.begin(), frames.end(), [](const Keyframe& a, const Keyframe& b) { return a.ticks < b.ticks; });
		return frames;
	}

	std::optional<Molang> optionalMolang(const json& object, const char* key) const {
		const json* value = member(object, key);
		if (value == nullptr) return std::nullopt;
		return molang(*value);
	}

	AnimationFile parseAnimationFile(const std::vector<uint8_t>& data, std::string_view path) const {
		const json root = parseJson(data, path);
		AnimationFile file;
		file.hash = Digest::sha256Hex(data.data(), data.size());
		const json* animations = member(root, "animations");
		if (animations == nullptr || !animations->is_object()) return file;
		for (const auto& [name, body] : animations->items()) {
			if (!body.is_object()) continue;
			Animation animation;
			animation.name = name;
			if (const json* length = member(body, "animation_length")) {
				animation.ticks = secondsToTicks(asNumber(*length, 0.0));
			}
			if (const json* loop = member(body, "loop")) {
				const std::string mode = asText(*loop);
				animation.loop = mode == "true" ? 1 : mode == "hold_on_last_frame" ? 3 : 2;
			}
			animation.startDelay = optionalMolang(body, "start_delay");
			animation.loopDelay = optionalMolang(body, "loop_delay");
			animation.blendWeight = optionalMolang(body, "blend_weight");
			if (const json* override = member(body, "override_previous_animation")) {
				animation.overridePrevious = asFlag(*override, false);
			}
			if (const json* bones = member(body, "bones"); bones != nullptr && bones->is_object()) {
				for (const auto& [boneName, bone] : bones->items()) {
					if (!bone.is_object()) continue;
					BoneAnimation boneAnimation;
					boneAnimation.name = boneName;
					boneAnimation.channels[0] = channel(bone, "rotation");
					boneAnimation.channels[1] = channel(bone, "position");
					boneAnimation.channels[2] = channel(bone, "scale");
					animation.bones.push_back(std::move(boneAnimation));
				}
			}
			if (const json* timeline = member(body, "timeline"); timeline != nullptr && timeline->is_object()) {
				for (const auto& [time, events] : timeline->items()) {
					animation.timeline.emplace_back(keyTicks(time), textList(&events));
				}
			}
			if (const json* effects = member(body, "sound_effects"); effects != nullptr && effects->is_object()) {
				for (const auto& [time, effect] : effects->items()) {
					const float ticks = keyTicks(time);
					if (effect.is_array()) {
						for (const auto& item : effect) {
							animation.sounds.emplace_back(ticks, item.is_object() ? textOf(item, "effect") : asText(item));
						}
					}
					else {
						animation.sounds.emplace_back(ticks, effect.is_object() ? textOf(effect, "effect") : asText(effect));
					}
				}
			}
			file.animations.push_back(std::move(animation));
		}
		return file;
	}

	ControllerFile parseControllerFile(const std::vector<uint8_t>& data, std::string_view path) const {
		const json root = parseJson(data, path);
		ControllerFile file;
		file.name = withoutExtension(normalizePath(path));
		if (file.name.starts_with("controller/")) file.name.erase(0, 11);
		file.hash = Digest::sha256Hex(data.data(), data.size());
		const json* controllers = member(root, "animation_controllers");
		if (controllers == nullptr || !controllers->is_object()) return file;
		for (const auto& [name, body] : controllers->items()) {
			if (!body.is_object()) continue;
			Controller controller;
			controller.name = name;
			controller.initialState = textOf(body, "initial_state", "default");
			if (const json* states = member(body, "states"); states != nullptr && states->is_object()) {
				for (const auto& [stateName, stateBody] : states->items()) {
					if (!stateBody.is_object()) continue;
					ControllerState state;
					state.name = stateName;
					if (const json* animations = member(stateBody, "animations"); animations != nullptr && animations->is_array()) {
						for (const auto& item : *animations) {
							if (item.is_object()) {
								for (const auto& [key, value] : item.items()) state.animations.emplace_back(key, asText(value));
							}
							else {
								state.animations.emplace_back(asText(item), std::string());
							}
						}
					}
					if (const json* transitions = member(stateBody, "transitions"); transitions != nullptr) {
						const auto addTransitions = [&](const json& item) {
							if (item.is_object()) {
								for (const auto& [key, value] : item.items()) state.transitions.emplace_back(key, asText(value));
							}
						};
						if (transitions->is_array()) {
							for (const auto& item : *transitions) addTransitions(item);
						}
						else {
							addTransitions(*transitions);
						}
					}
					state.onEntry = textList(member(stateBody, "on_entry"));
					state.onExit = textList(member(stateBody, "on_exit"));
					if (const json* sounds = member(stateBody, "sound_effects")) {
						const auto addSound = [&](const json& item) { state.sounds.push_back(item.is_object() ? textOf(item, "effect") : asText(item)); };
						if (sounds->is_array()) {
							for (const auto& item : *sounds) addSound(item);
						}
						else {
							addSound(*sounds);
						}
					}
					const json* blend = member(stateBody, "blend_transition");
					if (blend == nullptr) blend = member(stateBody, "blend_transitions");
					if (blend != nullptr) {
						if (blend->is_object()) {
							for (const auto& [time, value] : blend->items()) {
								const auto parsed = parseNumber(time);
								state.blendCurve.emplace_back(static_cast<float>(parsed.value_or(0.0)), static_cast<float>(asNumber(value, 0.0)));
							}
						}
						else {
							state.blendValue = static_cast<float>(asNumber(*blend, 0.0));
						}
					}
					state.shortestPath = flagOf(stateBody, "blend_via_shortest_path", false);
					controller.states.push_back(std::move(state));
				}
			}
			file.controllers.push_back(std::move(controller));
		}
		return file;
	}

	void bakeFace(Cube& cube, const json& uv, const char* faceType, const char* uvFace, bool mirror, const std::array<float, 6>& box, float tw, float th, const std::array<float, 3>& rawNormal, const std::optional<std::pair<Mat3, std::array<float, 3>>>& transform) const {
		const json* face = member(uv, uvFace);
		if (face == nullptr || !face->is_object()) return;
		std::array<float, 2> start{};
		std::array<float, 2> size{};
		if (const json* value = member(*face, "uv"); value != nullptr && value->is_array()) {
			for (size_t i = 0; i < 2 && i < value->size(); ++i) start[i] = static_cast<float>(asNumber((*value)[i], 0.0));
		}
		if (const json* value = member(*face, "uv_size"); value != nullptr && value->is_array()) {
			for (size_t i = 0; i < 2 && i < value->size(); ++i) size[i] = static_cast<float>(asNumber((*value)[i], 0.0));
		}
		float u0 = start[0] / tw;
		const float v0 = start[1] / th;
		float u1 = (start[0] + size[0]) / tw;
		const float v1 = (start[1] + size[1]) / th;
		if (!mirror) std::swap(u0, u1);

		const float x1 = box[0] / 16.0f, x2 = (box[0] + box[3]) / 16.0f;
		const float y1 = box[1] / 16.0f, y2 = (box[1] + box[4]) / 16.0f;
		const float z1 = box[2] / 16.0f, z2 = (box[2] + box[5]) / 16.0f;
		const std::array<float, 3> p1{ x1, y1, z1 }, p2{ x1, y1, z2 }, p3{ x1, y2, z1 }, p4{ x1, y2, z2 };
		const std::array<float, 3> p5{ x2, y1, z1 }, p6{ x2, y1, z2 }, p7{ x2, y2, z1 }, p8{ x2, y2, z2 };
		std::array<std::array<float, 3>, 4> corners{};
		const std::string_view type(faceType);
		if (type == "west") corners = { p4, p3, p1, p2 };
		else if (type == "east") corners = { p7, p8, p6, p5 };
		else if (type == "north") corners = { p3, p7, p5, p1 };
		else if (type == "south") corners = { p8, p4, p2, p6 };
		else if (type == "up") corners = { p4, p8, p7, p3 };
		else corners = { p1, p5, p6, p2 };

		Face out;
		out.normal = rawNormal;
		if (transform) {
			const auto& [rotation, pivot] = *transform;
			out.normal = apply(rotation, rawNormal);
			const float length = std::sqrt(out.normal[0] * out.normal[0] + out.normal[1] * out.normal[1] + out.normal[2] * out.normal[2]);
			if (length > 0.0f) {
				for (auto& component : out.normal) component /= length;
			}
			for (auto& corner : corners) {
				const std::array<float, 3> local{ corner[0] - pivot[0], corner[1] - pivot[1], corner[2] - pivot[2] };
				const auto rotated = apply(rotation, local);
				corner = { rotated[0] + pivot[0], rotated[1] + pivot[1], rotated[2] + pivot[2] };
			}
		}
		out.positions = corners;
		out.u = { u0, u1, u1, u0 };
		out.v = { v0, v0, v1, v1 };
		cube.faces.push_back(out);
	}

	static std::array<float, 3> floats3(const json& object, const char* key) {
		std::array<float, 3> out{};
		if (const json* value = member(object, key); value != nullptr && value->is_array()) {
			for (size_t i = 0; i < 3 && i < value->size(); ++i) out[i] = static_cast<float>(asNumber((*value)[i], 0.0));
		}
		return out;
	}

	Geometry parseGeometry(const std::vector<uint8_t>& data, std::string_view path, uint32_t type) {
		const json root = parseJson(data, path);
		Geometry geometry;
		geometry.type = type;
		geometry.hash = Digest::sha256Hex(data.data(), data.size());

		const json* body = nullptr;
		const json* description = nullptr;
		if (const json* list = member(root, "minecraft:geometry"); list != nullptr && list->is_array() && !list->empty()) {
			body = &(*list)[0];
			description = member(*body, "description");
		}
		else if (root.is_object()) {
			for (const auto& [key, value] : root.items()) {
				if (key.starts_with("geometry.") && value.is_object()) {
					body = &value;
					description = &value;
					geometry.identifier = key;
					break;
				}
			}
		}
		if (body == nullptr) {
			ParserLog::warn("No geometry in " + std::string(path));
			return geometry;
		}
		if (description != nullptr) {
			const bool legacy = description == body;
			if (!legacy) geometry.identifier = textOf(*description, "identifier");
			geometry.textureWidth = static_cast<float>(numberOf(*description, legacy ? "texturewidth" : "texture_width", 64.0));
			geometry.textureHeight = static_cast<float>(numberOf(*description, legacy ? "textureheight" : "texture_height", 64.0));
			geometry.boundsWidth = static_cast<float>(numberOf(*description, "visible_bounds_width", 0.0));
			geometry.boundsHeight = static_cast<float>(numberOf(*description, "visible_bounds_height", 0.0));
			if (const json* offset = member(*description, "visible_bounds_offset"); offset != nullptr && offset->is_array()) {
				for (const auto& value : *offset) geometry.boundsOffset.push_back(static_cast<float>(asNumber(value, 0.0)));
			}
			geometry.heightScale = static_cast<float>(numberOf(*description, "height_scale", 0.7));
			geometry.widthScale = static_cast<float>(numberOf(*description, "width_scale", 0.7));
			if (const auto* info = member(*description, "ysm_extra_info"); info && info->is_object()) {
				geometry.extraInfo = *info;
				if (type == 1 && !find("ysm.json")) applyLegacyInfo(*info, false);
			}
		}
		if (const auto* scripts = member(*body, "scripts")) {
			geometry.variables = textPairs(member(*scripts, "variables"));
			geometry.initialize = textList(member(*scripts, "initialize"));
			geometry.preAnimation = textList(member(*scripts, "pre_animation"));
		}

		const json* bones = member(*body, "bones");
		if (bones == nullptr || !bones->is_array()) return geometry;
		for (const auto& boneJson : *bones) {
			if (!boneJson.is_object()) continue;
			Bone bone;
			bone.name = textOf(boneJson, "name");
			bone.parent = textOf(boneJson, "parent");
			const auto pivot = floats3(boneJson, "pivot");
			bone.pivot = { -pivot[0], pivot[1], pivot[2] };
			const auto rotation = floats3(boneJson, "rotation");
			bone.rotation = { -radians(rotation[0]), -radians(rotation[1]), radians(rotation[2]) };
			bone.flags[0] = flagOf(boneJson, "neverRender", false) ? 1 : 0;
			bone.flags[1] = flagOf(boneJson, "hidden", false);
			bone.flags[2] = flagOf(boneJson, "cubes_hidden", false);
			bone.flags[3] = flagOf(boneJson, "hide_children", false);
			bone.flags[4] = flagOf(boneJson, "reset", false) ? 1 : 0;
			const float boneInflate = static_cast<float>(numberOf(boneJson, "inflate", 0.0));
			const bool boneMirror = flagOf(boneJson, "mirror", false);

			if (const json* cubes = member(boneJson, "cubes"); cubes != nullptr && cubes->is_array()) {
				for (const auto& cubeJson : *cubes) {
					if (!cubeJson.is_object()) continue;
					Cube cube;
					const float inflate = static_cast<float>(numberOf(cubeJson, "inflate", boneInflate));
					const bool mirror = flagOf(cubeJson, "mirror", boneMirror);
					const auto origin = floats3(cubeJson, "origin");
					const auto size = floats3(cubeJson, "size");
					const std::array<float, 6> box{ -origin[0] - size[0] - inflate, origin[1] - inflate, origin[2] - inflate, size[0] + inflate * 2, size[1] + inflate * 2, size[2] + inflate * 2 };

					std::optional<std::pair<Mat3, std::array<float, 3>>> transform;
					if (member(cubeJson, "rotation") != nullptr || member(cubeJson, "pivot") != nullptr) {
						const auto cubePivot = floats3(cubeJson, "pivot");
						const auto cubeRotation = floats3(cubeJson, "rotation");
						const Mat3 matrix = multiply(multiply(rotationZ(radians(cubeRotation[2])), rotationY(-radians(cubeRotation[1]))), rotationX(-radians(cubeRotation[0])));
						transform.emplace(matrix, std::array<float, 3>{ -cubePivot[0] / 16.0f, cubePivot[1] / 16.0f, cubePivot[2] / 16.0f });
					}

					const json* uv = member(cubeJson, "uv");
					json boxUv;
					if (uv != nullptr && uv->is_array()) {
						const float u = uv->size() > 0 ? static_cast<float>(asNumber((*uv)[0], 0.0)) : 0.0f;
						const float v = uv->size() > 1 ? static_cast<float>(asNumber((*uv)[1], 0.0)) : 0.0f;
						const float dx = std::floor(size[0]), dy = std::floor(size[1]), dz = std::floor(size[2]);
						const auto node = [](float a, float b, float c, float d) { return json{ { "uv", { a, b } }, { "uv_size", { c, d } } }; };
						boxUv = json::object();
						boxUv["north"] = node(u + dz, v + dz, dx, dy);
						boxUv["south"] = node(u + dz + dx + dz, v + dz, dx, dy);
						boxUv["east"] = node(u, v + dz, dz, dy);
						boxUv["west"] = node(u + dz + dx, v + dz, dz, dy);
						boxUv["up"] = node(u + dz, v, dx, dz);
						boxUv["down"] = node(u + dz + dx, v + dz, dx, -dz);
						uv = &boxUv;
					}
					if (uv != nullptr && uv->is_object()) {
						const float tw = geometry.textureWidth, th = geometry.textureHeight;
						bakeFace(cube, *uv, "west", mirror ? "east" : "west", mirror, box, tw, th, { -1, 0, 0 }, transform);
						bakeFace(cube, *uv, "east", mirror ? "west" : "east", mirror, box, tw, th, { 1, 0, 0 }, transform);
						bakeFace(cube, *uv, "north", "north", mirror, box, tw, th, { 0, 0, -1 }, transform);
						bakeFace(cube, *uv, "south", "south", mirror, box, tw, th, { 0, 0, 1 }, transform);
						bakeFace(cube, *uv, "up", "up", mirror, box, tw, th, { 0, 1, 0 }, transform);
						bakeFace(cube, *uv, "down", "down", mirror, box, tw, th, { 0, -1, 0 }, transform);
					}
					if (cube.faces.size() >= 2) {
						for (int axis = 0; axis < 3; ++axis) {
							cube.flags[axis] = std::abs(size[axis]) < 3e-4f ? 1 : 0;
						}
					}
					if (const auto* flags = member(cubeJson, "zero_size"); flags && flags->is_array() && flags->size() == 3) {
						for (int axis = 0; axis < 3; ++axis) cube.flags[axis] = asFlag((*flags)[axis], false);
					}
					bone.cubes.push_back(std::move(cube));
				}
			}
			geometry.bones.push_back(std::move(bone));
		}
		return geometry;
	}

	void applyLegacyInfo(const json& info, bool overwrite) {
		if (member(info, "name") != nullptr && (overwrite || m_model.name.empty())) m_model.name = textOf(info, "name");
		if (member(info, "tips") != nullptr && (overwrite || m_model.tips.empty())) m_model.tips = textOf(info, "tips");
		if (member(info, "license") != nullptr && (overwrite || m_model.licenseType.empty())) m_model.licenseType = textOf(info, "license");
		if (member(info, "free") != nullptr && (overwrite || !m_model.free)) m_model.free = flagOf(info, "free", false);
		if (const json* authors = member(info, "authors"); authors != nullptr && authors->is_array() && (overwrite || m_model.authors.empty())) {
			m_model.authors.clear();
			for (const auto& author : *authors) {
				Author entry;
				entry.name = asText(author);
				m_model.authors.push_back(std::move(entry));
			}
		}
		if (const json* extras = member(info, "extra_animation_names"); extras != nullptr && extras->is_array() && (overwrite || m_model.extraAnimations.empty())) {
			m_model.extraAnimations.clear();
			for (size_t i = 0; i < extras->size(); ++i) {
				m_model.extraAnimations.emplace_back("extra" + std::to_string(i), asText((*extras)[i]));
			}
		}
	}

	void parseSourceInfo(const json& root) {
		if (const auto* source = member(root, "_ysm")) {
			if (const auto* info = member(*source, "export_info")) m_model.exportInfo = *info;
			for (const auto& [name, path] : textPairs(member(*source, "avatars"))) {
				if (find(path)) m_model.extraAvatars.push_back(loadImage(name, path, "avatar"));
			}
			m_model.orderInfo = textOf(*source, "order_info");
			const auto version = numberOf(*source, "format", kFormat);
			if (version >= 1 && version <= kFormat) m_model.originVersion = static_cast<uint32_t>(version);
		}
	}

	void parseYsmJson(const json& root) {
		parseSourceInfo(root);
		m_model.hasMetadata = member(root, "metadata") != nullptr;
		if (const json* metadata = member(root, "metadata")) parseMetadata(*metadata);
		if (const json* properties = member(root, "properties")) parseProperties(*properties);
		if (const json* files = member(root, "files")) {
			if (const json* player = member(*files, "player")) parsePlayer(*player);
			if (const json* arrow = member(*files, "arrow")) parseSubEntities(json{ { "arrow", *arrow } }, m_model.projectiles, "projectile");
			if (const json* vehicles = member(*files, "vehicles")) parseSubEntities(*vehicles, m_model.vehicles, "vehicle");
			for (const char* key : { "projectiles", "SubEntity", "sub_entities" }) {
				if (const json* projectiles = member(*files, key)) parseSubEntities(*projectiles, m_model.projectiles, "projectile");
			}
		}
	}

	void parseMetadata(const json& metadata) {
		m_model.name = textOf(metadata, "name");
		m_model.tips = textOf(metadata, "tips");
		if (const json* license = member(metadata, "license")) {
			if (license->is_object()) {
				m_model.licenseType = textOf(*license, "type");
				m_model.licenseDesc = textOf(*license, "desc");
			}
			else {
				m_model.licenseType = asText(*license);
			}
		}
		if (const json* authors = member(metadata, "authors"); authors != nullptr && authors->is_array()) {
			for (const auto& item : *authors) {
				Author author;
				if (item.is_object()) {
					author.name = textOf(item, "name");
					author.role = textOf(item, "role");
					author.comment = textOf(item, "comment");
					author.contacts = textPairs(member(item, "contact"));
					const std::string avatar = textOf(item, "avatar");
					if (!avatar.empty() && find(avatar) != nullptr) {
						author.avatar = loadImage(author.name, avatar, "avatar");
					}
				}
				else {
					author.name = asText(item);
				}
				m_model.authors.push_back(std::move(author));
			}
		}
		m_model.links = textPairs(member(metadata, "link"));
	}

	void parseProperties(const json& properties) {
		m_model.widthScale = static_cast<float>(numberOf(properties, "width_scale", 0.7));
		m_model.heightScale = static_cast<float>(numberOf(properties, "height_scale", 0.7));
		m_model.defaultTexture = textOf(properties, "default_texture");
		m_model.previewAnimation = textOf(properties, "preview_animation");
		m_model.free = flagOf(properties, "free", false);
		m_model.renderLayersFirst = flagOf(properties, "render_layers_first", false);
		m_model.allCutout = flagOf(properties, "force_culling", flagOf(properties, "all_cutout", false));
		const auto origin = numberOf(properties, "origin_ver", m_model.originVersion);
		if (origin >= 1 && origin <= UINT32_MAX && origin == std::floor(origin)) m_model.originVersion = static_cast<uint32_t>(origin);
		m_model.disablePreviewRotation = flagOf(properties, "disable_preview_rotation", false);
		m_model.guiNoLighting = flagOf(properties, "gui_no_lighting", false);
		m_model.mergeMultilineExpr = flagOf(properties, "merge_multiline_expr", false);
		m_model.guiForeground = textOf(properties, "gui_foreground");
		m_model.guiBackground = textOf(properties, "gui_background");
		m_model.extraAnimations = textPairs(member(properties, "extra_animation"));
		if (const json* buttons = member(properties, "extra_animation_buttons"); buttons != nullptr && buttons->is_array()) m_model.buttons = *buttons;
		if (const json* classify = member(properties, "extra_animation_classify"); classify != nullptr && classify->is_array()) m_model.classify = *classify;
	}

	void parsePlayer(const json& player) {
		if (const json* models = member(player, "model"); models != nullptr && models->is_object()) {
			const std::string mainPath = textOf(*models, "main");
			if (const auto* data = mainPath.empty() ? nullptr : require(mainPath, "model")) m_model.mainModel = parseGeometry(*data, mainPath, 1);
			const std::string armPath = textOf(*models, "arm");
			if (const auto* data = armPath.empty() ? nullptr : require(armPath, "model")) m_model.armModel = parseGeometry(*data, armPath, 2);
		}
		if (const json* textures = member(player, "texture")) {
			const auto addTexture = [&](const json& element) {
				if (auto texture = loadTexture(element, {})) m_model.textures.push_back(std::move(*texture));
			};
			if (textures->is_array()) {
				for (const auto& element : *textures) addTexture(element);
			}
			else {
				addTexture(*textures);
			}
		}
		if (const json* animations = member(player, "animation"); animations != nullptr && animations->is_object()) {
			for (const auto& [key, value] : animations->items()) {
				const std::string path = asText(value);
				const auto* data = path.empty() ? nullptr : require(path, "animation");
				if (data == nullptr) continue;
				const uint32_t type = animationType(key);
				if (type == 0) {
					ParserLog::warn("Skipped animation with unknown slot '" + key + "'");
					continue;
				}
				AnimationFile file = parseAnimationFile(*data, path);
				file.type = type;
				file.key = key;
				m_model.animations.push_back(std::move(file));
			}
		}
		if (const json* controllers = member(player, "animation_controllers")) {
			for (const auto& path : textList(controllers)) {
				if (const auto* data = path.empty() ? nullptr : require(path, "controller")) {
					m_model.controllers.push_back(parseControllerFile(*data, path));
				}
			}
		}
	}

	void parseSubEntities(const json& section, std::vector<SubEntity>& target, const char* category) {
		std::vector<std::pair<std::string, const json*>> items;
		if (section.is_array()) {
			size_t index = 0;
			for (const auto& item : section) {
				if (item.is_object()) items.emplace_back(std::string(category) + "_" + std::to_string(index), &item);
				++index;
			}
		}
		else if (section.is_object()) {
			for (const auto& [key, item] : section.items()) {
				if (item.is_object()) items.emplace_back(key, &item);
			}
		}
		for (const auto& [identifier, item] : items) {
			SubEntity entity;
			if (const json* match = member(*item, "match")) {
				entity.ids = textList(match);
			}
			else {
				entity.ids.push_back(identifier);
			}
			const std::string modelPath = textOf(*item, "model");
			const auto* modelData = modelPath.empty() ? nullptr : require(modelPath, "model");
			const json* textureJson = member(*item, "texture");
			std::optional<Texture> texture = textureJson == nullptr ? std::nullopt : loadTexture(*textureJson, "base_texture");
			if (modelData == nullptr || !texture) {
				ParserLog::warn("Skipped " + std::string(category) + " '" + identifier + "' without model or texture");
				continue;
			}
			entity.geometry = parseGeometry(*modelData, modelPath, 3);
			entity.texture = std::move(*texture);
			const std::string animationPath = textOf(*item, "animation");
			if (const auto* data = animationPath.empty() ? nullptr : require(animationPath, "animation")) {
				entity.animation = parseAnimationFile(*data, animationPath);
				entity.animation->type = 3;
			}
			const std::string controllerPath = textOf(*item, "controller");
			if (const auto* data = controllerPath.empty() ? nullptr : require(controllerPath, "controller")) {
				entity.controller = parseControllerFile(*data, controllerPath);
			}
			target.push_back(std::move(entity));
		}
	}

	void parseLegacy() {
		const auto* mainData = find("main.json");
		const auto* armData = find("arm.json");
		if (mainData == nullptr || armData == nullptr) {
			throw std::runtime_error("Model folder has neither ysm.json nor main.json + arm.json");
		}
		if (const auto* info = find("info.json")) {
			const auto root = parseJson(*info, "info.json");
			parseSourceInfo(root);
			applyLegacyInfo(root, true);
			if (const auto* source = member(root, "_ysm")) {
				if (const auto* files = member(*source, "files")) {
					if (const auto* player = member(*files, "player")) parsePlayer(*player);
					if (const auto* arrow = member(*files, "arrow"))
						parseSubEntities(json{ { "arrow", *arrow } }, m_model.projectiles, "projectile");
					if (!m_model.textures.empty()) m_model.defaultTexture = m_model.textures.front().base.name;
					if (m_model.mainModel) {
						m_model.widthScale = m_model.mainModel->widthScale;
						m_model.heightScale = m_model.mainModel->heightScale;
					}
					return;
				}
			}
		}
		m_model.mainModel = parseGeometry(*mainData, "main.json", 1);
		m_model.armModel = parseGeometry(*armData, "arm.json", 2);
		for (const auto& [path, data] : m_files) {
			const std::string normalized = normalizePath(path);
			if (normalized.find('/') != std::string::npos || !foldCase(normalized).ends_with(".png") || foldCase(normalized) == "arrow.png") continue;
			Texture texture;
			texture.base = probeImage(fileStem(normalized), data, normalized);
			m_model.textures.push_back(std::move(texture));
		}
		if (m_model.textures.empty()) {
			throw std::runtime_error("Legacy model has no texture");
		}
		m_model.defaultTexture = m_model.textures.front().base.name;
		const auto* arrowModel = find("arrow.json");
		const auto* arrowTexture = find("arrow.png");
		const bool arrowEntity = arrowModel != nullptr && arrowTexture != nullptr;
		for (const auto& [rawPath, data] : m_files) {
			const std::string path = normalizePath(rawPath);
			const std::string folded = foldCase(path);
			if (path.find('/') != std::string::npos || !folded.ends_with(".animation.json")) continue;
			const std::string key = path.substr(0, path.size() - 15);
			const uint32_t type = animationType(foldCase(key));
			if (type == 0 || (type == 5 && arrowEntity)) {
				if (type == 0) ParserLog::warn("Skipped animation with unknown slot '" + key + "'");
				continue;
			}
			AnimationFile file = parseAnimationFile(data, path);
			file.type = type;
			file.key = foldCase(key);
			m_model.animations.push_back(std::move(file));
		}
		std::stable_sort(m_model.animations.begin(), m_model.animations.end(), [](const AnimationFile& a, const AnimationFile& b) { return a.type < b.type; });
		if (arrowEntity) {
			SubEntity arrow;
			arrow.ids.push_back("arrow");
			arrow.geometry = parseGeometry(*arrowModel, "arrow.json", 3);
			arrow.texture.base = probeImage("arrow", *arrowTexture, "arrow.png");
			if (const auto* data = find("arrow.animation.json")) {
				arrow.animation = parseAnimationFile(*data, "arrow.animation.json");
				arrow.animation->type = 5;
			}
			m_model.projectiles.push_back(std::move(arrow));
		}
	}

	void parseGlobalResources() {
		std::unordered_set<std::string> usedBackgrounds;
		const std::pair<const std::string*, const char*> guiImages[] = { { &m_model.guiForeground, "gui_foreground" }, { &m_model.guiBackground, "gui_background" } };
		for (const auto& [path, id] : guiImages) {
			if (path->empty()) continue;
			std::string resolved = *path;
			if (find(resolved) == nullptr) resolved = std::string("background/") + id + ".png";
			if (find(resolved) == nullptr) continue;
			m_model.backgrounds.push_back(loadImage(id, resolved, "background"));
			usedBackgrounds.insert(foldCase(normalizePath(resolved)));
		}
		for (const auto& [rawPath, data] : m_files) {
			const std::string path = normalizePath(rawPath);
			const std::string folded = foldCase(path);
			if (folded.starts_with("sounds/") || (folded.ends_with(".ogg") && path.find('/') == std::string::npos)) {
				const std::string name = folded.starts_with("sounds/") ? windowsSeparators(withoutExtension(path.substr(7))) : fileStem(path);
				m_model.sounds.push_back({ name, Digest::sha256Hex(data.data(), data.size()), &data });
			}
			else if (folded.starts_with("functions/") && folded.ends_with(".molang")) {
				m_model.functions.push_back({ windowsSeparators(withoutExtension(path.substr(10))), Digest::sha256Hex(data.data(), data.size()), &data });
			}
			else if (folded.starts_with("lang/") && folded.ends_with(".json")) {
				LanguageFile language;
				language.name = path.substr(5, path.size() - 10);
				language.hash = Digest::sha256Hex(data.data(), data.size());
				const json root = parseJson(data, path);
				if (root.is_object()) {
					for (const auto& [key, value] : root.items()) {
						if (value.is_primitive() && !value.is_null()) language.entries.emplace_back(key, asText(value));
					}
				}
				m_model.languages.push_back(std::move(language));
			}
			else if (folded.starts_with("background/") && !usedBackgrounds.contains(folded)) {
				m_model.backgrounds.push_back(probeImage(fileStem(path), data, path));
			}
		}
	}

	const ProjectFiles& m_files;
	std::unordered_map<std::string, const FileEntry*> m_exact;
	std::unordered_map<std::string, const FileEntry*> m_folded;
	Model m_model;
};

}

Model readProject(const ProjectFiles& files) {
	return FolderReader(files).read();
}

}
