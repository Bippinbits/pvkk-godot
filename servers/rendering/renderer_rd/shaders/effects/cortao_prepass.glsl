#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_control_flow_attributes : enable

#define CORTAO_GLSL 1
#define CORTAO_PERSPECTIVE_PROJECTION 1

#include "thirdparty/cortao/CORTAOPrepass.h"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(push_constant, std430) uniform Params {
	CORTAOPrepassParameters parameters;
	vec4 unproject_params;
}
params;

layout(set = 0, binding = 0) uniform sampler2D source_depth;
layout(rgba8, set = 0, binding = 1) uniform restrict readonly image2D source_normal;

layout(r32ui, set = 1, binding = 0) uniform restrict writeonly uimage2D dest_packed_data[8];

cortao_float cortao_loadDepth(cortao_int2 pixelCoords) {
	return texelFetch(source_depth, pixelCoords, 0).r;
}

vec3 reconstruct_position(ivec2 p_pixel, vec2 p_resolution) {
	float depth = texelFetch(source_depth, p_pixel, 0).r;
	float linear_depth = 1.0 / (depth * params.parameters.depthScale + params.parameters.depthOffset);
	vec2 uv = (vec2(p_pixel) + 0.5) / p_resolution;
	return vec3(uv * params.unproject_params.xy + params.unproject_params.zw, -1.0) * linear_depth;
}

vec3 depth_delta(ivec2 p_pixel, ivec2 p_offset, vec2 p_resolution, vec3 p_center) {
	ivec2 max_pixel = ivec2(p_resolution) - 1;
	ivec2 pixel_a = p_pixel + p_offset;
	ivec2 pixel_b = p_pixel - p_offset;
	float sky_depth = float(params.parameters.depthScale < 0.0);
	vec3 delta_a = vec3(1e10);
	vec3 delta_b = vec3(1e10);
	if (all(greaterThanEqual(pixel_a, ivec2(0))) && all(lessThanEqual(pixel_a, max_pixel)) && texelFetch(source_depth, pixel_a, 0).r != sky_depth) {
		delta_a = reconstruct_position(pixel_a, p_resolution) - p_center;
	}
	if (all(greaterThanEqual(pixel_b, ivec2(0))) && all(lessThanEqual(pixel_b, max_pixel)) && texelFetch(source_depth, pixel_b, 0).r != sky_depth) {
		delta_b = p_center - reconstruct_position(pixel_b, p_resolution);
	}
	return abs(delta_a.z) < abs(delta_b.z) ? delta_a : delta_b;
}

cortao_float3 cortao_loadNormal(cortao_int2 pixelCoords) {
	vec3 shading_normal = normalize(imageLoad(source_normal, pixelCoords).xyz * 2.0 - 1.0);
	if (params.parameters._padding0 == 0u) {
		return shading_normal;
	}
	vec2 resolution = vec2(cortao_getResolution(params.parameters.packedResolution));
	vec3 center = reconstruct_position(pixelCoords, resolution);
	vec3 dx = depth_delta(pixelCoords, ivec2(1, 0), resolution, center);
	vec3 dy = depth_delta(pixelCoords, ivec2(0, 1), resolution, center);
	if (any(greaterThan(abs(dx), vec3(1e9))) || any(greaterThan(abs(dy), vec3(1e9)))) {
		return shading_normal;
	}
	vec3 normal = normalize(cross(dy, dx));
	if (any(isnan(normal))) {
		return shading_normal;
	}
	return dot(normal, center) > 0.0 ? -normal : normal;
}

void cortao_writePackedData(cortao_int2 pixelCoords, cortao_int mipLevel, cortao_uint data) {
	imageStore(dest_packed_data[mipLevel], pixelCoords, cortao_uint4(data, 0u, 0u, 0u));
}

void main() {
	cortao_prepass(gl_GlobalInvocationID.xy, params.parameters);
}
