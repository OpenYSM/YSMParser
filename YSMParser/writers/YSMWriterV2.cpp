#include "YSMWriterV2.hpp"
#include "../algorithms/Digest.hpp"
#include <base64.h>
#include <algorithm>

namespace {

class JavaRandom {
public:
	explicit JavaRandom(uint64_t seed) : m_seed((seed ^ kMultiplier) & kMask) {}

	std::vector<uint8_t> bytes(size_t count) {
		std::vector<uint8_t> out(count);
		for (size_t i = 0; i < count;) {
			int32_t value = next();
			for (size_t n = std::min<size_t>(count - i, 4); n-- > 0; value >>= 8) {
				out[i++] = static_cast<uint8_t>(value);
			}
		}
		return out;
	}

private:
	int32_t next() {
		m_seed = (m_seed * kMultiplier + 0xB) & kMask;
		return static_cast<int32_t>(m_seed >> 16);
	}

	static constexpr uint64_t kMultiplier = 0x5DEECE66DULL;
	static constexpr uint64_t kMask = (1ULL << 48) - 1;
	uint64_t m_seed;
};

}

uint32_t YSMWriterV2::version() const {
	return 2;
}

void YSMWriterV2::appendEntry(std::vector<uint8_t>& body, const std::string& name, const std::vector<uint8_t>& data, std::mt19937_64& random) const {
	const auto key = randomBytes(random, 16);
	const auto iv = randomBytes(random, 16);
	const auto encrypted = encrypt(key, iv, compress(data));
	const auto digest = Digest::md5(encrypted.data(), encrypted.size());
	uint64_t seed = 0;
	for (size_t i = 8; i < 16; ++i) {
		seed = (seed << 8) | digest[i];
	}
	const auto sealedKey = encrypt(JavaRandom(seed).bytes(16), iv, key);
	const std::string encodedName = base64_encode(reinterpret_cast<const unsigned char*>(name.data()), name.size());
	appendBE32(body, static_cast<uint32_t>(encodedName.size()));
	append(body, encodedName);
	appendBE32(body, static_cast<uint32_t>(encrypted.size()));
	appendBE32(body, static_cast<uint32_t>(sealedKey.size()));
	append(body, sealedKey);
	append(body, iv);
	append(body, encrypted);
}
