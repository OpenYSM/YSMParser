#pragma once
#include <map>
#include <string>
#include <vector>
#include "BufferReader.hpp"

struct Vertex {
	Vector3D vec;
	float u, v;
};

struct Face {
	Vector3D normal;
	Vertex vertices[4];
};

struct UVBox {
	float u, v;
	float u_size, v_size;
};

struct BlockbenchCube {
	Vector3D origin;
	Vector3D size;
	float inflate;
	Vector3D pivot;
	Vector3D rotation;
	std::map<std::string, UVBox> uv;
};

BlockbenchCube restore_blockbench_cube(const std::vector<Face>& faces_data, float original_inflate = 0.0f, float texture_width = 512, float texture_height = 512);
