#pragma once
#include "../YSMParser.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <json.hpp>

struct BufferReader;
class YSMParserV3 : public YSMParser {
	friend void testServerDecrypt();
public:
	YSMParserV3(std::unique_ptr<char[]> buffer, size_t size) : m_size(size), m_buffer(std::move(buffer)) {}
	~YSMParserV3() = default;
	int getYSGPVersion() override { return 3; }
	std::vector<uint8_t> getDecryptedData() override;
	void parse() override;
	void saveToDirectory(std::string output_directory) override;
	ExportedFiles exportFiles() override;
private:
	using Json = nlohmann::ordered_json;
	using Bytes = std::vector<uint8_t>;
	struct Asset {
		std::string name;
		Bytes data;
		std::string hash;
	};
	struct Image : Asset {
		uint32_t width = 0, height = 0, encoding = 1, frames = 1;
	};
	struct Texture {
		Image uv;
		std::optional<Image> normal, specular;
	};
	struct Replacement {
		std::string key;
		std::vector<std::string> match;
		std::optional<Asset> model, animation, controller;
		std::optional<Texture> texture;
	};
	struct Project {
		bool hasPlayer = false;
		std::vector<Asset> models, animations, controllers, sounds, functions, languages;
		std::vector<Texture> textures;
		std::vector<Image> avatars, backgrounds;
		Replacement arrow;
		std::vector<Replacement> projectiles, vehicles;
		Json manifest, legacyInfo;
		std::string hash, orderInfo;
		uint32_t originVersion = 0;
		Json exportInfo;
	};

	void deserialize(const uint8_t* bufferData, size_t size);
	void deserializeLegacy(BufferReader& reader);
	void deserializeModern(BufferReader& reader);
	void parseCommonAssets(BufferReader& reader);
	void parseImages(BufferReader& reader, std::vector<Image>& images);
	Image parseImage(BufferReader& reader, bool withHash);
	Texture parseTexture(BufferReader& reader, std::string name);
	Asset parseAsset(BufferReader& reader, std::string name, Bytes (YSMParserV3::*body)(BufferReader&));
	Bytes ParseModels(BufferReader& reader);
	Bytes ParseAnimations(BufferReader& reader);
	Bytes ParseAnimationControllers(BufferReader& reader);
	Json ParseLegacyYSMInfo(BufferReader& reader);
	void ParseYSMJson(BufferReader& reader);
	void buildProject();

	size_t m_size;
	std::unique_ptr<char[]> m_buffer;
	std::array<uint8_t, 32> m_key;
	std::array<uint8_t, 24> m_iv;
	uint64_t m_fileHash = 0;
	Bytes m_binaryData, m_decrypted, m_decompressed;
	uint32_t m_format = 0;
	Project m_project;
	ExportedFiles m_files;
};
