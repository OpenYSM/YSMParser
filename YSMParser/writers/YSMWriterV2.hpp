#pragma once
#include "YSMWriterV1.hpp"

class YSMWriterV2 : public YSMWriterV1 {
protected:
	uint32_t version() const override;
	void appendEntry(std::vector<uint8_t>& body, const std::string& name, const std::vector<uint8_t>& data, std::mt19937_64& random) const override;
};
