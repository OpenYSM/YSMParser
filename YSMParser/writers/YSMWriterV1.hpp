#pragma once
#include "YSMWriter.hpp"
#include <string>

class YSMWriterV1 : public YSMWriter {
public:
	std::vector<uint8_t> write(const ProjectFiles& files) override;
protected:
	virtual uint32_t version() const;
	virtual void appendEntry(std::vector<uint8_t>& body, const std::string& name, const std::vector<uint8_t>& data, std::mt19937_64& random) const;

	template <typename Bytes>
	static void append(std::vector<uint8_t>& out, const Bytes& data) {
		out.insert(out.end(), data.begin(), data.end());
	}
	static void appendBE32(std::vector<uint8_t>& out, uint32_t value);
	static std::vector<uint8_t> randomBytes(std::mt19937_64& random, size_t count);
	static std::vector<uint8_t> compress(const std::vector<uint8_t>& data);
	static std::vector<uint8_t> encrypt(const std::vector<uint8_t>& key, const std::vector<uint8_t>& iv, std::vector<uint8_t> plain);
};
