#include "MolangDecompiler.hpp"
#include <bit>
#include <charconv>
#include <cmath>
#include <stdexcept>
#include <utility>
#include <vector>

namespace Molang {
namespace {

enum class Kind : uint8_t {
	F32 = 1,
	Bool = 2,
	String = 3,
	Unset = 4,
	Symbol = 5,
	Member = 6,
	Index = 7,
	Unary = 8,
	Binary = 9,
	Coalesce = 10,
	Conditional = 11,
	Assignment = 12,
	Block = 13,
	Control = 14,
	Loop = 15,
	ForEach = 16,
	WithContext = 17,
	Math = 18
};

enum class Domain : uint8_t {
	Instance = 1,
	Local = 2,
	External = 3,
	UserFunction = 4
};

struct Node {
	Kind kind = Kind::Unset;
	uint32_t bits = 0;
	uint8_t op = 0;
	Domain domain = Domain::Instance;
	bool invoke = false;
	std::string text;
	std::vector<Node> children;
};

constexpr int kPrecAssign = 1;
constexpr int kPrecCoalesce = 2;
constexpr int kPrecConditional = 4;
constexpr int kPrecPrefix = 11;
constexpr int kPrecArrow = 12;
constexpr int kPrecPrimary = 13;
constexpr int kMaxDepth = 2048;

class Reader {
public:
	explicit Reader(std::string_view data) : m_data(data) {}

	std::vector<Node> readProgram() {
		const uint32_t roots = readUVarint();
		if (roots == 0) {
			throw std::runtime_error("Portable program has no roots");
		}
		std::vector<Node> result;
		result.reserve(roots);
		for (uint32_t i = 0; i < roots; ++i) {
			result.push_back(readNode(0));
		}
		if (m_pos != m_data.size()) {
			throw std::runtime_error("Portable program has trailing bytes");
		}
		return result;
	}

private:
	uint8_t readByte() {
		if (m_pos >= m_data.size()) {
			throw std::runtime_error("Truncated portable program");
		}
		return static_cast<uint8_t>(m_data[m_pos++]);
	}

	uint32_t readUVarint() {
		uint32_t value = 0;
		for (int index = 0; index < 5; ++index) {
			const uint8_t current = readByte();
			value |= static_cast<uint32_t>(current & 0x7F) << (index * 7);
			if ((current & 0x80) == 0) {
				return value;
			}
		}
		throw std::runtime_error("Portable program varint overflow");
	}

	uint32_t readInt32() {
		uint32_t value = 0;
		for (int i = 0; i < 4; ++i) {
			value |= static_cast<uint32_t>(readByte()) << (8 * i);
		}
		return value;
	}

	std::string readText() {
		const uint32_t length = readUVarint();
		if (length > m_data.size() - m_pos) {
			throw std::runtime_error("Truncated portable program text");
		}
		std::string value(m_data.substr(m_pos, length));
		m_pos += length;
		return value;
	}

	void readChildren(Node& node, uint32_t count, int depth) {
		if (count > m_data.size() - m_pos) {
			throw std::runtime_error("Portable program child count exceeds payload");
		}
		node.children.reserve(count);
		for (uint32_t i = 0; i < count; ++i) {
			node.children.push_back(readNode(depth + 1));
		}
	}

	Node readNode(int depth) {
		if (depth > kMaxDepth) {
			throw std::runtime_error("Portable program nesting too deep");
		}
		Node node;
		const uint8_t tag = readByte();
		if (tag < 1 || tag > 18) {
			throw std::runtime_error("Unknown portable program tag " + std::to_string(tag));
		}
		node.kind = static_cast<Kind>(tag);
		switch (node.kind) {
		case Kind::F32:
			node.bits = readInt32();
			break;
		case Kind::Bool:
			node.bits = readByte();
			break;
		case Kind::String:
			node.text = readText();
			break;
		case Kind::Unset:
			break;
		case Kind::Symbol: {
			node.domain = static_cast<Domain>(readByte());
			node.text = readText();
			const uint8_t form = readByte();
			node.invoke = form == 1;
			if (node.invoke) {
				readChildren(node, readUVarint(), depth);
			}
			break;
		}
		case Kind::Member:
			readChildren(node, 1, depth);
			node.text = readText();
			break;
		case Kind::Index:
		case Kind::Coalesce:
		case Kind::Assignment:
		case Kind::Loop:
		case Kind::WithContext:
			readChildren(node, 2, depth);
			break;
		case Kind::Unary:
			node.op = readByte();
			readChildren(node, 1, depth);
			break;
		case Kind::Binary:
			node.op = readByte();
			readChildren(node, 2, depth);
			break;
		case Kind::Conditional:
			readChildren(node, 3, depth);
			break;
		case Kind::Block:
			readChildren(node, readUVarint(), depth);
			break;
		case Kind::Control:
			node.op = readByte();
			if (node.op == 1 && readByte() != 0) {
				readChildren(node, 1, depth);
			}
			break;
		case Kind::ForEach:
			node.domain = static_cast<Domain>(readByte());
			node.text = readText();
			readChildren(node, 2, depth);
			break;
		case Kind::Math: {
			node.op = readByte();
			readChildren(node, readUVarint(), depth);
			break;
		}
		}
		return node;
	}

	std::string_view m_data;
	size_t m_pos = 0;
};

struct Printed {
	std::string text;
	int precedence;
};

bool isStatement(const Node& node) {
	switch (node.kind) {
	case Kind::Assignment:
	case Kind::Control:
	case Kind::Block:
	case Kind::Loop:
	case Kind::ForEach:
		return true;
	default:
		return false;
	}
}

std::string symbolName(Domain domain, const std::string& name) {
	switch (domain) {
	case Domain::Instance: {
		constexpr std::string_view roaming = "__ysm_roaming_";
		if (name.starts_with(roaming)) {
			return "v.roaming." + name.substr(roaming.size());
		}
		return "v." + name;
	}
	case Domain::Local:
		if (name == "args") {
			return "args";
		}
		if (name == "_this") {
			return "this";
		}
		return "t." + name;
	case Domain::External: {
		const auto colon = name.find(':');
		if (colon == std::string::npos) {
			return name;
		}
		const std::string ns = name.substr(0, colon);
		const std::string member = name.substr(colon + 1);
		if (ns == "global") {
			return member;
		}
		if (ns == "query") {
			return "q." + member;
		}
		if (ns == "ysm.context") {
			return "c." + member;
		}
		return ns + "." + member;
	}
	case Domain::UserFunction: {
		const auto colon = name.find(':');
		return "fn." + (colon == std::string::npos ? name : name.substr(colon + 1));
	}
	}
	return name;
}

const char* binaryOperator(uint8_t op) {
	switch (op) {
	case 1: return "&&";
	case 2: return "||";
	case 3: return "<";
	case 4: return "<=";
	case 5: return ">";
	case 6: return ">=";
	case 7: return "==";
	case 8: return "!=";
	case 9: return "+";
	case 10: return "-";
	case 11: return "*";
	case 12: return "/";
	default: throw std::runtime_error("Unknown binary operator");
	}
}

int binaryPrecedence(uint8_t op) {
	switch (op) {
	case 1: return 6;
	case 2: return 5;
	case 3:
	case 4:
	case 5:
	case 6: return 8;
	case 7:
	case 8: return 7;
	case 9:
	case 10: return 9;
	default: return 10;
	}
}

const char* mathFunction(uint8_t op) {
	switch (op) {
	case 1: return "math.abs";
	case 2: return "math.clamp";
	case 3: return "math.cos";
	case 4: return "math.exp";
	case 5: return "math.floor";
	case 6: return "math.lerp";
	case 7: return "math.max";
	case 8: return "math.wrap_degrees";
	case 9: return "math.min";
	case 10: return "math.mod";
	case 11: return "math.pow";
	case 12: return "math.round";
	case 13: return "math.sin";
	case 14: return "math.sqrt";
	default: throw std::runtime_error("Unknown math operator");
	}
}

bool endsWithOpenConditional(const Node& node) {
	if (node.kind != Kind::Conditional) {
		return false;
	}
	if (node.children[2].kind == Kind::Unset) {
		return true;
	}
	return endsWithOpenConditional(node.children[2]);
}

bool isExternalCall(const Node& node, std::string_view name) {
	return node.kind == Kind::Symbol && node.domain == Domain::External && node.invoke && node.text == name;
}

class Printer {
public:
	Printed print(const Node& node) {
		switch (node.kind) {
		case Kind::F32: {
			const float value = std::bit_cast<float>(node.bits);
			std::string text = formatFloat(value);
			return { text, text.starts_with('-') ? kPrecPrefix : kPrecPrimary };
		}
		case Kind::Bool:
			return { node.bits != 0 ? "true" : "false", kPrecPrimary };
		case Kind::String:
			return { "'" + node.text + "'", kPrecPrimary };
		case Kind::Unset:
			return { "null", kPrecPrimary };
		case Kind::Symbol: {
			std::string text = symbolName(node.domain, node.text);
			if (node.invoke) {
				text += "(" + arguments(node.children) + ")";
			}
			return { text, kPrecPrimary };
		}
		case Kind::Member:
			return { wrap(node.children[0], kPrecPrimary) + "." + node.text, kPrecPrimary };
		case Kind::Index:
			return { wrap(node.children[0], kPrecPrimary) + "[" + print(node.children[1]).text + "]", kPrecPrimary };
		case Kind::Unary: {
			const char* op = node.op == 1 ? "!" : node.op == 2 ? "-" : "+";
			std::string operand = wrap(node.children[0], kPrecPrefix);
			if (operand.starts_with('-') || operand.starts_with('+') || operand.starts_with('!')) {
				operand = "(" + operand + ")";
			}
			return { op + operand, kPrecPrefix };
		}
		case Kind::Binary: {
			const int prec = binaryPrecedence(node.op);
			return { wrap(node.children[0], prec) + " " + binaryOperator(node.op) + " " + wrap(node.children[1], prec + 1), prec };
		}
		case Kind::Coalesce:
			return { wrap(node.children[0], kPrecCoalesce) + " ?? " + wrap(node.children[1], kPrecCoalesce + 1), kPrecCoalesce };
		case Kind::Conditional: {
			if (isExternalCall(node.children[0], "query:debug_output_enabled") && node.children[1].kind == Kind::Block) {
				std::vector<std::string> args;
				for (const auto& step : node.children[1].children) {
					if (isExternalCall(step, "query:debug_output_append") && step.children.size() == 1) {
						args.push_back(print(step.children[0]).text);
					}
				}
				std::string joined;
				for (size_t i = 0; i < args.size(); ++i) {
					joined += (i == 0 ? "" : ", ") + args[i];
				}
				return { "q.debug_output(" + joined + ")", kPrecPrimary };
			}
			const bool hasElse = node.children[2].kind != Kind::Unset;
			std::string thenText = wrap(node.children[1], kPrecConditional);
			if (hasElse && endsWithOpenConditional(node.children[1])) {
				thenText = "(" + thenText + ")";
			}
			std::string text = wrap(node.children[0], kPrecConditional + 1) + " ? " + thenText;
			if (hasElse) {
				text += " : " + wrap(node.children[2], kPrecConditional);
			}
			return { text, kPrecConditional };
		}
		case Kind::Assignment:
			return { wrap(node.children[0], kPrecPrimary) + " = " + wrap(node.children[1], kPrecAssign), kPrecAssign };
		case Kind::Block: {
			std::string body = statements(node.children, " ");
			return { body.empty() ? "{}" : "{" + body + "}", kPrecPrimary };
		}
		case Kind::Control:
			if (node.op == 2) {
				return { "break", kPrecPrimary };
			}
			if (node.op == 3) {
				return { "continue", kPrecPrimary };
			}
			if (node.children.empty()) {
				return { "return", kPrecPrimary };
			}
			return { "return " + print(node.children[0]).text, kPrecPrimary };
		case Kind::Loop:
			return { "loop(" + print(node.children[0]).text + ", " + print(node.children[1]).text + ")", kPrecPrimary };
		case Kind::ForEach:
			return { "for_each(" + symbolName(node.domain, node.text) + ", " + print(node.children[0]).text + ", " + print(node.children[1]).text + ")", kPrecPrimary };
		case Kind::WithContext:
			return { wrap(node.children[0], kPrecArrow) + "->" + wrap(node.children[1], kPrecArrow + 1), kPrecArrow };
		case Kind::Math:
			return { std::string(mathFunction(node.op)) + "(" + arguments(node.children) + ")", kPrecPrimary };
		}
		return { "null", kPrecPrimary };
	}

	std::string statements(const std::vector<Node>& nodes, const char* separator) {
		std::string result;
		for (const auto& node : nodes) {
			if (node.kind == Kind::Unset && nodes.size() > 1) {
				continue;
			}
			if (!result.empty()) {
				result += separator;
			}
			result += print(node).text + ";";
		}
		return result;
	}

private:
	std::string wrap(const Node& node, int required) {
		Printed printed = print(node);
		if (printed.precedence < required) {
			return "(" + printed.text + ")";
		}
		return printed.text;
	}

	std::string arguments(const std::vector<Node>& nodes) {
		std::string result;
		for (size_t i = 0; i < nodes.size(); ++i) {
			if (i != 0) {
				result += ", ";
			}
			result += print(nodes[i]).text;
		}
		return result;
	}
};

}

std::string formatFloat(float value) {
	if (std::isnan(value)) {
		return "0";
	}
	if (std::isinf(value)) {
		return value > 0 ? "3.4028235e38" : "-3.4028235e38";
	}
	char buffer[64];
	auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed);
	if (result.ec != std::errc()) {
		result = std::to_chars(buffer, buffer + sizeof(buffer), value);
	}
	return std::string(buffer, result.ptr);
}

std::string decompile(std::string_view bytecode, Style style) {
	Reader reader(bytecode);
	std::vector<Node> roots = reader.readProgram();
	Printer printer;
	if (roots.size() == 1 && roots[0].kind == Kind::Unset && style != Style::Expression) {
		return "";
	}
	if (style == Style::Expression && roots.size() == 1) {
		return printer.print(roots[0]).text;
	}
	return printer.statements(roots, style == Style::Function ? "\n" : " ");
}

}
