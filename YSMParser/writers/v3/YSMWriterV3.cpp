#include "YSMWriterV3.hpp"
#include "BufferWriter.hpp"
#include "ProjectJson.hpp"
#include "ProjectReader.hpp"
#include "YSGPHeaderWriter.hpp"
#include "../../algorithms/CryptoAlgorithms.hpp"
#include <city.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <unordered_set>

namespace YSMV3 {
namespace {

void writeMolangValue(BufferWriter& out, const Molang& value) {
	if (value.isText) {
		out.byte(2);
		out.str(value.text);
	}
	else {
		out.byte(1);
		out.f32(value.number);
	}
}

void writeOptionalMolang(BufferWriter& out, const std::optional<Molang>& value) {
	if (!value) {
		out.varint(0);
		return;
	}
	out.varint(1);
	if (value->isText) {
		out.varint(2);
		out.str(value->text);
	}
	else {
		out.varint(1);
		out.f32(value->number);
	}
}

void writeAnimationFile(BufferWriter& out, const AnimationFile& file) {
	out.str(file.hash);
	out.varint(file.animations.size());
	for (const auto& animation : file.animations) {
		out.str(animation.name);
		out.f32(animation.ticks);
		out.varint(animation.loop);
		writeOptionalMolang(out, animation.startDelay);
		writeOptionalMolang(out, animation.loopDelay);
		writeOptionalMolang(out, animation.blendWeight);
		if (animation.overridePrevious) {
			out.varint(1);
			out.flag(*animation.overridePrevious);
		}
		else {
			out.varint(0);
		}
		out.varint(animation.bones.size());
		for (const auto& bone : animation.bones) {
			out.str(bone.name);
			for (const auto& channel : bone.channels) {
				out.varint(channel.size());
				for (const auto& frame : channel) {
					out.f32(frame.ticks);
					out.varint(frame.lerp);
					if (frame.hasPre) {
						for (const auto& value : frame.pre) writeMolangValue(out, value);
						out.varint(1);
						for (const auto& value : frame.post) writeMolangValue(out, value);
					}
					else {
						for (const auto& value : frame.post) writeMolangValue(out, value);
						out.varint(0);
					}
				}
			}
		}
		out.varint(animation.timeline.size());
		for (const auto& [ticks, events] : animation.timeline) {
			out.varint(events.size());
			for (const auto& event : events) out.str(event);
			out.f32(ticks);
		}
		out.varint(animation.sounds.size());
		for (const auto& [ticks, effect] : animation.sounds) {
			out.str(effect);
			out.f32(ticks);
		}
	}
}

void writeControllerBody(BufferWriter& out, const ControllerFile& file) {
	out.varint(file.controllers.size());
	for (const auto& controller : file.controllers) {
		out.str(controller.name);
		out.str(controller.initialState);
		out.varint(controller.states.size());
		for (const auto& state : controller.states) {
			out.str(state.name);
			out.varint(state.animations.size());
			for (const auto& [key, value] : state.animations) {
				out.str(key);
				out.str(value);
			}
			out.varint(state.transitions.size());
			for (const auto& [key, value] : state.transitions) {
				out.str(key);
				out.str(value);
			}
			out.varint(state.onEntry.size());
			for (const auto& item : state.onEntry) out.str(item);
			out.varint(state.onExit.size());
			for (const auto& item : state.onExit) out.str(item);
			if (state.blendValue) {
				out.varint(1);
				out.f32(*state.blendValue);
			}
			else {
				out.varint(0);
				out.varint(state.blendCurve.size());
				for (const auto& [time, value] : state.blendCurve) {
					out.f32(time);
					out.f32(value);
				}
			}
			out.flag(state.shortestPath);
			out.varint(state.sounds.size());
			for (const auto& sound : state.sounds) out.str(sound);
		}
	}
}

void writeImageBody(BufferWriter& out, const Image& image) {
	out.bytes(image.data);
	out.varint(image.width);
	out.varint(image.height);
	out.varint(image.format);
	out.varint(1);
}

void writeLayers(BufferWriter& out, const Texture& texture) {
	out.varint(texture.layers.size());
	for (const auto& [type, layer] : texture.layers) {
		out.varint(type);
		out.str(layer.hash);
		writeImageBody(out, layer);
	}
}

void writePairs(BufferWriter& out, const std::vector<std::pair<std::string, std::string>>& pairs);

void writeStrings(BufferWriter& out, const std::vector<std::string>& values) {
	out.varint(values.size());
	for (const auto& value : values) out.str(value);
}

void writeGeometry(BufferWriter& out, const Geometry& geometry) {
	out.str(geometry.hash);
	out.varint(geometry.bones.size());
	for (const auto& bone : geometry.bones) {
		out.str(bone.parent);
		out.varint(bone.cubes.size());
		for (const auto& cube : bone.cubes) {
			out.varint(cube.faces.size());
			for (const auto& face : cube.faces) {
				out.vec3(face.normal);
				for (int i = 0; i < 4; ++i) {
					out.vec3(face.positions[i]);
					out.f32(face.u[i]);
					out.f32(face.v[i]);
				}
			}
			for (const auto flag : cube.flags) out.varint(flag);
		}
		out.str(bone.name);
		for (const auto flag : bone.flags) out.varint(flag);
		out.vec3(bone.pivot);
		out.vec3(bone.rotation);
	}
	out.str(geometry.identifier);
	out.f32(geometry.textureHeight);
	out.f32(geometry.textureWidth);
	out.f32(geometry.boundsHeight);
	out.f32(geometry.boundsWidth);
	out.varint(geometry.boundsOffset.size());
	for (const float value : geometry.boundsOffset) out.f32(value);
	out.f32(geometry.heightScale);
	out.f32(geometry.widthScale);
	const auto& info = geometry.extraInfo;
	out.flag(info.is_object());
	if (info.is_object()) {
		out.str(textOf(info, "name"));
		out.str(textOf(info, "tips"));
		writeStrings(out, textList(member(info, "extra_animation_names")));
		writeStrings(out, textList(member(info, "authors")));
		out.str(textOf(info, "license"));
		out.flag(flagOf(info, "free", false));
	}
	writePairs(out, geometry.variables);
	writeStrings(out, geometry.initialize);
	writeStrings(out, geometry.preAnimation);
}

void writeSubEntity(BufferWriter& out, const SubEntity& entity) {
	out.flag(entity.animation.has_value());
	if (entity.animation) writeAnimationFile(out, *entity.animation);
	out.flag(entity.controller.has_value());
	if (entity.controller) {
		out.str(entity.controller->hash);
		writeControllerBody(out, *entity.controller);
	}
	out.str(entity.texture.base.hash);
	writeImageBody(out, entity.texture.base);
	writeLayers(out, entity.texture);
	writeGeometry(out, entity.geometry);
	out.varint(entity.ids.size());
	for (const auto& id : entity.ids) out.str(id);
}

void writePairs(BufferWriter& out, const std::vector<std::pair<std::string, std::string>>& pairs) {
	out.varint(pairs.size());
	for (const auto& [key, value] : pairs) {
		out.str(key);
		out.str(value);
	}
}

void writeYsmJson(BufferWriter& out, const Model& model) {
	out.str(model.folderHash);
	out.flag(model.hasMetadata);
	if (model.hasMetadata) {
		out.str(model.name);
		out.str(model.tips);
		out.str(model.licenseType);
		out.str(model.licenseDesc);
		out.varint(model.authors.size());
		for (const auto& author : model.authors) {
			out.str(author.name);
			out.str(author.role);
			writePairs(out, author.contacts);
			out.str(author.comment);
		}
		writePairs(out, model.links);
	}
	out.f32(model.heightScale);
	out.f32(model.widthScale);
	writePairs(out, model.extraAnimations);

	out.varint(model.buttons.size());
	for (const auto& button : model.buttons) {
		out.str(textOf(button, "id"));
		out.str(textOf(button, "name"));
		out.str(textOf(button, "sound"));
		const json* forms = member(button, "config_forms");
		const size_t formCount = forms != nullptr && forms->is_array() ? forms->size() : 0;
		out.varint(formCount);
		for (size_t i = 0; i < formCount; ++i) {
			const json& form = (*forms)[i];
			out.str(textOf(form, "type"));
			out.str(textOf(form, "title"));
			out.str(textOf(form, "description"));
			out.str(textOf(form, "value"));
			out.f32(static_cast<float>(numberOf(form, "step", 1.0)));
			out.f32(static_cast<float>(numberOf(form, "min", 0.0)));
			out.f32(static_cast<float>(numberOf(form, "max", 100.0)));
			writePairs(out, textPairs(member(form, "labels")));
		}
	}
	out.varint(model.classify.size());
	for (const auto& group : model.classify) {
		out.str(textOf(group, "id"));
		writePairs(out, textPairs(member(group, "extra_animation")));
	}

	out.str(model.defaultTexture);
	out.str(model.previewAnimation);
	out.flag(model.free);
	out.flag(model.renderLayersFirst);
	out.flag(model.allCutout);
	out.flag(model.disablePreviewRotation);
	out.flag(model.guiNoLighting);
	out.flag(model.mergeMultilineExpr);
	out.str(model.guiForeground);
	out.str(model.guiBackground);

	std::vector<const Image*> avatars;
	std::unordered_set<std::string> names;
	for (const auto& author : model.authors) {
		if (author.avatar && names.insert(author.name).second) avatars.push_back(&*author.avatar);
	}
	for (const auto& avatar : model.extraAvatars) {
		if (names.insert(avatar.name).second) avatars.push_back(&avatar);
	}
	out.varint(avatars.size());
	for (const auto* avatar : avatars) {
		out.str(avatar->name);
		writeImageBody(out, *avatar);
	}
	out.varint(model.backgrounds.size());
	for (const auto& background : model.backgrounds) {
		out.str(background.name);
		writeImageBody(out, background);
	}
}

std::vector<uint8_t> serialize(const Model& model, const std::string& rand, uint64_t time) {
	BufferWriter out;
	out.u32(kFormat);
	out.varint(model.sounds.size());
	for (const auto& sound : model.sounds) {
		out.str(sound.name);
		out.str(sound.hash);
		out.bytes(*sound.data);
	}
	out.varint(model.functions.size());
	for (const auto& function : model.functions) {
		out.str(function.name);
		out.str(function.hash);
		out.bytes(*function.data);
	}
	out.varint(model.languages.size());
	for (const auto& language : model.languages) {
		out.str(language.name);
		out.str(language.hash);
		writePairs(out, language.entries);
	}
	out.varint(model.vehicles.size());
	for (const auto& vehicle : model.vehicles) writeSubEntity(out, vehicle);
	out.varint(model.projectiles.size());
	for (const auto& projectile : model.projectiles) writeSubEntity(out, projectile);

	out.varint(1);
	out.varint(model.animations.size());
	for (const auto& animation : model.animations) {
		out.varint(animation.type);
		writeAnimationFile(out, animation);
	}
	out.varint(model.controllers.size());
	for (const auto& controller : model.controllers) {
		out.str(controller.name);
		out.str(controller.hash);
		writeControllerBody(out, controller);
	}
	out.varint(model.textures.size());
	for (const auto& texture : model.textures) {
		out.str(texture.base.name);
		out.str(texture.base.hash);
		writeImageBody(out, texture.base);
		writeLayers(out, texture);
	}
	std::vector<const Geometry*> geometries;
	if (model.mainModel) geometries.push_back(&*model.mainModel);
	if (model.armModel) geometries.push_back(&*model.armModel);
	out.varint(geometries.size());
	for (const auto* geometry : geometries) {
		out.varint(geometry->type);
		writeGeometry(out, *geometry);
	}
	writeYsmJson(out, model);

	out.varint(model.originVersion);
	out.flag(true);
	out.str(rand);
	out.varint(time);
	out.str(textOf(model.exportInfo, "extra"));
	out.str(model.orderInfo);
	return std::move(out.data());
}

}
}

std::vector<uint8_t> YSMWriterV3::write(const ProjectFiles& files) {
	using namespace YSMV3;
	const Model model = readProject(files);
	if (!model.mainModel || !model.armModel) {
		throw std::runtime_error("Model needs both a main and an arm geometry");
	}
	if (model.textures.empty()) {
		throw std::runtime_error("Model has no player texture");
	}

	auto rng = makeRandom();
	const uint64_t randValue = rng();
	char randText[17];
	std::snprintf(randText, sizeof(randText), "%016llx", static_cast<unsigned long long>(randValue));
	const std::string rand = textOf(model.exportInfo, "random", randText);
	const auto* timestamp = member(model.exportInfo, "timestamp");
	const uint64_t time = timestamp && timestamp->is_number_unsigned() ? timestamp->get<uint64_t>() :
		static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());

	const std::vector<uint8_t> plain = serialize(model, rand, time);
	const std::vector<uint8_t> compressed = CryptoUtils::CompressZstd(plain, 9);

	std::array<uint8_t, 32> key{};
	std::array<uint8_t, 24> iv{};
	for (auto& byte : key) byte = static_cast<uint8_t>(rng());
	for (auto& byte : iv) byte = static_cast<uint8_t>(rng());
	const uint32_t padding = 16 + static_cast<uint32_t>(rng() % 112);
	const uint32_t word = (padding & 0x3FF) | (static_cast<uint32_t>(rng() % 64) << 10);
	std::vector<uint8_t> payload;
	payload.reserve(2 + padding + compressed.size());
	payload.push_back(static_cast<uint8_t>(word));
	payload.push_back(static_cast<uint8_t>(word >> 8));
	for (uint32_t i = 0; i < padding; ++i) payload.push_back(static_cast<uint8_t>(rng()));
	payload.insert(payload.end(), compressed.begin(), compressed.end());

	const std::vector<uint8_t> masked = CryptoUtils::MT19937Xor_Decrypt(payload, key.data(), iv.data());
	const std::vector<uint8_t> encrypted = CryptoUtils::ModifiedChaChaEncrypt(masked, key.data(), iv.data(), SEED_RES_VERIFICATION);

	const std::string header = buildHeader(model, rand, time);
	std::vector<uint8_t> out;
	out.reserve(header.size() + 1 + 4 + encrypted.size() + 64);
	out.insert(out.end(), header.begin(), header.end());
	out.push_back(0);
	out.push_back(3);
	out.push_back(0);
	out.push_back(0);
	out.push_back(0);
	out.insert(out.end(), encrypted.begin(), encrypted.end());
	out.insert(out.end(), key.begin(), key.end());
	out.insert(out.end(), iv.begin(), iv.end());
	const uint64_t hash = CityHash64WithSeed(reinterpret_cast<const char*>(out.data()), out.size(), SEED_FILE_VERIFICATION);
	for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(hash >> (i * 8)));
	return out;
}
