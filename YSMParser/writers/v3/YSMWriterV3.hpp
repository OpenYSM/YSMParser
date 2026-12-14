#pragma once
#include "../YSMWriter.hpp"

class YSMWriterV3 : public YSMWriter {
public:
	std::vector<uint8_t> write(const ProjectFiles& files) override;
};
