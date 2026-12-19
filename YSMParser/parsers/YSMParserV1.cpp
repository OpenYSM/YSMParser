#include "YSMParserV1.hpp"
#include <stdexcept>
#include "../algorithms/Digest.hpp"
#include <zlib.h>
#include "exceptions/ParserException.hpp"
#include <AES.h>
#include <string.h>
#include <cstdint>
#include <string>
#include <vector>
#include "YSMParser.hpp"
#include <utility>
#include <filesystem>
#include <fstream>

// ==========================================
// 辅助函数：密码学与压缩操作
// ==========================================

// AES-CBC 解密
static std::vector<uint8_t> aesDecrypt(const std::vector<uint8_t>& key, const std::vector<uint8_t>& iv, const std::vector<uint8_t>& data) {
    AES aes(AESKeyLength::AES_128);
    auto c = aes.DecryptCBC(data, key, iv);
    return c;
}

// Zlib 解压
static std::vector<uint8_t> zlibDecompress(const std::vector<uint8_t>& compressedData) {
    std::vector<uint8_t> decompressed(compressedData.size() * 4); // 预估解压大小
    unsigned long decompressedLen = decompressed.size();

    while (true) {
        int res = uncompress(decompressed.data(), &decompressedLen, compressedData.data(), compressedData.size());
        if (res == Z_BUF_ERROR) {
            decompressed.resize(decompressed.size() * 2);
            decompressedLen = decompressed.size();
        }
        else if (res == Z_OK) {
            decompressed.resize(decompressedLen);
            break;
        }
        else {
            throw std::runtime_error("Zlib decompression failed");
        }
    }
    return decompressed;
}

// ==========================================
// 类方法实现
// ==========================================

std::vector<uint8_t> YSMParserV1::getDecryptedData() {
    return m_decryptedData;
}

YSMParser::ExportedFiles YSMParserV1::exportFiles()
{
    return ExportedFiles(m_resources.begin(), m_resources.end());
}

void YSMParserV1::saveToDirectory(std::string output_directory)
{
    namespace fs = std::filesystem;

    // 1. 确保输出目录存在
    fs::path dirPath = PathUtils::utf8_to_path(output_directory);
    if (!fs::exists(dirPath)) {
        fs::create_directories(dirPath);
    }

    // 2. 遍历资源 map
    // pair.first 是文件名 (std::string)
    // pair.second 是文件数据 (std::vector<uint8_t>)
    for (const auto& [filename, data] : m_resources) {

        // 拼接完整的输出路径 (例如: output_directory/image.png)
        fs::path filePath = dirPath / PathUtils::utf8_to_path(filename);
        
        // 需确保资源的父级目录也被创建
        if (filePath.has_parent_path() && !fs::exists(filePath.parent_path())) {
            fs::create_directories(filePath.parent_path());
        }

        // 3. 以二进制模式打开文件流
        std::ofstream outFile(filePath, std::ios::out | std::ios::binary);

        if (outFile.is_open()) {
            // 4. 将 vector 数据写入文件
            // data.data() 返回指向内存起始位置的指针
            // data.size() 返回字节数
            outFile.write(reinterpret_cast<const char*>(data.data()), data.size());
            outFile.close();
        }
        else {
            ParserLog::warn("Failed to open file for writing: " + PathUtils::path_to_utf8(filePath));
        }
    }
}

void YSMParserV1::parse() {
    using namespace MemoryUtils;
    if (!m_buffer || m_size < 24) throw ParserInvalidFileFormatException();
    char* ip = m_buffer.get();
    if (std::memcmp(ip, "YSGP", 4) != 0 || MemoryUtils::readBE<uint32_t>(ip, 4) != 1)
        throw ParserUnSupportVersionException();
    const auto digest = Digest::md5(ip + 24, m_size - 24);
    if (std::memcmp(ip + 8, digest.data(), digest.size()) != 0) throw ParserCorruptedDataException();
    size_t offset = 24;
    auto require = [&](size_t length) {
        if (length > m_size - offset) throw ParserIndexOutOfBoundException();
    };
    m_resources.clear();
    while (offset < m_size)
    {
        require(4);
        uint32_t strSize = readBE<uint32_t>(ip + offset, 0);
        offset += sizeof(uint32_t);

        require(strSize);
        std::string fileName = readStr(ip, offset, strSize);
        offset += strSize;

        require(20);
        uint32_t dataLen = readBE<uint32_t>(ip + offset, 0);
        offset += sizeof(uint32_t);

        std::vector<uint8_t> aesKey(m_buffer.get() + offset, ip + offset + 16);
        offset += 16;

        require(16);
        std::vector<uint8_t> ivBytes(m_buffer.get() + offset, m_buffer.get() + offset + 16);
        offset += 16;

        if (!dataLen || dataLen % 16) throw ParserInvalidFileFormatException();
        require(dataLen);
        std::vector<uint8_t> encryptedData(m_buffer.get() + offset, m_buffer.get() + offset + dataLen);
        offset += dataLen;

        auto decrypted = aesDecrypt(aesKey, ivBytes, encryptedData);
        auto decompressed = zlibDecompress(decrypted);
        if (!m_resources.emplace(fileName, std::move(decompressed)).second)
            throw std::runtime_error("Duplicate resource: " + fileName);
    }
}
