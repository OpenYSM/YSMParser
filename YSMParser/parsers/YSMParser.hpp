#pragma once
#include <string>
#include <memory>
#include <vector>
#include <filesystem>
#include <cstdio>
#include <functional>
#include <iostream>
#include <ostream>
#include <streambuf>
#include <string_view>
#include <utility>

namespace ParserLog {
	inline thread_local std::vector<std::string>* sink = nullptr;
	inline thread_local std::vector<std::string>* notes = nullptr;
	inline thread_local bool tracing = false;
	inline thread_local std::function<void(std::string_view)>* trace_sink = nullptr;

	class TraceBuffer : public std::streambuf {
	protected:
		int_type overflow(int_type ch) override {
			if (!traits_type::eq_int_type(ch, traits_type::eof()) && trace_sink != nullptr) {
				const char value = traits_type::to_char_type(ch);
				(*trace_sink)(std::string_view(&value, 1));
			}
			return traits_type::not_eof(ch);
		}

		std::streamsize xsputn(const char* text, std::streamsize count) override {
			if (trace_sink != nullptr && count > 0) {
				(*trace_sink)(std::string_view(text, static_cast<std::size_t>(count)));
			}
			return count;
		}
	};

	template <typename... Args>
	void tracef(const char* format, Args... args) {
		if (!tracing) {
			return;
		}
		if constexpr (sizeof...(Args) == 0) {
			if (trace_sink != nullptr) {
				(*trace_sink)(format);
			}
			else {
				std::fputs(format, stdout);
			}
		}
		else {
			if (trace_sink != nullptr) {
				const int length = std::snprintf(nullptr, 0, format, args...);
				if (length > 0) {
					std::string text(static_cast<std::size_t>(length), '\0');
					std::snprintf(text.data(), text.size() + 1, format, args...);
					(*trace_sink)(text);
				}
			}
			else {
				std::printf(format, args...);
			}
		}
	}

	inline std::ostream& trace_stream() {
		if (!tracing) {
			thread_local std::ostream discard(nullptr);
			return discard;
		}
		if (trace_sink != nullptr) {
			thread_local TraceBuffer buffer;
			thread_local std::ostream relay(&buffer);
			return relay;
		}
		return std::cout;
	}

	inline void warn(std::string message) {
		if (sink != nullptr) {
			sink->push_back(std::move(message));
			return;
		}
		std::fprintf(stderr, "[Warning] %s\n", message.c_str());
	}

	inline void info(std::string message) {
		if (notes != nullptr) {
			notes->push_back(std::move(message));
		}
	}

	class Scope {
	public:
		Scope(std::vector<std::string>& warnings, std::vector<std::string>& details)
			: m_previousSink(sink), m_previousNotes(notes) {
			sink = &warnings;
			notes = &details;
		}
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;
		~Scope() {
			sink = m_previousSink;
			notes = m_previousNotes;
		}
	private:
		std::vector<std::string>* m_previousSink;
		std::vector<std::string>* m_previousNotes;
	};
}

class YSMParser {
public:
	// Disable copy and move semantics
	YSMParser() = default;
	virtual int getYSGPVersion() = 0;
	virtual void parse() = 0;
	virtual std::vector<uint8_t> getDecryptedData() = 0;
	virtual void saveToDirectory(std::string output_directory) = 0;
	using ExportedFiles = std::vector<std::pair<std::string, std::vector<uint8_t>>>;
	virtual ExportedFiles exportFiles() = 0;
	void setVerbose(bool verbose) { m_verbose = verbose; ParserLog::tracing = verbose; }
	void setDebug(bool debug) { m_debug = debug; }
	void setFormatJson(bool formatJson) { m_formatJson = formatJson; }
	virtual ~YSMParser() = default;
protected:
	bool isVerbose() const { return m_verbose; }
	bool isDebug() const { return m_debug; }
	bool isFormatJson() const { return m_formatJson; }
private:
	bool m_verbose = false;
	bool m_debug = false;
	bool m_formatJson = false;
};

namespace YSMParserFactory {
	std::unique_ptr<YSMParser> Create(const std::string& path);
	std::unique_ptr<YSMParser> Create(const char* data, size_t size);
}

namespace PathUtils {
    inline std::filesystem::path utf8_to_path(const std::string& str) {
#ifdef __cpp_char8_t
        auto u8str = std::u8string(str.begin(), str.end());
        return std::filesystem::path(u8str);
#else
        return std::filesystem::u8path(str);
#endif
    }
    
    inline std::string path_to_utf8(const std::filesystem::path& p) {
        auto native_path = p;
        native_path.make_preferred();
#ifdef __cpp_char8_t
        auto u8str = native_path.u8string();
        return std::string(u8str.begin(), u8str.end());
#else
        return native_path.u8string();
#endif
    }
}

namespace MemoryUtils {
	template<typename T>
	T readLE(const char* buffer, size_t offset = 0) {
		T value = 0;
		const unsigned char* ubuf = reinterpret_cast<const unsigned char*>(buffer + offset);
		for (size_t i = 0; i < sizeof(T); ++i) {
			value |= (static_cast<T>(ubuf[i]) << (8 * i));
		}
		return value;
	}

	template<typename T>
	T readBE(const char* buffer, size_t offset = 0) {
		T value = 0;
		const unsigned char* ubuf = reinterpret_cast<const unsigned char*>(buffer + offset);
		for (size_t i = 0; i < sizeof(T); ++i) {
			value = (value << 8) | static_cast<T>(ubuf[i]);
		}
		return value;
	}

	/**
	 * 将数值以小端序写入缓冲区
	 * @param buffer 目标缓冲区
	 * @param value 要写入的数值
	 * @param offset 偏移量
	 */
	template<typename T>
	void writeLE(char* buffer, T value, size_t offset = 0) {
		unsigned char* ubuf = reinterpret_cast<unsigned char*>(buffer + offset);
		for (size_t i = 0; i < sizeof(T); ++i) {
			// 通过右移 8*i 位并取低 8 位，获取每一字节
			ubuf[i] = static_cast<unsigned char>((value >> (8 * i)) & 0xFF);
		}
	}

	/**
	 * 针对 24 位整数（常用在某些协议长度字段）的特化写入
	 */
	inline void writeLE24(char* buffer, uint32_t value, size_t offset = 0) {
		unsigned char* ubuf = reinterpret_cast<unsigned char*>(buffer + offset);
		ubuf[0] = static_cast<unsigned char>(value & 0xFF);
		ubuf[1] = static_cast<unsigned char>((value >> 8) & 0xFF);
		ubuf[2] = static_cast<unsigned char>((value >> 16) & 0xFF);
	}

	inline uint32_t readLE24(const char* buffer, size_t offset = 0) {
		const auto* ubuf = reinterpret_cast<const unsigned char*>(buffer + offset);
		return static_cast<uint32_t>(ubuf[0]) |
			static_cast<uint32_t>(ubuf[1]) << 8 |
			static_cast<uint32_t>(ubuf[2]) << 16;
	}

	inline std::string readStr(const char* buffer, size_t offset, size_t size) {
		const char* strStart = buffer + offset;
		return std::string(strStart, size);
	}
}
