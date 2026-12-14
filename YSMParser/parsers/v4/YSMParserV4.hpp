#pragma once
#include "../YSMParser.hpp"
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include <json.hpp>

namespace Proto {
class Message;
}

class YSMParserV4 : public YSMParser {
public:
	YSMParserV4(std::unique_ptr<char[]> buffer, size_t size) : m_buffer(std::move(buffer)), m_size(size) {}
	~YSMParserV4() override = default;
	int getYSGPVersion() override { return 4; }
	std::vector<uint8_t> getDecryptedData() override;
	void parse() override;
	void saveToDirectory(std::string output_directory) override;
	ExportedFiles exportFiles() override;

	static bool isContainer(const char* data, size_t size);

private:
	struct Chunk {
		std::string type;
		std::string encoding;
		size_t offset = 0;
		size_t size = 0;
		int32_t decodeSize = 0;
		int32_t flags = 0;
	};

	void readContainer();
	const std::vector<uint8_t>& chunkData(const std::string& type);
	const std::vector<uint8_t>& blobData(uint32_t blobId);
	bool hasChunk(const std::string& type) const;

	std::string addFile(const std::string& relativePath, std::vector<uint8_t> data);
	std::string addJson(const std::string& relativePath, const nlohmann::ordered_json& json);
	std::string exportImage(const Proto::Message& image, const std::string& basePath);
	std::string exportNamedImage(const std::string& chunkType, const std::string& basePath);
	std::string writeImage(const std::vector<uint8_t>& data, std::string format, uint32_t width, uint32_t height, const std::string& basePath);

	nlohmann::ordered_json convertTarget(const Proto::Message& target, bool isPlayer, const std::string& slug);
	nlohmann::ordered_json convertGeometry(const Proto::Message& geo, const std::string& name);
	nlohmann::ordered_json convertAnimationFile(const Proto::Message& file);
	nlohmann::ordered_json convertControllerFile(const Proto::Message& file);
	nlohmann::ordered_json convertTextureSet(const Proto::Message& set, const std::string& basePath);
	nlohmann::ordered_json convertMetadata(const Proto::Message& metadata);
	nlohmann::ordered_json convertProperties(const Proto::Message& info, const Proto::Message& playerTarget);
	void convertCommonAssets(const Proto::Message& common);
	void convertLanguages(const Proto::Message& info);

	std::unique_ptr<char[]> m_buffer;
	size_t m_size;

	std::string m_summary;
	std::string m_version;
	std::string m_schema;
	std::map<int16_t, std::string> m_properties;
	std::vector<Chunk> m_chunks;
	std::map<std::string, size_t> m_chunkIndex;
	std::map<std::string, std::vector<uint8_t>> m_chunkCache;

	std::vector<std::pair<std::string, std::vector<uint8_t>>> m_files;
	std::set<std::string> m_usedPaths;
	std::set<std::string> m_warnings;
};
