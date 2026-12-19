#pragma once
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <json.hpp>

namespace YSMV3 {

using json = nlohmann::ordered_json;
inline constexpr uint32_t kFormat = 32;

struct Molang {
	bool isText = false;
	float number = 0.0f;
	std::string text;
};

using Molang3 = std::array<Molang, 3>;

struct Keyframe {
	float ticks = 0.0f;
	uint32_t lerp = 0;
	bool hasPre = false;
	Molang3 pre;
	Molang3 post;
};

struct BoneAnimation {
	std::string name;
	std::array<std::vector<Keyframe>, 3> channels;
};

struct Animation {
	std::string name;
	float ticks = std::numeric_limits<float>::infinity();
	uint32_t loop = 2;
	std::optional<Molang> startDelay;
	std::optional<Molang> loopDelay;
	std::optional<Molang> blendWeight;
	std::optional<bool> overridePrevious;
	std::vector<BoneAnimation> bones;
	std::vector<std::pair<float, std::vector<std::string>>> timeline;
	std::vector<std::pair<float, std::string>> sounds;
};

struct AnimationFile {
	uint32_t type = 0;
	std::string key;
	std::string hash;
	std::vector<Animation> animations;
};

struct ControllerState {
	std::string name;
	std::vector<std::pair<std::string, std::string>> animations;
	std::vector<std::pair<std::string, std::string>> transitions;
	std::vector<std::string> onEntry;
	std::vector<std::string> onExit;
	std::optional<float> blendValue;
	std::vector<std::pair<float, float>> blendCurve;
	bool shortestPath = false;
	std::vector<std::string> sounds;
};

struct Controller {
	std::string name;
	std::string initialState;
	std::vector<ControllerState> states;
};

struct ControllerFile {
	std::string name;
	std::string hash;
	std::vector<Controller> controllers;
};

struct Image {
	std::string name;
	std::string hash;
	std::vector<uint8_t> data;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t format = 0;
};

struct Texture {
	Image base;
	std::vector<std::pair<uint32_t, Image>> layers;
};

struct Face {
	std::array<float, 3> normal{};
	std::array<std::array<float, 3>, 4> positions{};
	std::array<float, 4> u{};
	std::array<float, 4> v{};
};

struct Cube {
	std::vector<Face> faces;
	std::array<uint32_t, 3> flags{};
};

struct Bone {
	std::string name;
	std::string parent;
	std::array<uint32_t, 5> flags{};
	std::array<float, 3> pivot{};
	std::array<float, 3> rotation{};
	std::vector<Cube> cubes;
};

struct Geometry {
	uint32_t type = 0;
	std::string hash;
	std::string identifier;
	float textureWidth = 64.0f;
	float textureHeight = 64.0f;
	float boundsWidth = 0.0f;
	float boundsHeight = 0.0f;
	std::vector<float> boundsOffset;
	float heightScale = 0.7f, widthScale = 0.7f;
	json extraInfo;
	std::vector<std::pair<std::string, std::string>> variables;
	std::vector<std::string> initialize, preAnimation;
	std::vector<Bone> bones;
};

struct SubEntity {
	std::vector<std::string> ids;
	std::optional<AnimationFile> animation;
	std::optional<ControllerFile> controller;
	Texture texture;
	Geometry geometry;
};

struct DataFile {
	std::string name;
	std::string hash;
	const std::vector<uint8_t>* data = nullptr;
};

struct LanguageFile {
	std::string name;
	std::string hash;
	std::vector<std::pair<std::string, std::string>> entries;
};

struct Author {
	std::string name;
	std::string role;
	std::string comment;
	std::vector<std::pair<std::string, std::string>> contacts;
	std::optional<Image> avatar;
};

struct Model {
	std::vector<DataFile> sounds;
	std::vector<DataFile> functions;
	std::vector<LanguageFile> languages;
	std::vector<SubEntity> vehicles;
	std::vector<SubEntity> projectiles;
	std::vector<AnimationFile> animations;
	std::vector<ControllerFile> controllers;
	std::vector<Texture> textures;
	std::optional<Geometry> mainModel;
	std::optional<Geometry> armModel;
	std::string folderHash;
	uint32_t originVersion = kFormat;
	std::string orderInfo;
	json exportInfo;
	bool hasMetadata = true;
	std::string name;
	std::string tips;
	std::string licenseType;
	std::string licenseDesc;
	std::vector<Author> authors;
	std::vector<Image> extraAvatars;
	std::vector<std::pair<std::string, std::string>> links;
	float widthScale = 0.7f;
	float heightScale = 0.7f;
	std::vector<std::pair<std::string, std::string>> extraAnimations;
	json buttons = json::array();
	json classify = json::array();
	std::string defaultTexture;
	std::string previewAnimation;
	bool free = false;
	bool renderLayersFirst = false;
	bool allCutout = false;
	bool disablePreviewRotation = false;
	bool guiNoLighting = false;
	bool mergeMultilineExpr = false;
	std::string guiForeground;
	std::string guiBackground;
	std::vector<Image> backgrounds;
};

}
