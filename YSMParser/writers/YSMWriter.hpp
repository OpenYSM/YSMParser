#pragma once
#include "ProjectFolder.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <string_view>
#include <vector>

enum class OutputFormat {
	Blockbench,
	V1,
	V2,
	V3
};

class YSMWriter {
public:
	YSMWriter() = default;
	YSMWriter(const YSMWriter&) = delete;
	YSMWriter& operator=(const YSMWriter&) = delete;
	virtual ~YSMWriter() = default;
	virtual std::vector<uint8_t> write(const ProjectFiles& files) = 0;
protected:
	static std::mt19937_64 makeRandom();
};

namespace YSMWriterFactory {
	std::unique_ptr<YSMWriter> Create(OutputFormat format);
}

namespace OutputFormats {
	std::optional<OutputFormat> parse(std::string_view name);
	std::string_view name(OutputFormat format);
	std::string_view extension(OutputFormat format);
}
