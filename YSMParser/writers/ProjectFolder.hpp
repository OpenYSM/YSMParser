#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

using ProjectFiles = std::vector<std::pair<std::string, std::vector<uint8_t>>>;

namespace ProjectFolder {
	bool detect(const std::filesystem::path& directory);
	ProjectFiles load(const std::filesystem::path& directory);
	void save(const ProjectFiles& files, const std::filesystem::path& directory);
}
