#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace Molang {

enum class Style {
	Expression,
	Instructions,
	Function
};

std::string decompile(std::string_view bytecode, Style style);

std::string formatFloat(float value);

}
