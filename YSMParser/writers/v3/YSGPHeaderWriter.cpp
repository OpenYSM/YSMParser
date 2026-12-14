#include "YSGPHeaderWriter.hpp"
#include <iterator>
#include <string_view>

namespace YSMV3 {
namespace {

std::string stripFormatting(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (size_t i = 0; i < text.size();) {
		if (i + 1 < text.size() && static_cast<unsigned char>(text[i]) == 0xC2 && static_cast<unsigned char>(text[i + 1]) == 0xA7) {
			i += 2;
			if (i < text.size()) {
				const auto lead = static_cast<unsigned char>(text[i]);
				const size_t width = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 1;
				i += std::min(width, text.size() - i);
			}
			continue;
		}
		out.push_back(text[i++]);
	}
	return out;
}

std::string animationHeaderKey(uint32_t type) {
	static const char* const kNames[] = { "unknown", "main", "arm", "extra", "tac", "arrow", "carryon", "parcool", "swem", "slashblade", "tlm", "fp_arm", "immersive_melodies", "irons_spell_books" };
	return type < std::size(kNames) ? kNames[type] : "unknown";
}

}

std::string buildHeader(const Model& model, const std::string& rand, uint64_t time) {
	std::string h;
	const auto line = [&](std::string_view text) {
		h += text;
		h += "\r\n";
	};
	h += "\xEF\xBB\xBFYSGP\r\n\r\n";
	line("----------------------- [ Metadata ] -----------------------");
	line("");
	if (const std::string name = stripFormatting(model.name); !name.empty()) line("<name> " + name);
	for (const auto& author : model.authors) {
		const std::string name = stripFormatting(author.name);
		const std::string role = stripFormatting(author.role);
		const std::string comment = stripFormatting(author.comment);
		if (author.contacts.empty() && comment.empty()) {
			line("<author> " + (role.empty() ? name : role + ": " + name));
			continue;
		}
		line("<author> ");
		line("    <name> " + name);
		if (!role.empty()) line("    <role> " + role);
		for (const auto& [key, value] : author.contacts) line("    <contact-" + key + "> " + value);
		if (!comment.empty()) line("    <comment> " + comment);
	}
	const std::string licenseType = stripFormatting(model.licenseType);
	const std::string licenseDesc = stripFormatting(model.licenseDesc);
	if (!licenseType.empty() || !licenseDesc.empty()) {
		line("<license> " + licenseType);
		size_t start = 0;
		while (!licenseDesc.empty() && start <= licenseDesc.size()) {
			const size_t end = licenseDesc.find('\n', start);
			line("|    " + licenseDesc.substr(start, end == std::string::npos ? std::string::npos : end - start));
			if (end == std::string::npos) break;
			start = end + 1;
		}
	}
	for (const auto& [key, value] : model.links) line("<link-" + key + "> " + value);
	line(std::string("<free> ") + (model.free ? "true" : "false"));
	line("<hash> " + model.folderHash);
	line("");
	if (const std::string tips = stripFormatting(model.tips); !tips.empty()) {
		line("------------------------- [ Tips ] -------------------------");
		line("");
		line(tips);
		line("");
	}
	line("------------------------ [ Export ] ------------------------");
	line("");
	line("<rand> " + rand);
	line("<time> " + std::to_string(time));
	line("");
	line("-------------------- [ Source SHA-256 ] --------------------");
	line("");
	line("<player-model> ");
	if (model.mainModel) line("    <model-main> " + model.mainModel->hash);
	if (model.armModel) line("    <model-arm> " + model.armModel->hash);
	line("");
	for (const auto& animation : model.animations) line("    <animation-" + animationHeaderKey(animation.type) + "> " + animation.hash);
	line("");
	for (const auto& controller : model.controllers) line("    <animation-controller> " + controller.name + " " + controller.hash);
	line("");
	for (const auto& texture : model.textures) {
		line("    <texture> " + texture.base.name + " " + texture.base.hash);
		for (const auto& [type, layer] : texture.layers) {
			line("    <texture> " + texture.base.name + (type == 1 ? "/normal " : "/specular ") + layer.hash);
		}
	}
	line("");
	const auto writeEntities = [&](const std::vector<SubEntity>& entities, const char* tag) {
		for (const auto& entity : entities) {
			for (const auto& id : entity.ids) {
				line(std::string("<") + tag + "> " + id);
				line("    <model> " + entity.geometry.hash);
				if (entity.animation) line("    <animation> " + entity.animation->hash);
				if (entity.controller) line("    <controller> " + entity.controller->hash);
				line("    <texture> " + entity.texture.base.hash);
				line("");
			}
		}
	};
	writeEntities(model.projectiles, "projectile-model");
	writeEntities(model.vehicles, "vehicle-model");
	for (const auto& sound : model.sounds) line("<sound> " + sound.name + " " + sound.hash);
	line("");
	for (const auto& function : model.functions) line("<function> " + function.name + " " + function.hash);
	line("");
	for (const auto& language : model.languages) line("<language> " + language.name + " " + language.hash);
	line("");
	line("-------------------- [ Codec Version ] --------------------");
	line("");
	line("<format> " + std::to_string(kFormat));
	line("<crypto> 3");
	line("");
	line("------------------------------------------------------------");
	line("");
	return h;
}

}
