#include "YSMParserV3.hpp"
#include "../exceptions/ParserException.hpp"
#include <algorithm>
#include <cstdint>
#include <cctype>
#include <string>
#include "../YSMParser.hpp"
#include <city.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unordered_map>
#include <unordered_set>
#include <sstream>
#include <variant>
#include <string.h>
#include <array>
#include <exception>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>
#include <json.hpp>
#include <set>
#include <cmath>

#include <fpng.h>
#include "../../algorithms/ImageInfo.hpp"
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include "../../platform/PlatformCompat.hpp"
#include "../BufferReader.hpp"
#include "../CubeRestore.hpp"
#include "../../algorithms/CryptoAlgorithms.hpp"
#include <charconv>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

template <typename JsonType>
static void clean_json_floats(JsonType& j) {
	if (j.is_number_float()) {
		double val = j.template get<double>();
		j = std::round(val * 100000.0) / 100000.0;
	}
	else if (j.is_object() || j.is_array()) {
		for (auto& element : j) {
			clean_json_floats(element);
		}
	}
}
static std::string timeKey(float value) {
	if (value == 0) return "0.0";
	char buffer[64];
	const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed);
	if (result.ec != std::errc{}) throw std::runtime_error("Invalid time value");
	return std::string(buffer, result.ptr);
}

class OrderedObjectBuilder {
public:
	using json = nlohmann::ordered_json;

	void set(std::string key, json value) {
		if (!m_index.insert(key).second) throw std::runtime_error("Duplicate JSON key: " + key);
		m_items.emplace_back(std::move(key), std::move(value));
	}

	bool empty() const { return m_items.empty(); }

	json take() {
		json result = json::object();
		auto& target = result.get_ref<json::object_t&>();
		target.reserve(m_items.size());
		for (auto& [key, value] : m_items) {
			target.emplace_back(std::move(key), std::move(value));
		}
		m_items.clear();
		m_index.clear();
		return result;
	}

private:
	std::vector<std::pair<std::string, json>> m_items;
	std::unordered_set<std::string> m_index;
};

static nlohmann::ordered_json reservedObject(std::size_t capacity) {
	nlohmann::ordered_json result = nlohmann::ordered_json::object();
	result.get_ref<nlohmann::ordered_json::object_t&>().reserve(capacity);
	return result;
}

static std::string sanitizeWindowsFilename(std::string filename, char replacement = '_') {
	// 1. Windows 不允许的 9 个非法字符
	const std::string invalidChars = "\\/:*?\"<>|";

	// 2. 遍历并替换非法字符
	for (char& c : filename) {
		if (static_cast<unsigned char>(c) < 32 || invalidChars.find(c) != std::string::npos) {
			c = replacement;
		}
	}

	// 3. 处理 Windows 的特殊限制：文件名末尾不能是空格或句点
	// 使用 erase-remove 思想，但这里通常只是去掉尾部的无效字符
	while (!filename.empty() && (filename.back() == ' ' || filename.back() == '.')) {
		filename.pop_back();
	}

	// 4. 如果文件名被删空了（例如原始输入是 "..."），给一个默认名
	if (filename.empty()) return "unnamed_file";
	std::string base = filename.substr(0, filename.find("."));
	for (auto& ch : base) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
	if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL" ||
		(base.size() == 4 && (base.starts_with("COM") || base.starts_with("LPT")) && std::isdigit(static_cast<unsigned char>(base[3]))))
		return "_" + filename;
	return filename;
}

namespace Images {
	inline static std::string indent_multiline(std::string text, const std::string& indent) {
		std::string result;
		result.reserve(text.size() + indent.size() * 4);

		bool at_line_start = true;
		for (char ch : text) {
			if (at_line_start) {
				result += indent;
				at_line_start = false;
			}
			result.push_back(ch);
			if (ch == '\n') {
				at_line_start = true;
			}
		}

		return result;
	}

}

std::vector<uint8_t> YSMParserV3::getDecryptedData()
{
	return m_decompressed;
}

// 数据结构
// 差值模式映射
enum class LerpMode : uint8_t {
	NONE = 0,
	LINEAR = 1,
	CATMULLROM = 2
};

enum class LoopMode : uint8_t {
	LOOP = 1,
	ONCE = 2,
	HOLD_ON_LAST_FRAME = 3,
};

static const char* lerp_mode_to_string(LerpMode mode) {
	switch (mode) {
	case LerpMode::NONE:
		return "none";
	case LerpMode::LINEAR:
		return "linear";
	case LerpMode::CATMULLROM:
		return "catmullrom";
	default:
		return "unknown";
	}
}

using MolangValue = std::variant<float, std::string>;


struct MolangPair {
	std::array<MolangValue, 3> m;
};

struct TimeLine {
	std::vector<std::pair<float, std::vector<std::string>>> times;
};


struct Effects {
	std::vector<std::pair<float, std::string>> effects;
};


struct Keyframe {
	MolangPair post;
	std::optional<MolangPair> pre;
	LerpMode lerp_mode = LerpMode::NONE;
};

struct BonesKeyFrame {
	std::vector<std::pair<float, Keyframe>> bone;
};

static std::optional<BonesKeyFrame> parseChannel(BufferReader& reader) {
	const auto count = reader.readCount(12);
	if (!count) return std::nullopt;
	auto vector = [&] {
		MolangPair values;
		for (auto& value : values.m) {
			switch (reader.readU32(2)) {
			case 1: value = reader.readFloat(); break;
			case 2: value = reader.readString(); break;
			default: throw ParserUnknownField();
			}
		}
		return values;
	};
	BonesKeyFrame result;
	for (uint32_t i = 0; i < count; ++i) {
		const auto time = reader.readFloat() / 20;
		Keyframe frame;
		frame.lerp_mode = static_cast<LerpMode>(reader.readU32(2));
		auto first = vector();
		if (reader.readBool()) {
			frame.pre = std::move(first);
			frame.post = vector();
		} else frame.post = std::move(first);
		result.bone.emplace_back(time, std::move(frame));
	}
	return result;
}

static std::optional<Effects> parseEffect(BufferReader& reader) {
	uint32_t header = reader.readCount(5);

	if (header == 0x00) {
		return std::nullopt;
	}

	Effects eff;
	eff.effects.assign(header, { 0, {} });
	for (uint32_t i = 0; i < header; i++)
	{
		std::string effect = reader.readString();
		eff.effects[i].second = effect;
		eff.effects[i].first = reader.readFloat() / 20;
	}

	return eff;
}


static std::optional<TimeLine> parseTimeLine(BufferReader& reader) {
	uint32_t header = reader.readCount(5);

	if (header == 0x00) {
		return std::nullopt;
	}

	TimeLine timeline;
	timeline.times.assign(header, { 0, {} });
	for (uint32_t i = 0; i < header; i++)
	{
		uint32_t tl_inside = reader.readCount();
		timeline.times[i].second.assign(tl_inside, "");
		for (uint32_t j = 0; j < tl_inside; j++)
		{
			timeline.times[i].second[j] = reader.readString();
		}
		timeline.times[i].first = reader.readFloat() / 20;
	}

	return timeline;
}


// --- 数学辅助函数 ---
static float dot(const Vector3D& a, const Vector3D& b) {
	return a.x * b.x + a.y * b.y + a.z * b.z;
}

static Vector3D cross(const Vector3D& a, const Vector3D& b) {
	return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
}

static float length(const Vector3D& a) {
	return std::sqrt(dot(a, a));
}

static Vector3D normalize(const Vector3D& a) {
	float l = length(a);
	return l > 1e-8f ? a / l : Vector3D{ 0, 0, 0 };
}

static Vector3D round_vec(const Vector3D& a) {
	return { std::round(a.x), std::round(a.y), std::round(a.z) };
}

struct Matrix3x3 {
	Vector3D col[3];

	float det() const {
		return dot(col[0], cross(col[1], col[2]));
	}

	// 矩阵转置乘以向量 (相当于 mat.T @ v)
	Vector3D transpose_mul(const Vector3D& v) const {
		return { dot(col[0], v), dot(col[1], v), dot(col[2], v) };
	}
};

// 提取欧拉角
// 对应矩阵: P' = R_z(z) * R_y(y) * R_x(x) * P
static Vector3D matrix_to_euler_xyz(const Matrix3x3& m) {
	// m.col[0].x -> R00
	// m.col[0].y -> R10
	// m.col[0].z -> R20
	// m.col[1].z -> R21
	// m.col[2].z -> R22
	float sy = std::sqrt(m.col[0].x * m.col[0].x + m.col[0].y * m.col[0].y);
	bool singular = sy < 1e-6;
	float x_rad, y_rad, z_rad;

	if (!singular) {
		x_rad = std::atan2(m.col[1].z, m.col[2].z);
		y_rad = std::atan2(-m.col[0].z, sy);
		z_rad = std::atan2(m.col[0].y, m.col[0].x);
	}
	else {
		// 万向节死锁情况下的退化处理
		x_rad = std::atan2(-m.col[2].y, m.col[1].y);
		y_rad = std::atan2(-m.col[0].z, sy);
		z_rad = 0;
	}

	// 弧度转角度
	float rad_to_deg = static_cast<float>(180.0 / M_PI);
	return { x_rad * rad_to_deg, y_rad * rad_to_deg, z_rad * rad_to_deg };
}

static void get_expected_uv_dirs(Vector3D local_normal, Vector3D& exp_U, Vector3D& exp_V) {
	Vector3D n = round_vec(local_normal);
	exp_U = { 0, 0, 0 }; exp_V = { 0, 0, 0 };
	if (n.x == -1) { exp_U = { 0, 0, 1 };  exp_V = { 0, -1, 0 }; return; }
	if (n.x == 1) { exp_U = { 0, 0, -1 }; exp_V = { 0, -1, 0 }; return; }
	if (n.y == 1) { exp_U = { -1, 0, 0 }; exp_V = { 0, 0, -1 }; return; }
	if (n.y == -1) { exp_U = { -1, 0, 0 }; exp_V = { 0, 0, 1 }; return; }
	if (n.z == -1) { exp_U = { -1, 0, 0 }; exp_V = { 0, -1, 0 }; return; }
	if (n.z == 1) { exp_U = { 1, 0, 0 };  exp_V = { 0, -1, 0 }; return; }
}

struct FaceInfo {
	Vector3D n_w;
	Vector3D T_u;
	Vector3D T_v;
	const Face* raw_f;
};

static float clean_val(float v) {
	return std::round(v * 10000.0f) / 10000.0f;
}

BlockbenchCube restore_blockbench_cube(const std::vector<Face>& faces_data, float original_inflate, float texture_width, float texture_height) {
	std::vector<Vector3D> unique_pts;
	unique_pts.reserve(faces_data.size() * 4);

	std::vector<Vector3D> candidate_axes;
	candidate_axes.reserve(faces_data.size() * 3);
	std::vector<FaceInfo> face_infos;
	face_infos.reserve(faces_data.size());

	for (const auto& f : faces_data) {
		Vector3D verts[4];
		for (int i = 0; i < 4; i++) {
			verts[i] = f.vertices[i].vec * 16.0f;
			Vector3D p4 = { std::round(verts[i].x * 10000.f) / 10000.f,
							std::round(verts[i].y * 10000.f) / 10000.f,
							std::round(verts[i].z * 10000.f) / 10000.f };
			unique_pts.push_back(p4);
		}

		Vector3D n_w = f.normal;
		Vector3D T_u = { 0,0,0 }, T_v = { 0,0,0 };
		float len_u = 0.0f, len_v = 0.0f;

		for (int i = 0; i < 4; i++) {
			int j = (i + 1) % 4; // 获取下一个相邻顶点
			Vector3D dx = verts[i] - verts[j];
			float du = f.vertices[i].u - f.vertices[j].u;
			float dv = f.vertices[i].v - f.vertices[j].v;
			float len_dx = length(dx);

			// 过滤掉距离过近的重合顶点，避免除以零
			if (len_dx < 1e-5f) continue;

			if (std::abs(du) > 1e-5f && std::abs(dv) < 1e-5f) {
				T_u = (dx / len_dx) * (du > 0 ? 1.0f : -1.0f);
				len_u = len_dx;
			}
			if (std::abs(dv) > 1e-5f && std::abs(du) < 1e-5f) {
				T_v = (dx / len_dx) * (dv > 0 ? 1.0f : -1.0f);
				len_v = len_dx;
			}
		}

		face_infos.push_back({ n_w, T_u, T_v, &f });

		constexpr float reliable_extent = 1e-3f;
		candidate_axes.push_back(n_w);
		if (length(T_u) > 0.5f && len_u >= reliable_extent) candidate_axes.push_back(T_u);
		if (length(T_v) > 0.5f && len_v >= reliable_extent) candidate_axes.push_back(T_v);
	}

	std::vector<Vector3D> raw_axes;
	for (const auto& vec : candidate_axes) {
		Vector3D vec_norm = normalize(vec);
		bool axis_exists = false;
		for (auto a : raw_axes) {
			if (std::abs(dot(vec_norm, a)) > 0.95f) { axis_exists = true; break; }
		}
		if (!axis_exists) raw_axes.push_back(vec_norm);
		if (raw_axes.size() == 3) break;
	}

	for (auto& axis : raw_axes) {
		float best_alignment = 0.95f;
		Vector3D refined = axis;
		for (const auto& info : face_infos) {
			const float alignment = dot(normalize(info.n_w), axis);
			if (std::abs(alignment) > best_alignment && std::abs(alignment) < 1.0f - 1e-6f) {
				best_alignment = std::abs(alignment);
				refined = normalize(info.n_w) * (alignment > 0.0f ? 1.0f : -1.0f);
			}
		}
		axis = refined;
	}

	if (raw_axes.size() == 1) {
		Vector3D n = raw_axes[0];
		Vector3D temp = std::abs(n.x) < 0.9f ? Vector3D{ 1,0,0 } : Vector3D{ 0,1,0 };
		Vector3D u = normalize(cross(n, temp));
		raw_axes.push_back(u); raw_axes.push_back(normalize(cross(n, u)));
	}
	else if (raw_axes.size() == 2) {
		Vector3D w = cross(raw_axes[0], raw_axes[1]);
		if (length(w) > 1e-5f) raw_axes.push_back(normalize(w));
	}
	else if (raw_axes.size() == 0) {
		raw_axes = { {1,0,0}, {0,1,0}, {0,0,1} };
	}

	if (raw_axes.size() != 3 || unique_pts.empty()) throw std::runtime_error("Degenerate cube");
	float best_score = -std::numeric_limits<float>::infinity();
	Matrix3x3 best_rot_matrix;
	Vector3D best_euler = { 0,0,0 };
	float min_euler_sum = std::numeric_limits<float>::infinity();

	int perms[6][3] = { {0,1,2}, {0,2,1}, {1,0,2}, {1,2,0}, {2,0,1}, {2,1,0} };
	float signs[8][3] = { {1,1,1}, {1,1,-1}, {1,-1,1}, {1,-1,-1}, {-1,1,1}, {-1,1,-1}, {-1,-1,1}, {-1,-1,-1} };

	for (auto p : perms) {
		for (auto s : signs) {
			Matrix3x3 mat;
			mat.col[0] = raw_axes[p[0]] * s[0];
			mat.col[1] = raw_axes[p[1]] * s[1];
			mat.col[2] = raw_axes[p[2]] * s[2];

			if (mat.det() < 0.9f) continue;

			Matrix3x3 rot_mat;
			rot_mat.col[0] = normalize(mat.col[0]);

			// 剔除 col[1] 中平行于 col[0] 的分量，使其绝对垂直
			Vector3D proj_on_0 = rot_mat.col[0] * dot(mat.col[1], rot_mat.col[0]);
			rot_mat.col[1] = normalize(mat.col[1] - proj_on_0);

			// 用叉乘生成绝对完美垂直的第三轴
			rot_mat.col[2] = normalize(cross(rot_mat.col[0], rot_mat.col[1]));

			float score = 0;
			for (auto& info : face_infos) {
				// 使用洗干净的 rot_mat 进行局部化计算
				Vector3D n_local = rot_mat.transpose_mul(info.n_w);
				Vector3D T_u_local = rot_mat.transpose_mul(info.T_u);
				Vector3D T_v_local = rot_mat.transpose_mul(info.T_v);

				Vector3D exp_U, exp_V;
				get_expected_uv_dirs(n_local, exp_U, exp_V);

				score += std::abs(dot(T_u_local, exp_U));
				score += std::abs(dot(T_v_local, exp_V));
			}

			const bool better = score > best_score + 1e-4f;
			if (!better && std::abs(score - best_score) > 1e-4f) {
				continue;
			}

			Vector3D euler = matrix_to_euler_xyz(rot_mat);
			float euler_sum = std::abs(euler.x) + std::abs(euler.y) + std::abs(euler.z);

			if (better) {
				best_score = score;
				best_rot_matrix = rot_mat; // 保存洗净的矩阵
				best_euler = euler;
				min_euler_sum = euler_sum;
			}
			else if (std::abs(score - best_score) <= 1e-4f && euler_sum < min_euler_sum) {
				best_rot_matrix = rot_mat; // 保存洗净的矩阵
				best_euler = euler;
				min_euler_sum = euler_sum;
			}
		}
	}

	if (!std::isfinite(best_score)) throw std::runtime_error("Cannot infer cube axes");
	Vector3D local_min = { 1e9f, 1e9f, 1e9f };
	Vector3D local_max = { -1e9f, -1e9f, -1e9f };

	for (const auto& pt : unique_pts) {
		Vector3D local_pt = best_rot_matrix.transpose_mul(pt);
		local_min.x = std::min(local_min.x, local_pt.x);
		local_min.y = std::min(local_min.y, local_pt.y);
		local_min.z = std::min(local_min.z, local_pt.z);

		local_max.x = std::max(local_max.x, local_pt.x);
		local_max.y = std::max(local_max.y, local_pt.y);
		local_max.z = std::max(local_max.z, local_pt.z);
	}

	Vector3D local_center = {
		(local_min.x + local_max.x) / 2.0f,
		(local_min.y + local_max.y) / 2.0f,
		(local_min.z + local_max.z) / 2.0f
	};

	Vector3D dump_center = best_rot_matrix.col[0] * local_center.x +
		best_rot_matrix.col[1] * local_center.y +
		best_rot_matrix.col[2] * local_center.z;

	Vector3D bb_pivot = { -dump_center.x, dump_center.y, dump_center.z };

	Vector3D size_signs = { 1.0f, 1.0f, 1.0f };
	for (int ax_idx = 0; ax_idx < 3; ++ax_idx) {
		Vector3D local_ax = best_rot_matrix.col[ax_idx];
		for (const auto& info : face_infos) {
			Vector3D n_local = best_rot_matrix.transpose_mul(info.n_w);
			float n_local_val = (ax_idx == 0) ? n_local.x : (ax_idx == 1 ? n_local.y : n_local.z);

			if (std::abs(n_local_val) > 0.5f) {
				Vector3D face_center = { 0, 0, 0 };
				for (int i = 0; i < 4; i++) {
					face_center = face_center + info.raw_f->vertices[i].vec * 16.0f;
				}
				face_center = face_center / 4.0f;
				Vector3D offset = face_center - dump_center;

				float dot_offset = dot(offset, local_ax);
				if (std::abs(dot_offset) > 1e-3f) {
					if (dot_offset * n_local_val < 0) {
						if (ax_idx == 0)      size_signs.x = -1.0f;
						else if (ax_idx == 1) size_signs.y = -1.0f;
						else                  size_signs.z = -1.0f;
					}
				}
				break;
			}
		}
	}

	Vector3D bb_rot = { -best_euler.x, -best_euler.y, best_euler.z };

	float sx_max = 0, sy_max = 0, sz_max = 0;
	for (auto pt : unique_pts) {
		Vector3D d = pt - dump_center;
		sx_max = std::max(sx_max, std::abs(dot(d, best_rot_matrix.col[0])));
		sy_max = std::max(sy_max, std::abs(dot(d, best_rot_matrix.col[1])));
		sz_max = std::max(sz_max, std::abs(dot(d, best_rot_matrix.col[2])));
	}

	Vector3D bb_size = {
		(sx_max * 2 - 2 * original_inflate) * size_signs.x,
		(sy_max * 2 - 2 * original_inflate) * size_signs.y,
		(sz_max * 2 - 2 * original_inflate) * size_signs.z
	};

	Vector3D bb_origin = bb_pivot - bb_size / 2.0f;

	BlockbenchCube result;
	result.origin = bb_origin;
	result.size = bb_size;
	result.inflate = original_inflate;
	result.pivot = bb_pivot;
	result.rotation = bb_rot;

	for (auto& info : face_infos) {
		Vector3D n_local = best_rot_matrix.transpose_mul(info.n_w);
		Vector3D T_u_local = best_rot_matrix.transpose_mul(info.T_u);
		Vector3D T_v_local = best_rot_matrix.transpose_mul(info.T_v);

		Vector3D raw_expected_U, raw_expected_V;
		get_expected_uv_dirs(n_local, raw_expected_U, raw_expected_V);
		Vector3D exp_U = raw_expected_U * size_signs;
		Vector3D exp_V = raw_expected_V * size_signs;

		float u_min = 1e9, v_min = 1e9, u_max = -1e9, v_max = -1e9;
		for (int i = 0; i < 4; i++) {
			float u = info.raw_f->vertices[i].u * texture_width;
			float v = info.raw_f->vertices[i].v * texture_height;
			u_min = std::min(u_min, u); u_max = std::max(u_max, u);
			v_min = std::min(v_min, v); v_max = std::max(v_max, v);
		}

		float u_start = u_min;
		float v_start = v_min;
		float u_sz = u_max - u_min;
		float v_sz = v_max - v_min;

		if (dot(T_u_local, exp_U) < -0.2f) { u_start = u_max; u_sz = -u_sz; }
		if (dot(T_v_local, exp_V) < -0.2f) { v_start = v_max; v_sz = -v_sz; }

		UVBox box = {
			clean_val(u_start), clean_val(v_start),
			clean_val(u_sz), clean_val(v_sz)
		};

		if (dot(n_local, { 1, 0, 0 }) > 0.9f) result.uv["east"] = box;
		else if (dot(n_local, { -1, 0, 0 }) > 0.9f) result.uv["west"] = box;
		else if (dot(n_local, { 0, 1, 0 }) > 0.9f) result.uv["up"] = box;
		else if (dot(n_local, { 0, -1, 0 }) > 0.9f) result.uv["down"] = box;
		else if (dot(n_local, { 0, 0, 1 }) > 0.9f) result.uv["south"] = box;
		else if (dot(n_local, { 0, 0, -1 }) > 0.9f) result.uv["north"] = box;
	}

	return result;
}

struct ParsedCube {
	std::vector<Face> faces;
	bool zeroSize[3]{};
};

struct ParsedBone {
	std::string parent;
	std::vector<ParsedCube> cubes;
	std::string name;
	bool neverRender = false;
	bool hidden = false;
	bool cubesHidden = false;
	bool hideChildren = false;
	bool reset = false;
	Vector3D pivot;
	Vector3D rotation;
};

struct ParsedDescription {
	std::string identifier;
	float texture_width;
	float texture_height;
	float visible_bounds_width;
	float visible_bounds_height;
	std::vector<float> visible_bounds_offset;
};

struct ParsedModel {
	ParsedDescription description;
	std::vector<ParsedBone> bones;
	float heightScale;
	float widthScale;
	std::vector<std::pair<std::string, std::string>> scriptVariables;
	std::vector<std::string> scriptInitialize;
	std::vector<std::string> scriptPreAnimation;
};


static float clean_number(float value) {
	if (std::abs(value) < 1e-9f) return 0.0f;
	float rounded_int = std::round(value);
	if (std::abs(value - rounded_int) < 1e-6f) return rounded_int;
	return std::round(value * 100000.0f) / 100000.0f; // retain 5 decimals
}

static std::vector<float> clean_vector(const Vector3D& vec) {
	return { clean_number(vec.x), clean_number(vec.y), clean_number(vec.z) };
}

//

std::vector<uint8_t> YSMParserV3::ParseModels(BufferReader& reader)
{
	ParsedModel model;

	const auto sizeOfBones = reader.readU32(65536);

	for (uint32_t i = 0; i < sizeOfBones; i++)
	{
		ParsedBone bone;
		bone.parent = reader.readString();
		ParserLog::trace_stream() << "====\nparent: " << bone.parent << std::endl;
		//ParserLog::tracef("read bone: 0x%08zX\n", reader.offset);
		uint32_t cubesSize = reader.readCount();

		for (uint32_t j = 0; j < cubesSize; j++)
		{
			ParsedCube cube;
			const auto uvSize = m_format == 5 ? 1u : reader.readU32(6);
			for (uint32_t k = 0; k < uvSize; k++)
			{
				Face face{};
				face.normal = reader.readVector3D();
				for (int v = 0; v < 4; v++)
				{
					face.vertices[v].vec = reader.readVector3D();
					face.vertices[v].u = reader.readFloat();
					face.vertices[v].v = reader.readFloat();
				}
				cube.faces.push_back(face);
			}

			if (m_format != 5) {
				for (auto& flag : cube.zeroSize) flag = reader.readBool();
			}
			bone.cubes.push_back(std::move(cube));
		}

		bone.name = reader.readString();
		ParserLog::trace_stream() << "boneName: " << bone.name << std::endl;

		ParserLog::tracef("bone offset++ : 0x%08zX\n", reader.offset);

		bone.neverRender = reader.readBool();
		bone.hidden = reader.readBool();
		bone.cubesHidden = reader.readBool();
		bone.hideChildren = reader.readBool();
		bone.reset = reader.readBool();

		// pivot: X轴反转，Y Z未反转
		bone.pivot.x = reader.readFloat();
		bone.pivot.y = reader.readFloat();
		bone.pivot.z = reader.readFloat();
		ParserLog::trace_stream() << "X:" << bone.pivot.x << " ,Y:" << bone.pivot.y << " ,Z:" << bone.pivot.z << std::endl;

		// rotation: X Y 反转，Z未反转 (原始写入可能单位是弧度)
		bone.rotation.x = reader.readFloat();
		bone.rotation.y = reader.readFloat();
		bone.rotation.z = reader.readFloat();
		ParserLog::trace_stream() << "rotationX:" << bone.rotation.x * (180.0 / M_PI)
			<< " ,rotationY:" << bone.rotation.y * (180.0 / M_PI)
			<< " ,rotationZ:" << bone.rotation.z * (180.0 / M_PI) << std::endl;

		model.bones.push_back(std::move(bone));

	}

	model.description.identifier = reader.readString();
	model.description.texture_height = reader.readFloat();
	model.description.texture_width = reader.readFloat();
	model.description.visible_bounds_height = reader.readFloat();
	model.description.visible_bounds_width = reader.readFloat();

	const auto visible_bounds_offset_size = reader.readCount(4);
	for (uint32_t i = 0; i < visible_bounds_offset_size; i++)
	{
		model.description.visible_bounds_offset.push_back(reader.readFloat());
	}

	model.heightScale = reader.readFloat();
	model.widthScale = reader.readFloat();
	Json extraInfo;
	if (reader.readBool()) {
		extraInfo = ParseLegacyYSMInfo(reader);
		if (m_project.legacyInfo.is_null()) m_project.legacyInfo = extraInfo;
	}

	uint32_t scriptVariables = reader.readCount();
	for (uint32_t i = 0; i < scriptVariables; i++) {
		auto key = reader.readString();
		model.scriptVariables.emplace_back(std::move(key), reader.readString());
	}
	uint32_t scriptInitialize = reader.readCount();
	for (uint32_t i = 0; i < scriptInitialize; i++) {
		model.scriptInitialize.push_back(reader.readString());
	}
	uint32_t scriptPreAnimation = reader.readCount();
	for (uint32_t i = 0; i < scriptPreAnimation; i++) {
		model.scriptPreAnimation.push_back(reader.readString());
	}
	using json = nlohmann::ordered_json;
	json out_geom = json::object();
	if (m_format == 5) out_geom["v5_global_cube_count"] = reader.readU32();
	json description = json::object();
	if (!extraInfo.is_null()) description["ysm_extra_info"] = std::move(extraInfo);
	if (!model.scriptVariables.empty() || !model.scriptInitialize.empty() || !model.scriptPreAnimation.empty()) {
		auto& scripts = out_geom["scripts"];
		for (const auto& [key, value] : model.scriptVariables) {
			auto& variables = scripts["variables"];
			if (variables.contains(key)) throw std::runtime_error("Duplicate script variable");
			variables[key] = value;
		}
		if (!model.scriptInitialize.empty()) scripts["initialize"] = model.scriptInitialize;
		if (!model.scriptPreAnimation.empty()) scripts["pre_animation"] = model.scriptPreAnimation;
	}

	if (model.heightScale != 0.7f) description["height_scale"] = clean_number(model.heightScale);
	if (model.widthScale != 0.7f) description["width_scale"] = clean_number(model.widthScale);
	description["identifier"] = model.description.identifier;
	description["texture_width"] = clean_number(model.description.texture_width);
	description["texture_height"] = clean_number(model.description.texture_height);
	description["visible_bounds_width"] = clean_number(model.description.visible_bounds_width);
	description["visible_bounds_height"] = clean_number(model.description.visible_bounds_height);

	json offset_arr = json::array();
	for (float v : model.description.visible_bounds_offset) {
		offset_arr.push_back(clean_number(v));
	}
	description["visible_bounds_offset"] = std::move(offset_arr);

	out_geom["description"] = std::move(description);

	json bones_arr = json::array();
	for (const auto& parsedBone : model.bones) {
		json b_json = reservedObject(5);
		b_json["name"] = parsedBone.name;
		b_json["pivot"] = { clean_number(-parsedBone.pivot.x), clean_number(parsedBone.pivot.y), clean_number(parsedBone.pivot.z) };

		if (parsedBone.neverRender) b_json["neverRender"] = true;
		if (parsedBone.hidden) b_json["hidden"] = true;
		if (parsedBone.cubesHidden) b_json["cubes_hidden"] = true;
		if (parsedBone.hideChildren) b_json["hide_children"] = true;
		if (parsedBone.reset) b_json["reset"] = true;
		if (!parsedBone.parent.empty()) {
			b_json["parent"] = parsedBone.parent;
		}

		Vector3D rot = { (-parsedBone.rotation.x) * static_cast<float>(180.0 / M_PI), (-parsedBone.rotation.y) * static_cast<float>(180.0 / M_PI), (parsedBone.rotation.z) * static_cast<float>(180.0 / M_PI) };
		if (std::abs(rot.x) > 1e-6f || std::abs(rot.y) > 1e-6f || std::abs(rot.z) > 1e-6f) {
			b_json["rotation"] = clean_vector(rot);
		}

		json cubes_arr = json::array();
		for (const auto& parsedCube : parsedBone.cubes) {
			try {
				BlockbenchCube bbCube = restore_blockbench_cube(parsedCube.faces, 0.0f, model.description.texture_width, model.description.texture_height);
				json c_json = reservedObject(5);
				if (parsedCube.zeroSize[0] || parsedCube.zeroSize[1] || parsedCube.zeroSize[2])
					c_json["zero_size"] = { parsedCube.zeroSize[0], parsedCube.zeroSize[1], parsedCube.zeroSize[2] };
				c_json["origin"] = clean_vector(bbCube.origin);
				c_json["size"] = clean_vector(bbCube.size);
				c_json["pivot"] = clean_vector(bbCube.pivot);
				c_json["rotation"] = clean_vector(bbCube.rotation);

				json uv_json = reservedObject(bbCube.uv.size());
				for (const auto& uv_pair : bbCube.uv) {
					uv_json[uv_pair.first] = {
						{"uv", { clean_number(uv_pair.second.u), clean_number(uv_pair.second.v) }},
						{"uv_size", { clean_number(uv_pair.second.u_size), clean_number(uv_pair.second.v_size) }}
					};
				}
				c_json["uv"] = std::move(uv_json);
				cubes_arr.push_back(std::move(c_json));
			}
			catch (const std::runtime_error& e) {
				ParserLog::warn("Cube in bone " + parsedBone.name + ": " + e.what());
			}
		}

		if (!cubes_arr.empty()) {
			b_json["cubes"] = std::move(cubes_arr);
		}

		bones_arr.push_back(std::move(b_json));
	}
	out_geom["bones"] = std::move(bones_arr);

	json final_output = json::object();

	// Format Version Inference
	std::string format_version = "1.12.0";
	final_output["format_version"] = format_version;
	json geometries = json::array();
	geometries.push_back(std::move(out_geom));
	final_output["minecraft:geometry"] = std::move(geometries);

	std::string result;
	if (this->isFormatJson())
	{
		result = final_output.dump(4, ' ', false, json::error_handler_t::replace);
	}
	else
	{
		result = final_output.dump(-1, ' ', false, json::error_handler_t::replace);
	}
	std::vector<uint8_t> data(result.begin(), result.end());

	return data;
}


YSMParserV3::Json YSMParserV3::ParseLegacyYSMInfo(BufferReader& reader)
{
	using json = nlohmann::ordered_json;

	std::string info_name = reader.readString();
	std::string info_tips = reader.readString();
	uint32_t extraAnims = reader.readCount();
	json jinfo_extra_animation_names = json::array();
	for (uint32_t i = 0; i < extraAnims; i++)
	{
		jinfo_extra_animation_names.push_back(reader.readString());
	}
	uint32_t authors = reader.readCount();
	json jAuthors = json::array();
	for (uint32_t i = 0; i < authors; i++)
	{
		jAuthors.push_back(reader.readString());
	}
	std::string info_license = reader.readString();
	bool info_free = reader.readBool();


	json j = json::object();
	j["name"] = info_name;
	j["tips"] = info_tips;
	j["authors"] = jAuthors;
	j["license"] = info_license;
	j["extra_animation_names"] = jinfo_extra_animation_names;
	j["free"] = info_free;


	return j;
}

std::vector<uint8_t> YSMParserV3::ParseAnimations(BufferReader& reader)
{
	using json = nlohmann::ordered_json;
	auto log_animation_header = [&](const std::string& animName, float animLen, LoopMode loop, uint32_t boneCount) {
		if (!isVerbose()) {
			return;
		}

		ParserLog::trace_stream() << "\n[ANIMATION] " << animName << '\n';
		ParserLog::trace_stream() << "  |- length : " << animLen << '\n';
		ParserLog::trace_stream() << "  |- loop   : ";
		switch (loop) {
		case LoopMode::ONCE:
			ParserLog::trace_stream() << "once";
			break;
		case LoopMode::LOOP:
			ParserLog::trace_stream() << "loop";
			break;
		case LoopMode::HOLD_ON_LAST_FRAME:
			ParserLog::trace_stream() << "hold_on_last_frame";
			break;
		default:
			ParserLog::trace_stream() << "unknown(" << static_cast<int>(loop) << ")";
			break;
		}
		ParserLog::trace_stream() << '\n';
		ParserLog::trace_stream() << "  `- bones  : " << boneCount << '\n';
		};

	auto log_bone_summary = [&](const std::string& boneName,
		const std::optional<BonesKeyFrame>& rotation,
		const std::optional<BonesKeyFrame>& position,
		const std::optional<BonesKeyFrame>& scale) {
			if (!isVerbose()) {
				return;
			}

			auto frame_count = [](const std::optional<BonesKeyFrame>& channel) -> std::size_t {
				return channel.has_value() ? channel->bone.size() : 0;
				};

			auto log_channel = [&](const char* label, const std::optional<BonesKeyFrame>& channel) {
				ParserLog::trace_stream() << "     |- " << std::left << std::setw(8) << label
					<< ": " << frame_count(channel) << " keyframe(s)";

				if (channel.has_value() && !channel->bone.empty()) {
					const auto& first = channel->bone.front();
					const auto& last = channel->bone.back();
					ParserLog::trace_stream() << " [first=" << first.first << ", last=" << last.first
						<< ", lerp=" << lerp_mode_to_string(first.second.lerp_mode) << "]";
				}
				ParserLog::trace_stream() << '\n';
				};

			ParserLog::trace_stream() << "  |- Bone: " << boneName << '\n';
			log_channel("rotation", rotation);
			log_channel("position", position);
			log_channel("scale", scale);
		};

	auto log_animation_footer = [&](const std::string& animName,
		const std::optional<TimeLine>& timeline,
		const std::optional<Effects>& effects) {
			if (!isVerbose()) {
				return;
			}

			ParserLog::trace_stream() << "  |- timeline      : "
				<< (timeline.has_value() ? timeline->times.size() : 0) << " event group(s)\n";
			ParserLog::trace_stream() << "  `- sound effects : "
				<< (effects.has_value() ? effects->effects.size() : 0) << " item(s)\n";
			ParserLog::trace_stream() << "[ANIMATION DONE] " << animName << "\n";
		};

	// 创建根 JSON 对象
	json root = json::object();
	root["format_version"] = "1.8.0";
	OrderedObjectBuilder animationsDesc;

	uint32_t animCount = reader.readCount();
	for (uint32_t anim = 0; anim < animCount; ++anim) {
		// 读取动画名称 (使用 Varint 长度)
		std::string animName = reader.readString();
		json animObj = reservedObject(10);

		// 读取动画长度 "animation_length"
		float animLen = reader.readFloat(true) / 20;
		if (std::isfinite(animLen)) {
			animObj["animation_length"] = animLen;
		}


		// 是否循环 "loop"
		LoopMode loop = static_cast<LoopMode>(reader.readU32(3));
		if (loop == LoopMode::LOOP) {
			animObj["loop"] = true;
		}
		else if (loop == LoopMode::HOLD_ON_LAST_FRAME) {
			animObj["loop"] = "hold_on_last_frame";
		}

		if (m_format >= 10) {
			auto readOptionalMolang = [&](const char* key) {
				if (!reader.readBool()) {
					return;
				}
				const auto type = reader.readU32(2);
				if (type == 1) {
					animObj[key] = reader.readFloat();
				}
				else if (type == 2) {
					animObj[key] = reader.readString();
				}
				else if (type != 0) {
					throw ParserUnknownField();
				}
			};
			readOptionalMolang("start_delay");
			readOptionalMolang("loop_delay");
			readOptionalMolang("blend_weight");
			if (reader.readBool()) {
				animObj["override_previous_animation"] = reader.readBool();
			}
		}

		// 读取 Bone 数量 (Varint) "bones"
		uint32_t boneCount = reader.readCount();
		log_animation_header(animName, animLen, loop, boneCount);
		OrderedObjectBuilder bonesObj;

		auto molangToJson = [](const MolangPair& mp) -> json {
			// 检查三个元素是否类型相同且值一致
			if (mp.m[0].index() == mp.m[1].index() && mp.m[1].index() == mp.m[2].index()) {
				if (std::holds_alternative<float>(mp.m[0])) {
					float f0 = std::get<float>(mp.m[0]);
					float f1 = std::get<float>(mp.m[1]);
					float f2 = std::get<float>(mp.m[2]);
					if (std::abs(f0 - f1) < 1e-6f && std::abs(f1 - f2) < 1e-6f) {
						return (std::abs(f0) < 1e-6f) ? 0.0f : f0; // 统一 0.0
					}
				}
				else if (std::holds_alternative<std::string>(mp.m[0])) {
					const auto& s0 = std::get<std::string>(mp.m[0]);
					if (s0 == std::get<std::string>(mp.m[1]) && s0 == std::get<std::string>(mp.m[2])) {
						return s0;
					}
				}
			}

			// 无法化简，则构建数组
			json arr = json::array();
			for (int i = 0; i < 3; i++) {
				std::visit([&arr](auto&& arg) {
					using T = std::decay_t<decltype(arg)>;
					if constexpr (std::is_same_v<T, float>) {
						arr.push_back((std::abs(arg) < 1e-6f) ? 0.0f : arg);
					}
					else {
						arr.push_back(arg);
					}
					}, mp.m[i]);
			}
			return arr;
			};

		// 2. 优化后的 channelToJson 解析
		auto channelToJson = [&molangToJson](const std::optional<BonesKeyFrame>& channel) -> json {
			if (!channel.has_value() || channel->bone.empty()) return nullptr;

			// 如果只有一个关键帧，直接返回
			if (channel->bone.size() == 1 && channel->bone[0].first == 0.0f &&
				!channel->bone[0].second.pre.has_value() &&
				channel->bone[0].second.lerp_mode == LerpMode::NONE) {
				return molangToJson(channel->bone[0].second.post);
			}

			json keyframes = json::object();

			// magic things
			using base_vector_t = std::vector<std::pair<const std::string, json>>;
			auto& vec = static_cast<base_vector_t&>(keyframes.get_ref<json::object_t&>());

			vec.reserve(channel->bone.size());
			for (const auto& kf_pair : channel->bone) {
				float time = kf_pair.first;
				const Keyframe& kf = kf_pair.second;
				auto t_str = timeKey(time);
				json val;
				if (!kf.pre.has_value() && kf.lerp_mode == LerpMode::NONE) {
					val = molangToJson(kf.post);
				}
				else {
					json kfData = reservedObject(3);
					if (kf.pre.has_value()) {
						kfData["post"] = molangToJson(kf.post);
						kfData["pre"] = molangToJson(kf.pre.value());
					}
					else {
						kfData["post"] = molangToJson(kf.post);
					}

					if (kf.lerp_mode == LerpMode::LINEAR) {
						kfData["lerp_mode"] = "linear";
					}
					else if (kf.lerp_mode == LerpMode::CATMULLROM) {
						kfData["lerp_mode"] = "catmullrom";
					}
					val = std::move(kfData);
				}

				if (!vec.empty() && vec.back().first == t_str) {
					vec.back().second = std::move(val);
				}
				else {
					vec.emplace_back(std::move(t_str), std::move(val));
				}
			}
			return keyframes;
			};

		for (uint32_t i = 0; i < boneCount; ++i) {
			const auto boneNameValue = reader.readString();
			json boneData = reservedObject(3);

			auto rotation = parseChannel(reader);
			auto position = parseChannel(reader);
			auto scale = parseChannel(reader);
			log_bone_summary(boneNameValue, rotation, position, scale);

			json rotJson = channelToJson(rotation);
			if (!rotJson.is_null()) boneData["rotation"] = std::move(rotJson);

			json posJson = channelToJson(position);
			if (!posJson.is_null()) boneData["position"] = std::move(posJson);

			json scaleJson = channelToJson(scale);
			if (!scaleJson.is_null()) boneData["scale"] = std::move(scaleJson);

			if (!boneData.empty()) {
				bonesObj.set(boneNameValue, std::move(boneData));
			}
		}

		if (!bonesObj.empty()) {
			animObj["bones"] = bonesObj.take();
		}

		auto tl = parseTimeLine(reader);
		if (tl.has_value() && !tl->times.empty()) {
			json tlObj = json::object();
			for (const auto& [time, events] : tl->times) {
				auto& target = tlObj[timeKey(time)];
				if (target.is_null()) target = json::array();
				for (const auto& event : events) target.push_back(event);
			}
			animObj["timeline"] = std::move(tlObj);
		}

		if (m_format >= 11) {
			auto sound_effects = parseEffect(reader);

			if (sound_effects.has_value() && !sound_effects->effects.empty()) {
				json efObj = json::object();
				for (const auto& [time, effect] : sound_effects->effects) {
					auto& target = efObj[timeKey(time)];
					json item = { { "effect", effect } };
					if (target.is_null()) target = std::move(item);
					else {
						if (!target.is_array()) target = json::array({ target });
						target.push_back(std::move(item));
					}
				}
				animObj["sound_effects"] = std::move(efObj);
			}
			log_animation_footer(animName, tl, sound_effects);
		}
		else {
			log_animation_footer(animName, tl, std::nullopt);
		}

		animationsDesc.set(std::move(animName), std::move(animObj));

	}


	if (!animationsDesc.empty()) {
		root["animations"] = animationsDesc.take();
	}

	std::string result;
	if (this->isFormatJson())
	{
		result = root.dump(4, ' ', false, json::error_handler_t::replace);
	}
	else
	{
		result = root.dump(-1, ' ', false, json::error_handler_t::replace);
	}

	std::vector<uint8_t> animData(result.begin(), result.end());
	return animData;
}

std::vector<uint8_t> YSMParserV3::ParseAnimationControllers(BufferReader& reader)
{
	auto log_controller_header = [&](const std::string& controllerName, const std::string& animName, uint32_t statesCount, const std::string& initialState) {
		if (!isVerbose()) {
			return;
		}

		ParserLog::trace_stream() << "\n[CONTROLLER] "
			<< (animName.empty() ? "<unnamed>" : animName);
		if (!controllerName.empty()) {
			ParserLog::trace_stream() << "  <" << controllerName << '>';
		}
		ParserLog::trace_stream() << '\n';
		ParserLog::trace_stream() << "  |- states        : " << statesCount << '\n';
		ParserLog::trace_stream() << "  `- initial state : " << (initialState.empty() ? "<none>" : initialState) << '\n';
		};

	auto log_state_block = [&](const std::string& stateName,
		const nlohmann::json* animations,
		const nlohmann::json* transitions,
		const nlohmann::json* onEntry,
		const nlohmann::json* onExit,
		const std::optional<float>& blendValue,
		const nlohmann::json* blendTransitions,
		bool shortestPath) {
			if (!isVerbose()) {
				return;
			}

			ParserLog::trace_stream() << "  |- State: " << stateName << '\n';
			if (animations != nullptr && !animations->empty()) {
				ParserLog::trace_stream() << Images::indent_multiline("     animations:\n" + animations->dump(2, ' ', false) + '\n', "     ");
			}
			if (transitions != nullptr && !transitions->empty()) {
				ParserLog::trace_stream() << Images::indent_multiline("     transitions:\n" + transitions->dump(2, ' ', false) + '\n', "     ");
			}
			if (onEntry != nullptr && !onEntry->empty()) {
				ParserLog::trace_stream() << Images::indent_multiline("     on_entry:\n" + onEntry->dump(2, ' ', false) + '\n', "     ");
			}
			if (onExit != nullptr && !onExit->empty()) {
				ParserLog::trace_stream() << Images::indent_multiline("     on_exit:\n" + onExit->dump(2, ' ', false) + '\n', "     ");
			}
			if (blendValue.has_value()) {
				ParserLog::trace_stream() << "     blend_transition: " << blendValue.value() << '\n';
			}
			if (blendTransitions != nullptr && !blendTransitions->empty()) {
				ParserLog::trace_stream() << Images::indent_multiline("     blend_transitions:\n" + blendTransitions->dump(2, ' ', false) + '\n', "     ");
			}
			if (shortestPath) {
				ParserLog::trace_stream() << "     blend_via_shortest_path: true\n";
			}
		};


	using namespace nlohmann;
	// 创建根 JSON 对象
	json root = json::object();
	root["format_version"] = "1.19.0";



	OrderedObjectBuilder controllers;

	// 读取控制器数量
	uint32_t animCount = reader.readCount();
	for (uint32_t anim = 0; anim < animCount; ++anim) {
		std::string animName = reader.readString();
		json controllerData = reservedObject(2);

		// 读取 initial_state (可能为空)
		std::string initialState = reader.readString();
		if (!initialState.empty()) {
			controllerData["initial_state"] = initialState;
		}

		OrderedObjectBuilder statesData;
		uint32_t statesCount = reader.readCount();
		// log_controller_header(controllerName, animName, statesCount, initialState);
		//ParserLog::tracef("statesCount=%i, 0x%08zX\n", statesCount, reader.offset);

		for (uint32_t i = 0; i < statesCount; i++) {
			std::string stateName = reader.readString(); // 例如 "default", "挥剑1"
			//ParserLog::tracef("stateName=%s, 0x%08zX\n", stateName.c_str(), reader.offset);
			json stateObj = reservedObject(10);
			json debugAnimations = json::array();
			json debugTransitions = json::array();
			json debugOnEntry = json::array();
			json debugOnExit = json::array();
			json debugBlendTransitions = json::object();
			std::optional<float> debugBlendValue;
			bool debugShortestPath = false;

			// 1. 解析 Animations
			uint32_t animationsSize = reader.readCount();
			//ParserLog::tracef("animationsSize=%i, 0x%08zX\n", animationsSize, reader.offset);
			if (animationsSize > 0) {
				json animArray = json::array();
				for (uint32_t j = 0; j < animationsSize; j++) {
					std::string ak = reader.readString();
					std::string av = reader.readString();
					//ParserLog::tracef("ak=%s, av=%s, 0x%08zX\n", ak.c_str(), av.c_str(), reader.offset);
					if (av.empty()) {
						animArray.push_back(ak);
					}
					else {
						json animItem = json::object();
						animItem[ak] = av;
						animArray.push_back(std::move(animItem));
					}
				}
				if (isVerbose()) {
					debugAnimations = animArray;
				}
				stateObj["animations"] = std::move(animArray);
			}

			//  Transitions
			uint32_t transitionsSize = reader.readCount();
			if (transitionsSize > 0) {
				json transArray = json::array();
				for (uint32_t j = 0; j < transitionsSize; j++) {
					std::string tk = reader.readString();
					std::string tv = reader.readString();

					json transItem = json::object();
					transItem[tk] = tv;
					transArray.push_back(std::move(transItem));
				}
				if (isVerbose()) {
					debugTransitions = transArray;
				}
				stateObj["transitions"] = std::move(transArray);
			}

			ParserLog::tracef("unk flag1 at: 0x%08zX\n", reader.offset);
			// on_entry
			uint32_t onEntryCount = reader.readCount();
			if (onEntryCount > 0) {
				json entryArray = json::array();
				for (uint32_t j = 0; j < onEntryCount; j++) {
					entryArray.push_back(reader.readString());
				}
				if (isVerbose()) {
					debugOnEntry = entryArray;
				}
				stateObj["on_entry"] = std::move(entryArray);
			}

			//  on_exit
			uint32_t onExitCount = reader.readCount();
			if (onExitCount > 0) {
				json exitArray = json::array();
				for (uint32_t j = 0; j < onExitCount; j++) {
					exitArray.push_back(reader.readString());
				}
				if (isVerbose()) {
					debugOnExit = exitArray;
				}
				stateObj["on_exit"] = std::move(exitArray);
			}

			// blend_transitions
			if (m_format < 15 || reader.readBool()) {
				float blendVal = reader.readFloat();
				stateObj["blend_transition"] = blendVal;
				debugBlendValue = blendVal;
			}
			else {
				uint32_t blend_transitions_count = reader.readCount();
				if (blend_transitions_count > 0) {
					json blendObj = json::object();
					for (uint32_t j = 0; j < blend_transitions_count; j++) {
						float bk = reader.readFloat();
						float bv = reader.readFloat();
						const auto key = timeKey(bk);
						if (blendObj.contains(key)) throw std::runtime_error("Duplicate blend point");
						blendObj[key] = bv;
					}
					if (isVerbose()) {
						debugBlendTransitions = blendObj;
					}
					stateObj["blend_transition"] = std::move(blendObj);
				}
			}

			// 6. 解析 blend_via_shortest_path
			if (reader.readBool()) {
				stateObj["blend_via_shortest_path"] = true;
				debugShortestPath = true;
			}


			if (m_format >= 28) {
				uint32_t soundEffectsCount = reader.readCount();
				if (soundEffectsCount > 0) {
					json soundEffectsArray = json::array();
					for (uint32_t j = 0; j < soundEffectsCount; j++) {
						std::string effectName = reader.readString();
						json effectItem = json::object();
						effectItem["effect"] = effectName;
						soundEffectsArray.push_back(std::move(effectItem));
					}
					stateObj["sound_effects"] = std::move(soundEffectsArray);
				}
			}




			ParserLog::tracef("end at: 0x%08zX\n", reader.offset);
			log_state_block(stateName,
				debugAnimations.empty() ? nullptr : &debugAnimations,
				debugTransitions.empty() ? nullptr : &debugTransitions,
				debugOnEntry.empty() ? nullptr : &debugOnEntry,
				debugOnExit.empty() ? nullptr : &debugOnExit,
				debugBlendValue,
				debugBlendTransitions.empty() ? nullptr : &debugBlendTransitions,
				debugShortestPath);

			// 将当前 state 添加到 states 列表
			statesData.set(stateName, std::move(stateObj));
		}

		// 挂载 states 并存入 controller 列表
		controllerData["states"] = statesData.take();
		controllers.set(std::move(animName), std::move(controllerData));
	}

	root["animation_controllers"] = controllers.take();

	std::string result;
	if (this->isFormatJson())
	{
		result = root.dump(4, ' ', false, json::error_handler_t::replace);
	}
	else
	{
		result = root.dump(-1, ' ', false, json::error_handler_t::replace);
	}
	std::vector<uint8_t> data(result.begin(), result.end());

	return data;
}

namespace {
using OrderedJson = nlohmann::ordered_json;

static std::vector<uint8_t> jsonBytes(const OrderedJson& value, bool pretty) {
	const auto text = value.dump(pretty ? 4 : -1);
	return { text.begin(), text.end() };
}

template <typename Key, typename ReadKey, typename ReadValue>
void readMap(BufferReader& reader, ReadKey readKey, ReadValue readValue) {
	std::unordered_set<Key> keys;
	for (auto n = reader.readCount(); n; --n) {
		auto key = readKey();
		if (!keys.insert(key).second) throw std::runtime_error("Duplicate map key at byte " + std::to_string(reader.offset));
		readValue(std::move(key));
	}
}

template <typename ReadValue>
void readNamed(BufferReader& reader, ReadValue readValue) {
	readMap<std::string>(reader, [&] { return reader.readString(); }, readValue);
}

template <typename ReadValue>
void readSlots(BufferReader& reader, uint32_t limit, ReadValue readValue) {
	readMap<uint32_t>(reader, [&] {
		const auto id = reader.readU32(limit);
		if (!id) throw ParserUnknownField();
		return id;
	}, readValue);
}

OrderedJson readPairs(BufferReader& reader) {
	OrderedObjectBuilder pairs;
	readNamed(reader, [&](std::string key) { pairs.set(std::move(key), reader.readString()); });
	return pairs.take();
}

constexpr const char* modelSlots[] = { "", "main", "arm", "arrow" };
constexpr const char* animationSlots[] = { "", "main", "arm", "extra", "tac", "arrow", "carryon", "parcool",
	"swem", "slashblade", "tlm", "fp_arm", "immersive_melodies", "irons_spell_books" };

std::string legacyTextureName(uint32_t format, std::string name) {
	if (format == 1 && name.ends_with(".png")) {
		if (name == "arrow.png") return "/ARROW\\";
		name.resize(name.size() - 4);
	}
	return name;
}
}

YSMParserV3::Asset YSMParserV3::parseAsset(BufferReader& reader, std::string name, Bytes (YSMParserV3::*body)(BufferReader&)) {
	Asset asset;
	asset.name = std::move(name);
	if (m_format >= 19) asset.hash = reader.readStringBytes();
	asset.data = (this->*body)(reader);
	return asset;
}

YSMParserV3::Image YSMParserV3::parseImage(BufferReader& reader, bool withHash) {
	Image image;
	if (withHash) image.hash = reader.readStringBytes();
	image.data = reader.readByteSequence(66u << 20);
	image.width = reader.readU32();
	image.height = reader.readU32();
	YSMV3::validateImageSize(image.width, image.height);
	if (m_format >= 23) {
		image.encoding = reader.readU32(5);
		image.frames = reader.readU32();
		if (!image.encoding || image.frames != 1) throw std::runtime_error("Unsupported image encoding or frame count");
	}
	if (image.encoding == 1) {
		if (image.data.size() != uint64_t(image.width) * image.height * 4)
			throw std::runtime_error("Invalid RGBA payload size");
	} else {
		const auto info = YSMV3::encodedImageInfo(image.data);
		if (info.format != image.encoding || info.width != image.width || info.height != image.height)
			throw std::runtime_error("Inconsistent image metadata at byte " + std::to_string(reader.offset));
	}
	return image;
}

void YSMParserV3::parseImages(BufferReader& reader, std::vector<Image>& images) {
	readNamed(reader, [&](std::string name) {
		auto image = parseImage(reader, false);
		image.name = std::move(name);
		images.push_back(std::move(image));
	});
}

YSMParserV3::Texture YSMParserV3::parseTexture(BufferReader& reader, std::string name) {
	Texture texture;
	texture.uv = parseImage(reader, m_format >= 19);
	texture.uv.name = std::move(name);
	if (m_format >= 3) readSlots(reader, 2, [&](uint32_t type) {
		(type == 1 ? texture.normal : texture.specular) = parseImage(reader, m_format >= 19);
	});
	return texture;
}

void YSMParserV3::parseCommonAssets(BufferReader& reader) {
	auto group = [&](std::vector<Asset>& files, auto parseBody) {
		std::unordered_map<std::string, size_t> indices;
		readNamed(reader, [&](std::string name) {
			Asset file;
			if (m_format >= 19) file.hash = reader.readStringBytes();
			else indices.emplace(name, files.size());
			file.name = std::move(name);
			file.data = parseBody(file.name);
			files.push_back(std::move(file));
		});
		if (m_format < 19) {
			readNamed(reader, [&](const std::string& name) {
				auto hash = reader.readStringBytes();
				if (auto it = indices.find(name); it != indices.end()) files[it->second].hash = std::move(hash);
			});
		}
	};
	if (m_format >= 11) group(m_project.sounds, [&](const std::string& name) {
		if (name.empty()) throw std::runtime_error("Empty sound name");
		auto sound = reader.readByteSequence(4u << 20);
		if (sound.size() < 4 || std::memcmp(sound.data(), "OggS", 4) != 0)
			ParserLog::warn("Unrecognized sound, preserving original bytes: " + name);
		return sound;
	});
	if (m_format >= 16) group(m_project.functions, [&](const std::string&) {
		const auto text = reader.readString();
		return Bytes(text.begin(), text.end());
	});
	if (m_format >= 18) group(m_project.languages, [&](const std::string&) {
		return jsonBytes(readPairs(reader), isFormatJson());
	});
}

void YSMParserV3::deserializeLegacy(BufferReader& reader) {
	auto& project = m_project;
	project.hasPlayer = true;
	for (auto n = reader.readCount(); n; --n) {
		if (!reader.readU32(3)) throw ParserUnknownField();
	}
	readSlots(reader, 3, [&](uint32_t id) {
		if (!reader.readBool()) return;
		auto model = parseAsset(reader, modelSlots[id], &YSMParserV3::ParseModels);
		if (id == 3) project.arrow.model = std::move(model);
		else project.models.push_back(std::move(model));
	});
	readSlots(reader, 11, [&](uint32_t id) {
		if (!reader.readBool()) return;
		auto anim = parseAsset(reader, animationSlots[id], &YSMParserV3::ParseAnimations);
		if (id == 5) project.arrow.animation = std::move(anim);
		else project.animations.push_back(std::move(anim));
	});
	if (m_format >= 10) {
		std::vector<std::optional<Asset>> slots;
		for (auto n = reader.readCount(); n; --n) {
			auto& slot = slots.emplace_back();
			if (reader.readBool()) slot = parseAsset(reader, {}, &YSMParserV3::ParseAnimationControllers);
		}
		size_t index = 0;
		readNamed(reader, [&](std::string name) {
			auto hash = reader.readStringBytes();
			if (index == slots.size()) throw std::runtime_error("Extra legacy controller name");
			auto& slot = slots[index++];
			if (!slot) return;
			slot->name = std::move(name);
			slot->hash = std::move(hash);
			project.controllers.push_back(std::move(*slot));
		});
		if (index != slots.size()) throw std::runtime_error("Missing legacy controller name");
	}
	std::unordered_map<std::string, size_t> textureIndex;
	readNamed(reader, [&](std::string name) {
		name = legacyTextureName(m_format, std::move(name));
		if (m_format < 3 && !reader.readBool()) throw std::runtime_error("Missing legacy texture");
		if (name == "/ARROW\\") project.arrow.texture = parseTexture(reader, "arrow");
		else {
			textureIndex.emplace(name, project.textures.size());
			project.textures.push_back(parseTexture(reader, std::move(name)));
		}
	});
	parseCommonAssets(reader);
	if (m_format >= 4) parseImages(reader, project.avatars);
	auto hashes = [&](std::vector<Asset>& files, std::optional<Asset>& arrow, const auto& slots, uint32_t maxId) {
		readSlots(reader, maxId, [&](uint32_t id) {
			const auto hash = reader.readStringBytes();
			if (arrow && arrow->name == slots[id]) arrow->hash = hash;
			for (auto& asset : files) if (asset.name == slots[id]) asset.hash = hash;
		});
	};
	hashes(project.models, project.arrow.model, modelSlots, 3);
	hashes(project.animations, project.arrow.animation, animationSlots, 11);
	readNamed(reader, [&](std::string name) {
		name = legacyTextureName(m_format, std::move(name));
		Texture* texture = nullptr;
		if (name == "/ARROW\\" && project.arrow.texture) texture = &*project.arrow.texture;
		else if (auto it = textureIndex.find(name); it != textureIndex.end()) texture = &project.textures[it->second];
		auto hash = reader.readStringBytes();
		if (texture) texture->uv.hash = std::move(hash);
		if (m_format >= 3) readSlots(reader, 2, [&](uint32_t layer) {
			auto layerHash = reader.readStringBytes();
			if (!texture) return;
			auto& image = layer == 1 ? texture->normal : texture->specular;
			if (image) image->hash = std::move(layerHash);
		});
	});
}

void YSMParserV3::deserializeModern(BufferReader& reader) {
	auto& project = m_project;
	parseCommonAssets(reader);
	auto group = [&](std::vector<Replacement>& items) {
		auto parseItem = [&](std::string name) {
			auto& item = items.emplace_back();
			item.key = std::move(name);
			if (reader.readBool()) item.animation = parseAsset(reader, {}, &YSMParserV3::ParseAnimations);
			if (m_format >= 22 && reader.readBool()) item.controller = parseAsset(reader, {}, &YSMParserV3::ParseAnimationControllers);
			item.texture = parseTexture(reader, {});
			item.model = parseAsset(reader, {}, &YSMParserV3::ParseModels);
			if (m_format >= 27) {
				for (auto n = reader.readCount(); n; --n) item.match.push_back(reader.readString());
			}
		};
		if (m_format < 27) readNamed(reader, parseItem);
		else {
			for (auto n = reader.readCount(); n; --n) parseItem({});
		}
	};
	if (m_format >= 27) {
		group(project.vehicles);
		group(project.projectiles);
	} else {
		group(project.projectiles);
		if (m_format >= 21) group(project.vehicles);
	}
	project.hasPlayer = reader.readBool();
	if (!project.hasPlayer) return;
	readSlots(reader, 13, [&](uint32_t id) {
		if (id == 5) throw ParserUnknownField();
		project.animations.push_back(parseAsset(reader, animationSlots[id], &YSMParserV3::ParseAnimations));
	});
	readNamed(reader, [&](std::string name) {
		project.controllers.push_back(parseAsset(reader, std::move(name), &YSMParserV3::ParseAnimationControllers));
	});
	readNamed(reader, [&](std::string name) { project.textures.push_back(parseTexture(reader, std::move(name))); });
	readSlots(reader, 2, [&](uint32_t id) {
		project.models.push_back(parseAsset(reader, modelSlots[id], &YSMParserV3::ParseModels));
	});
}

void YSMParserV3::ParseYSMJson(BufferReader& reader) {
	auto& project = m_project;
	project.hash = reader.readStringBytes();
	if (project.hash.size() != 32 || project.hash.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
		throw std::runtime_error("Invalid model hash");
	const bool hasInfo = m_format >= 19 || (m_format >= 2 && reader.readBool());
	if (hasInfo) {
		auto& root = project.manifest;
		root["spec"] = 2;
		if (reader.readBool()) {
			auto& metadata = root["metadata"];
			metadata["name"] = reader.readString();
			metadata["tips"] = reader.readString();
			metadata["license"]["type"] = reader.readString();
			metadata["license"]["desc"] = reader.readString();
			for (auto n = reader.readCount(4); n; --n) {
				Json author;
				author["name"] = reader.readString();
				author["role"] = reader.readString();
				auto contacts = readPairs(reader);
				if (!contacts.empty()) author["contact"] = std::move(contacts);
				author["comment"] = reader.readString();
				metadata["authors"].push_back(std::move(author));
			}
			auto links = readPairs(reader);
			if (!links.empty()) metadata["link"] = std::move(links);
		}
		auto& props = root["properties"];
		props["height_scale"] = reader.readFloat();
		props["width_scale"] = reader.readFloat();
		auto extras = readPairs(reader);
		if (!extras.empty()) props["extra_animation"] = std::move(extras);
		if (m_format >= 12) {
			for (auto n = reader.readCount(); n; --n) {
				Json button;
				button["id"] = reader.readString();
				button["name"] = reader.readString();
				if (auto sound = reader.readString(); !sound.empty()) button["sound"] = std::move(sound);
				for (auto count = reader.readCount(); count; --count) {
					Json form;
					for (const char* key : { "type", "title", "description", "value" }) form[key] = reader.readString();
					const auto step = reader.readFloat();
					const auto min = reader.readFloat();
					const auto max = reader.readFloat();
					if (form["type"] == "range" || step != 1 || min != 0 || max != 100) {
						form["step"] = step;
						form["min"] = min;
						form["max"] = max;
					}
					auto labels = readPairs(reader);
					if (!labels.empty()) form["labels"] = std::move(labels);
					button["config_forms"].push_back(std::move(form));
				}
				props["extra_animation_buttons"].push_back(std::move(button));
			}
			for (auto n = reader.readCount(); n; --n) {
				Json group;
				group["id"] = reader.readString();
				group["extra_animation"] = readPairs(reader);
				props["extra_animation_classify"].push_back(std::move(group));
			}
		}
		for (const char* key : { "default_texture", "preview_animation" }) {
			if (auto value = reader.readString(); !value.empty()) props[key] = std::move(value);
		}
		props["free"] = reader.readBool();
		if (m_format >= 8) props["render_layers_first"] = reader.readBool();
		if (m_format >= 13) props["force_culling"] = reader.readBool();
		if (m_format >= 14) props["disable_preview_rotation"] = reader.readBool();
		if (m_format >= 17) props["gui_no_lighting"] = reader.readBool();
		if (m_format >= 32) props["merge_multiline_expr"] = reader.readBool();
		if (m_format >= 20) {
			for (const char* key : { "gui_foreground", "gui_background" }) {
				if (auto value = reader.readString(); !value.empty()) props[key] = std::move(value);
			}
		}
		if (m_format >= 19) parseImages(reader, project.avatars);
		if (m_format >= 20) parseImages(reader, project.backgrounds);
		if (m_format >= 27) {
			project.originVersion = reader.readU32();
			props["origin_ver"] = std::to_string(project.originVersion ? project.originVersion : m_format);
		}
		clean_json_floats(props);
	}
	if (m_format >= 6 && reader.readBool()) {
		project.exportInfo["random"] = reader.readString();
		project.exportInfo["timestamp"] = reader.readVarint();
		project.exportInfo["extra"] = reader.readString();
	}
	if (m_format >= 19) project.orderInfo = reader.readString();
}

void YSMParserV3::deserialize(const uint8_t* bufferData, size_t size) {
	BufferReader reader{ bufferData, size };
	m_files.clear();
	m_project = {};
	m_format = reader.readDword();
	if (m_format < 1 || m_format > 32) throw ParserUnSupportVersionException();
	ParserLog::info("format " + std::to_string(m_format));
	if (m_format < 19) deserializeLegacy(reader);
	else deserializeModern(reader);
	ParseYSMJson(reader);
	if (!reader.isEOF()) throw std::runtime_error("Unexpected trailing data at byte " + std::to_string(reader.offset));
	buildProject();
}

void YSMParserV3::parse()
{
	using namespace MemoryUtils;
	static std::once_flag fpng_init_flag;
	std::call_once(fpng_init_flag, [] { fpng::fpng_init(); });
	auto ip = m_buffer.get();
	if (!ip || m_size < 78 || m_size > (66u << 20) || std::memcmp(ip, "\xef\xbb\xbfYSGP", 7) != 0)
		throw ParserInvalidFileFormatException();
	const auto end = ip + std::min<size_t>(m_size - 64 - 4 - 2, (16u << 20) + 1);
	const auto terminator = std::find(ip + 7, end, '\0');
	if (terminator == end || static_cast<size_t>(ip + m_size - 64 - (terminator + 1)) < 4)
		throw ParserInvalidFileFormatException();
	// Read Key, IV and FileHash from the end of the file
	char* ptrFileTail = ip + m_size - 64;
	static_assert(sizeof(m_key) + sizeof(m_iv) + sizeof(m_fileHash) == 64, "Tail data size mismatch");
	std::copy(ptrFileTail, ptrFileTail + m_key.size(), m_key.begin());
	ptrFileTail += m_key.size();
	std::copy(ptrFileTail, ptrFileTail + m_iv.size(), m_iv.begin());
	ptrFileTail += m_iv.size();
	m_fileHash = readLE<uint64_t>(ptrFileTail, 0);

	// Parse binaryData
	char* ptrBinaryData = terminator + 1;
	uint32_t crypto = readLE<uint32_t>(ptrBinaryData, 0);
	if (crypto != 3) throw ParserInvalidFileFormatException();
	ptrBinaryData += sizeof(uint32_t);

	// Verify File
	uint64_t file_hash = CityHash64WithSeed(
		reinterpret_cast<const char*>(ip),
		(m_size - sizeof(m_fileHash)),
		SEED_FILE_VERIFICATION
	);
	if (file_hash != m_fileHash) throw ParserCorruptedDataException();

	m_binaryData.assign(ptrBinaryData, ip + m_size - 64);

	// Decrypt BinaryData
	if (m_binaryData.empty()) throw ParserCorruptedDataException();
	std::vector<uint8_t> chacha_decrypted = CryptoUtils::ModifiedChaChaDecrypt(m_binaryData, m_key.data(), m_iv.data(), SEED_RES_VERIFICATION);
	std::vector<uint8_t> xorred_data = CryptoUtils::MT19937Xor_Decrypt(chacha_decrypted, m_key.data(), m_iv.data());

	// Parse Decrypted Data
	// First two bytes is Nonce length
	uint16_t n = static_cast<uint16_t>(xorred_data[0]) | (static_cast<uint16_t>(xorred_data[1]) << 8);
	n &= 0x3ff;
	if (n + 2u >= xorred_data.size()) throw ParserCorruptedDataException();
	m_decrypted.assign(xorred_data.begin() + 2 + n, xorred_data.end());

	// m_decrypted need to be decompressed by ZSTD.


	m_decompressed = CryptoUtils::DecompressZstd(m_decrypted);


	// Start Parse Files
	deserialize(m_decompressed.data(), m_decompressed.size());
}

static void saveFile(const std::filesystem::path& filePath, const std::vector<uint8_t>& data) {
	// 直接使用 filesystem::path，确保 Windows 下由宽字符路径打开。
	if (filePath.has_parent_path()) {
		std::filesystem::create_directories(filePath.parent_path());
	}

	// 2. 直接把 path 对象传给 ofstream
	// 在 Windows 下，这会调用 _wstring 版本的打开函数，彻底解决路径乱码
	std::ofstream outFile(filePath, std::ios::out | std::ios::binary);

	if (outFile.is_open()) {
		outFile.write(reinterpret_cast<const char*>(data.data()), data.size());
		outFile.close();

		ParserLog::trace_stream() << "[EXPORT] " << PathUtils::path_to_utf8(filePath)
			<< "  (" << data.size() << " bytes)" << std::endl;
	}
	else {
		ParserLog::warn("Failed to open file: " + PathUtils::path_to_utf8(filePath));
		throw ParserPathNotSupported();
	}
}

namespace {
std::string foldPath(std::string value) {
	for (auto& c : value) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
	return value;
}

std::string resourcePath(std::string folder, std::string name, const std::string& extension, bool flat) {
	std::replace(name.begin(), name.end(), '\\', '/');
	if (name.starts_with('/') || (name.size() >= 2 && name[1] == ':')) throw ParserPathNotSupported();
	if (flat) folder.clear();
	else if (!folder.empty()) {
		folder += '/';
		if (foldPath(name).starts_with(folder)) name.erase(0, folder.size());
	}
	std::string path = folder;
	size_t start = 0;
	for (;;) {
		auto end = name.find('/', start);
		auto part = name.substr(start, end - start);
		if (part == "..") throw ParserPathNotSupported();
		if (end == std::string::npos) {
			if (foldPath(part).ends_with(extension)) part.resize(part.size() - extension.size());
			return path + sanitizeWindowsFilename(part) + extension;
		}
		if (!flat && !part.empty() && part != ".") path += sanitizeWindowsFilename(part) + '/';
		start = end + 1;
	}
}

std::string printableHash(const std::string& bytes) {
	if (bytes.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) return bytes;
	constexpr char digits[] = "0123456789abcdef";
	std::string text;
	for (const unsigned char byte : bytes) {
		text += digits[byte >> 4];
		text += digits[byte & 15];
	}
	return text;
}
}

void YSMParserV3::buildProject() {
	auto& project = m_project;
	const bool flat = project.manifest.is_null();
	const bool useProjectileJson = m_format >= 26;
	const auto canonicalEntityKey = [](std::string key) {
		if (key.find(':') != std::string::npos) return key;
		static const std::unordered_set<std::string> vanilla = {
			"arrow", "trident", "fishing_bobber", "firework_rocket", "snowball", "egg", "potion",
			"boat", "chest_boat", "minecart", "chest_minecart", "horse"
		};
		return vanilla.contains(key) ? "minecraft:" + key : key;
	};
	Json& root = flat ? project.legacyInfo : project.manifest;
	if (root.is_null()) root = Json::object();
	Json files = Json::object();
	Json source = { { "format", m_format }, { "hash", project.hash } };
	if (!project.exportInfo.is_null()) source["export_info"] = project.exportInfo;
	if (!project.orderInfo.empty()) source["order_info"] = project.orderInfo;
	std::unordered_set<std::string> paths = { "ysm.json", "info.json" };
	auto add = [&](Asset& file, const std::string& folder, const std::string& name, const std::string& extension) {
		const auto base = resourcePath(folder, name, extension, flat);
		std::string path = base;
		for (unsigned i = 2; !paths.insert(foldPath(path)).second; ++i)
			path = base.substr(0, base.size() - extension.size()) + "_" + std::to_string(i) + extension;
		if (!file.hash.empty()) source["source_hashes"][path] = printableHash(file.hash);
		m_files.emplace_back(path, std::move(file.data));
		return path;
	};
	auto addImage = [&](Image& image, const std::string& folder, std::string name) {
		static constexpr const char* extensions[] = { "", ".png", ".png", ".jpg", ".webp", ".avif" };
		if (image.encoding == 1) {
			Bytes png;
			if (!fpng::fpng_encode_image_to_memory(image.data.data(), image.width, image.height, 4, png))
				throw std::runtime_error("Could not encode RGBA image " + name);
			image.data = std::move(png);
		}
		const auto dot = name.find_last_of('.');
		if (dot != std::string::npos) {
			const auto ext = foldPath(name.substr(dot));
			if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".avif") name.resize(dot);
		}
		return add(image, folder, name, extensions[image.encoding]);
	};
	auto addTexture = [&](Texture& texture, const std::string& stem, bool player) -> Json {
		auto uv = addImage(texture.uv, "textures", stem);
		if (!player && !texture.normal && !texture.specular) return uv;
		Json result = { { "uv", uv } };
		if (texture.normal) result["normal"] = addImage(*texture.normal, "textures", stem + "_normal");
		if (texture.specular) result["specular"] = addImage(*texture.specular, "textures", stem + "_specular");
		return result;
	};
	auto addReplacement = [&](Replacement& item, std::string stem) {
		Json entry = Json::object();
		if (m_format >= 27) entry["match"] = item.match;
		if (item.model) entry["model"] = add(*item.model, "models", stem, ".json");
		if (item.animation) entry["animation"] = add(*item.animation, "animations", stem, ".animation.json");
		if (item.controller) entry["controller"] = add(*item.controller, "controller", stem, ".json");
		if (item.texture) entry["texture"] = addTexture(*item.texture, stem, false);
		return entry;
	};
	if (project.hasPlayer) {
		Json player = Json::object();
		for (auto& file : project.models) player["model"][file.name] = add(file, "models", file.name, ".json");
		for (auto& file : project.animations) {
			std::string key = file.name;
			if (m_format >= 27) {
				if (key == "fp_arm") key = "fp.arm";
				if (key == "immersive_melodies") key = "im";
				if (key == "irons_spell_books") key = "iss";
			}
			player["animation"][key] = add(file, "animations", key, ".animation.json");
		}
		for (auto& file : project.controllers)
			player["animation_controllers"].push_back(add(file, "controller", file.name, ".json"));
		for (auto& texture : project.textures) {
			auto entry = addTexture(texture, texture.uv.name, true);
			if (!flat && root["properties"].value("default_texture", "") == texture.uv.name) {
				const auto path = entry["uv"].get<std::string>();
				const auto start = path.find_last_of('/') + 1;
				root["properties"]["default_texture"] = path.substr(start, path.find_last_of('.') - start);
			}
			player["texture"].push_back(std::move(entry));
		}
		files["player"] = std::move(player);
	}
	if (project.arrow.model || project.arrow.animation || project.arrow.texture)
		files["arrow"] = addReplacement(project.arrow, "arrow");
	auto addGroup = [&](const std::string& category, std::vector<Replacement>& group) {
		std::unordered_map<std::string, std::string> normalizedNames;
		for (auto& item : group) {
			const auto rawName = m_format < 27 ? item.key : item.match.empty() ? "unmatched" : item.match.front();
			const auto jsonName = useProjectileJson && m_format < 27 ? canonicalEntityKey(rawName) : rawName;
			if (m_format == 26) {
				const auto [it, inserted] = normalizedNames.emplace(jsonName, rawName);
				if (!inserted) {
					throw std::runtime_error("Format 26 " + category + " key collision: '" +
						it->second + "' and '" + rawName + "' both restore to '" + jsonName + "'");
				}
			}
			const auto stem = category + "/" + sanitizeWindowsFilename(jsonName);
			auto entry = addReplacement(item, stem);
			if (category == "projectiles" && !useProjectileJson && m_format < 27) {
				if (rawName == "arrow" || rawName == "minecraft:arrow") files["arrow"] = std::move(entry);
				else files["SubEntity"][rawName] = std::move(entry);
			}
			else if (m_format < 27) files[category][jsonName] = std::move(entry);
			else files[category].push_back(std::move(entry));
		}
	};
	addGroup("projectiles", project.projectiles);
	addGroup("vehicles", project.vehicles);
	for (auto& file : project.sounds) add(file, "sounds", file.name, ".ogg");
	for (auto& file : project.functions) add(file, "functions", file.name, ".molang");
	for (auto& file : project.languages) add(file, "lang", file.name, ".json");
	std::unordered_set<std::size_t> linkedAuthors;
	for (auto& avatar : project.avatars) {
		const auto path = addImage(avatar, "avatar", sanitizeWindowsFilename(avatar.name));
		bool linked = false;
		if (root.contains("metadata") && root["metadata"].contains("authors")) {
			auto& authors = root["metadata"]["authors"];
			for (std::size_t index = 0; index < authors.size(); ++index) {
				if (!linkedAuthors.contains(index) && authors[index].value("name", "") == avatar.name) {
					authors[index]["avatar"] = path;
					linkedAuthors.insert(index);
					linked = true;
					break;
				}
			}
		}
		if (!linked) source["avatars"][path] = path;
	}
	for (auto& image : project.backgrounds) {
		auto& props = root["properties"];
		const bool gui = image.name == "gui_foreground" || image.name == "gui_background";
		const auto original = gui ? props.value(image.name, "") : std::string{};
		const auto path = original.empty() ? addImage(image, "background", sanitizeWindowsFilename(image.name))
			: addImage(image, "", original);
		if (gui) props[image.name] = path;
	}
	if (flat) source["files"] = std::move(files);
	else root["files"] = std::move(files);
	root["_ysm"] = std::move(source);
	m_files.emplace_back(flat ? "info.json" : "ysm.json", jsonBytes(root, isFormatJson()));
}

YSMParser::ExportedFiles YSMParserV3::exportFiles()
{
	return m_files;
}

void YSMParserV3::saveToDirectory(std::string output_directory)
{
	namespace fs = std::filesystem;
	const fs::path dirPath = PathUtils::utf8_to_path(output_directory);
	if (!fs::exists(dirPath)) {
		fs::create_directories(dirPath);
	}

	if (isDebug()) {
		saveFile(dirPath / "_debug_m_decompressed.bin", m_decompressed);
		saveFile(dirPath / "_debug_m_decrypted.bin", m_decrypted);
		saveFile(dirPath / "_debug_m_binaryData.bin", m_binaryData);
	}

	for (const auto& [relativePath, data] : m_files) {
		saveFile(dirPath / PathUtils::utf8_to_path(relativePath), data);
	}
}

