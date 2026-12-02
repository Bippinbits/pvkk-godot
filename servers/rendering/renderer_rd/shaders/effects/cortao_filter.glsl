#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_control_flow_attributes : enable

#define CORTAO_GLSL 1
#define CORTAO_FILTER_SYMMETRY 1

#include "thirdparty/cortao/CORTAOFilterPass.h"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(push_constant, std430) uniform Params {
	CORTAOFilterPassParameters parameters;
}
params;

layout(set = 0, binding = 0) uniform usampler2D packed_data;
layout(set = 0, binding = 1) uniform sampler2D source_ao;

layout(r8, set = 1, binding = 0) uniform restrict writeonly image2D dest_ao;

vec2 inverse_resolution() {
	return 1.0 / vec2(cortao_getResolution(params.parameters.packedResolution));
}

cortao_uint4 cortao_gatherPackedData(cortao_float2 texCoords, cortao_int2 offset) {
	return textureGather(packed_data, texCoords + vec2(offset) * inverse_resolution());
}

cortao_half4 cortao_gatherSSAO(cortao_float2 texCoords, cortao_int2 offset) {
	return cortao_half4(textureGather(source_ao, texCoords + vec2(offset) * inverse_resolution()));
}

void cortao_writeFilterOutput(cortao_int2 pixelCoords, cortao_half ssao) {
	imageStore(dest_ao, pixelCoords, vec4(float(ssao), 0.0, 0.0, 0.0));
}

void main() {
	uvec2 thread_coords = gl_GlobalInvocationID.xy;
	uvec2 resolution = cortao_getResolution(params.parameters.packedResolution);
	uvec2 pixel_coords = (thread_coords << uvec2(1u, 1u)) | uvec2(1u, 1u);
	if (pixel_coords.x > resolution.x || pixel_coords.y > resolution.y) {
		return;
	}

	uvec4 center_packed_data = textureGather(packed_data, vec2(pixel_coords) / vec2(resolution));
	uvec4 coords = uvec4(pixel_coords - 1u, pixel_coords);
	uvec2 output_coords[4] = uvec2[](coords.xw, coords.zw, coords.zy, coords.xy);
	for (uint i = 0u; i < 4u; i++) {
		if (center_packed_data[i] == 0u && output_coords[i].x < resolution.x && output_coords[i].y < resolution.y) {
			imageStore(dest_ao, ivec2(output_coords[i]), vec4(1.0));
		}
	}

	cortao_filterPass(thread_coords, params.parameters);
}
