#include "YSMWriterV1.hpp"
#include "../algorithms/Digest.hpp"
#include <AES.h>
#include <zlib.h>
#include <stdexcept>

std::vector<uint8_t> YSMWriterV1::write(const ProjectFiles& files) {
	auto random = makeRandom();
	std::vector<uint8_t> body;
	for (const auto& [name, data] : files) {
		appendEntry(body, name, data, random);
	}
	std::vector<uint8_t> out{ 'Y', 'S', 'G', 'P' };
	appendBE32(out, version());
	append(out, Digest::md5(body.data(), body.size()));
	append(out, body);
	return out;
}

uint32_t YSMWriterV1::version() const {
	return 1;
}

void YSMWriterV1::appendEntry(std::vector<uint8_t>& body, const std::string& name, const std::vector<uint8_t>& data, std::mt19937_64& random) const {
	const auto key = randomBytes(random, 16);
	const auto iv = randomBytes(random, 16);
	const auto encrypted = encrypt(key, iv, compress(data));
	appendBE32(body, static_cast<uint32_t>(name.size()));
	append(body, name);
	appendBE32(body, static_cast<uint32_t>(encrypted.size()));
	append(body, key);
	append(body, iv);
	append(body, encrypted);
}

void YSMWriterV1::appendBE32(std::vector<uint8_t>& out, uint32_t value) {
	out.push_back(static_cast<uint8_t>(value >> 24));
	out.push_back(static_cast<uint8_t>(value >> 16));
	out.push_back(static_cast<uint8_t>(value >> 8));
	out.push_back(static_cast<uint8_t>(value));
}

std::vector<uint8_t> YSMWriterV1::randomBytes(std::mt19937_64& random, size_t count) {
	std::vector<uint8_t> out(count);
	for (auto& byte : out) {
		byte = static_cast<uint8_t>(random());
	}
	return out;
}

std::vector<uint8_t> YSMWriterV1::compress(const std::vector<uint8_t>& data) {
	uLongf size = compressBound(static_cast<uLong>(data.size()));
	std::vector<uint8_t> out(size);
	if (compress2(out.data(), &size, data.data(), static_cast<uLong>(data.size()), Z_BEST_COMPRESSION) != Z_OK) {
		throw std::runtime_error("zlib compression failed");
	}
	out.resize(size);
	return out;
}

std::vector<uint8_t> YSMWriterV1::encrypt(const std::vector<uint8_t>& key, const std::vector<uint8_t>& iv, std::vector<uint8_t> plain) {
	const size_t padding = 16 - plain.size() % 16;
	plain.insert(plain.end(), padding, static_cast<uint8_t>(padding));
	AES aes(AESKeyLength::AES_128);
	return aes.EncryptCBC(plain, key, iv);
}
