#include "ProjectFolder.hpp"
#include "../parsers/YSMParser.hpp"
#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace fs = std::filesystem;

namespace ProjectFolder {

bool detect(const fs::path& directory) {
	std::error_code ec;
	if (!fs::is_directory(directory, ec)) {
		return false;
	}
	if (fs::is_regular_file(directory / "ysm.json", ec)) {
		return true;
	}
	return fs::is_regular_file(directory / "main.json", ec) && fs::is_regular_file(directory / "arm.json", ec);
}

ProjectFiles load(const fs::path& directory) {
	ProjectFiles files;
	for (const auto& entry : fs::recursive_directory_iterator(directory)) {
		if (!entry.is_regular_file()) {
			continue;
		}
		const auto generic = entry.path().lexically_relative(directory).generic_u8string();
		std::string relative(generic.begin(), generic.end());
		if (relative.starts_with("_debug")) {
			continue;
		}
		std::ifstream input(entry.path(), std::ios::binary);
		if (!input.is_open()) {
			throw std::runtime_error("Failed to read " + PathUtils::path_to_utf8(entry.path()));
		}
		std::vector<uint8_t> data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
		files.emplace_back(std::move(relative), std::move(data));
	}
	std::sort(files.begin(), files.end(), [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
	return files;
}

void save(const ProjectFiles& files, const fs::path& directory) {
	for (const auto& [relative, data] : files) {
		const fs::path path = directory / PathUtils::utf8_to_path(relative);
		if (path.has_parent_path()) {
			fs::create_directories(path.parent_path());
		}
		std::ofstream output(path, std::ios::binary);
		if (!output.is_open()) {
			throw std::runtime_error("Failed to write " + PathUtils::path_to_utf8(path));
		}
		output.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
	}
}

}
