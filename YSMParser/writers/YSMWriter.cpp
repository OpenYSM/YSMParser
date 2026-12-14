#include "YSMWriter.hpp"
#include "YSMWriterV1.hpp"
#include "YSMWriterV2.hpp"
#include "v3/YSMWriterV3.hpp"
#include <chrono>
#include <stdexcept>

std::mt19937_64 YSMWriter::makeRandom() {
	std::random_device device;
	const auto now = static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count());
	std::seed_seq seed{ device(), device(), device(), device(), static_cast<unsigned>(now), static_cast<unsigned>(now >> 32) };
	return std::mt19937_64(seed);
}

std::unique_ptr<YSMWriter> YSMWriterFactory::Create(OutputFormat format) {
	switch (format) {
	case OutputFormat::V1: return std::make_unique<YSMWriterV1>();
	case OutputFormat::V2: return std::make_unique<YSMWriterV2>();
	case OutputFormat::V3: return std::make_unique<YSMWriterV3>();
	default: throw std::invalid_argument("No writer for this output format");
	}
}

std::optional<OutputFormat> OutputFormats::parse(std::string_view name) {
	if (name == "blockbench") return OutputFormat::Blockbench;
	if (name == "v1") return OutputFormat::V1;
	if (name == "v2") return OutputFormat::V2;
	if (name == "v3") return OutputFormat::V3;
	return std::nullopt;
}

std::string_view OutputFormats::name(OutputFormat format) {
	switch (format) {
	case OutputFormat::V1: return "v1";
	case OutputFormat::V2: return "v2";
	case OutputFormat::V3: return "v3";
	default: return "blockbench";
	}
}

std::string_view OutputFormats::extension(OutputFormat format) {
	return format == OutputFormat::Blockbench ? "" : ".ysm";
}
