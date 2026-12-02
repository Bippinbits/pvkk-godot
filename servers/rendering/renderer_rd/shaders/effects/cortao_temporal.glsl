#[compute]

#version 450

#VERSION_DEFINES

#define CORTAO_GLSL 1

#include "thirdparty/cortao/CORTAOBase.h"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(push_constant, std430) uniform Params {
	uint packed_resolution;
	float max_frames;
	float intensity;
	float power;

	vec4 unproject_params;

	vec4 prev_projection_params;

	mat4 reproject;

	float fade_out_mul;
	float fade_out_add;
	float pad;
	float remap_exponent;
}
params;

layout(set = 0, binding = 0) uniform usampler2D packed_data;
layout(set = 0, binding = 1) uniform usampler2D prev_packed_data;
layout(set = 0, binding = 2) uniform sampler2D source_ao;
layout(set = 0, binding = 3) uniform sampler2D history;

layout(rg16f, set = 1, binding = 0) uniform restrict writeonly image2D dest_history;
layout(r8, set = 1, binding = 1) uniform restrict writeonly image2D dest_ao;

vec3 reconstruct_position(ivec2 p_pixel, vec2 p_resolution, float p_depth) {
	vec2 uv = (vec2(p_pixel) + 0.5) / p_resolution;
	return vec3(uv * params.unproject_params.xy + params.unproject_params.zw, -1.0) * p_depth;
}

vec3 reconstruct_prev_position(ivec2 p_pixel, vec2 p_resolution, float p_depth) {
	vec4 pp = params.prev_projection_params;
	vec2 uv = (vec2(p_pixel) + 0.5) / p_resolution;
	return vec3((uv + pp.zw) / pp.xy * p_depth, -p_depth);
}

vec3 neighbor_delta(ivec2 p_pixel, ivec2 p_offset, vec2 p_resolution, vec3 p_center) {
	ivec2 max_pixel = ivec2(p_resolution) - 1;
	ivec2 pixel_a = clamp(p_pixel + p_offset, ivec2(0), max_pixel);
	ivec2 pixel_b = clamp(p_pixel - p_offset, ivec2(0), max_pixel);
	uint packed_a = texelFetch(packed_data, pixel_a, 0).r;
	uint packed_b = texelFetch(packed_data, pixel_b, 0).r;
	vec3 delta_a = vec3(1e10);
	vec3 delta_b = vec3(1e10);
	if (packed_a != 0u && pixel_a != p_pixel) {
		delta_a = reconstruct_position(pixel_a, p_resolution, cortao_unpackDepth(packed_a)) - p_center;
	}
	if (packed_b != 0u && pixel_b != p_pixel) {
		delta_b = p_center - reconstruct_position(pixel_b, p_resolution, cortao_unpackDepth(packed_b));
	}
	return abs(delta_a.z) < abs(delta_b.z) ? delta_a : delta_b;
}

void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	uvec2 resolution = cortao_getResolution(params.packed_resolution);
	if (pixel.x >= int(resolution.x) || pixel.y >= int(resolution.y)) {
		return;
	}

	uint packed_value = texelFetch(packed_data, pixel, 0).r;
	if (packed_value == 0u) {
		imageStore(dest_history, pixel, vec4(1.0, 0.0, 0.0, 0.0));
		imageStore(dest_ao, pixel, vec4(1.0));
		return;
	}

	vec2 resolution_f = vec2(resolution);
	float linear_depth = cortao_unpackDepth(packed_value);
	vec3 view_position = reconstruct_position(pixel, resolution_f, linear_depth);

	float visibility = texelFetch(source_ao, pixel, 0).r;
	float frames = 1.0;

	if (params.max_frames > 1.0) {
		vec3 dx = neighbor_delta(pixel, ivec2(1, 0), resolution_f, view_position);
		vec3 dy = neighbor_delta(pixel, ivec2(0, 1), resolution_f, view_position);
		vec3 geometric_normal = normalize(cross(dy, dx));
		if (any(greaterThan(abs(dx), vec3(1e9))) || any(greaterThan(abs(dy), vec3(1e9))) || any(isnan(geometric_normal))) {
			geometric_normal = -normalize(view_position);
		}
		if (dot(geometric_normal, view_position) > 0.0) {
			geometric_normal = -geometric_normal;
		}

		vec3 prev_position = (params.reproject * vec4(view_position, 1.0)).xyz;
		vec3 prev_normal = mat3(params.reproject) * geometric_normal;
		if (prev_position.z < 0.0) {
			vec4 pp = params.prev_projection_params;
			vec2 prev_uv = vec2(pp.x * prev_position.x + pp.z * prev_position.z, pp.y * prev_position.y + pp.w * prev_position.z) / -prev_position.z;
			vec2 prev_texel = prev_uv * resolution_f - 0.5;
			ivec2 base = ivec2(floor(prev_texel));
			vec2 f = prev_texel - vec2(base);
			float tolerance = 0.01 * -prev_position.z + 0.002;

			float weight_sum = 0.0;
			vec2 history_sum = vec2(0.0);
			for (int i = 0; i < 4; i++) {
				ivec2 offset = ivec2(i & 1, i >> 1);
				ivec2 texel = base + offset;
				if (any(lessThan(texel, ivec2(0))) || any(greaterThanEqual(texel, ivec2(resolution)))) {
					continue;
				}
				uint prev_packed = texelFetch(prev_packed_data, texel, 0).r;
				if (prev_packed == 0u) {
					continue;
				}
				vec3 prev_sample_position = reconstruct_prev_position(texel, resolution_f, cortao_unpackDepth(prev_packed));
				if (abs(dot(prev_sample_position - prev_position, prev_normal)) > tolerance) {
					continue;
				}
				vec2 w2 = mix(vec2(1.0) - f, f, vec2(offset));
				float w = w2.x * w2.y;
				history_sum += texelFetch(history, texel, 0).rg * w;
				weight_sum += w;
			}

			if (weight_sum > 0.01) {
				vec2 previous = history_sum / weight_sum;
				frames = min(previous.g + 1.0, params.max_frames);
				visibility = mix(previous.r, visibility, 1.0 / frames);
			}
		}
	}

	imageStore(dest_history, pixel, vec4(visibility, frames, 0.0, 0.0));

	float occlusion = clamp(1.0 - visibility, 0.0, 1.0);
	float obscurance = pow(occlusion, params.remap_exponent);
	obscurance = min(params.intensity * obscurance, 0.98);
	obscurance *= clamp(linear_depth * params.fade_out_mul + params.fade_out_add, 0.0, 1.0);
	imageStore(dest_ao, pixel, vec4(pow(clamp(1.0 - obscurance, 0.0, 1.0), params.power)));
}
