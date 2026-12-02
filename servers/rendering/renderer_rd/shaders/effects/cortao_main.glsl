#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_control_flow_attributes : enable

#define CORTAO_GLSL 1
#define CORTAO_PERSPECTIVE_PROJECTION 1
#define CORTAO_RAY_COUNT 16
#define CORTAO_OCCLUDER_LOOKUP_TABLE 1

#include "thirdparty/cortao/CORTAOMainPass.h"

layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

layout(push_constant, std430) uniform Params {
	CORTAOMainPassParameters parameters;
}
params;

layout(set = 0, binding = 0) uniform usampler2D packed_data;
layout(rgba8, set = 0, binding = 1) uniform restrict readonly image2D source_normal;
layout(set = 0, binding = 2) uniform usampler3D occluder_lookup_table;

layout(r8, set = 1, binding = 0) uniform restrict writeonly image2D dest_ao;

cortao_uint cortao_samplePackedData(cortao_float2 texCoords, cortao_float mipmap) {
	return textureLod(packed_data, texCoords, mipmap).r;
}

cortao_half3 cortao_loadNormal(cortao_int2 pixelCoords) {
	return cortao_half3(normalize(imageLoad(source_normal, pixelCoords).xyz * 2.0 - 1.0));
}

cortao_uint cortao_sampleOccluderLookupTable(cortao_float3 texCoords) {
	return textureLod(occluder_lookup_table, texCoords, 0.0).r;
}

void cortao_writeResult(cortao_int2 pixelCoords, cortao_half occlusion, cortao_half3 bentNormal, cortao_half3x3 tangentSpaceTransform, cortao_uint rayBits) {
	imageStore(dest_ao, pixelCoords, vec4(float(occlusion), 0.0, 0.0, 0.0));
}

uvec2 deinterleave(uint p_index) {
	uvec2 p = uvec2(p_index, p_index) >> uvec2(0u, 1u);

	p &= 0x5555u;
	p = (p ^ (p >> 1u)) & 0x3333u;
	p = (p ^ (p >> 2u)) & 0x0f0fu;
	p = (p ^ (p >> 4u)) & 0x00ffu;

	return p;
}

void main() {
	uvec2 pixel_coords = gl_WorkGroupID.xy * gl_WorkGroupSize.xy + deinterleave(gl_LocalInvocationIndex);
	uvec2 resolution = cortao_getResolution(params.parameters.packedResolution);
	if (pixel_coords.x >= resolution.x || pixel_coords.y >= resolution.y) {
		return;
	}

	if (texelFetch(packed_data, ivec2(pixel_coords), 0).r == 0u) {
		imageStore(dest_ao, ivec2(pixel_coords), vec4(1.0));
		return;
	}

	cortao_mainPass(pixel_coords, params.parameters);
}
