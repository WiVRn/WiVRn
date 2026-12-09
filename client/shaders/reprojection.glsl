/*
 * WiVRn VR streaming
 * Copyright (C) 2022  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2022  Patrick Nicolas <patricknicolas@laposte.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
#version 450

layout(push_constant) uniform pc
{
	ivec4 rgb_rect;
	ivec4 a_rect;
	vec4 scale;
	vec4 bias;
};

#ifdef VERT_SHADER

layout (location = 0) in vec2 vPosition;
layout (location = 1) in uvec2 vUV;

layout(location = 0) out vec4 outUV;
// Output image NDC, needed by the fragment-side rotation warp (the fragment
// shader cannot derive it from gl_FragCoord because it does not know the
// output extent).
layout(location = 1) out vec2 outNDC;

void main()
{
	gl_Position = vec4(vPosition, 0.0, 1.0);
	vec2 uv = vUV;
	outUV.xy = (uv + rgb_rect.xy) / rgb_rect.zw;
	outUV.zw = (uv + a_rect.xy) / a_rect.zw;
	outNDC = vPosition;
}
#endif

#ifdef FRAG_SHADER

layout(constant_id = 0) const int alpha = 1;
layout(constant_id = 1) const bool do_srgb = false;

layout(set = 0, binding = 0) uniform sampler2D rgb[alpha + 1];

// Per-view rotation warp parameters. Mirrors stream_defoveator::warp_ubo
// (std140). The LUTs pack 256 float entries per axis into 64 vec4: entry k of
// an axis LUT is component (k & 3) of element (k >> 2), and entry k is sampled
// at normalized source coordinate k / 255. full_to_encoded_* map the full-res
// (output) space to encoded (input texture) pixel coordinates.
layout(set = 0, binding = 1) uniform WarpParams
{
	vec4 rotation; // q_rel: xyz = imaginary part, w = real part
	vec2 tan_min;  // tangent-space FOV minimum (left, down)
	vec2 tan_max;  // tangent-space FOV maximum (right, up)
	uint warp;     // 0 or 1: enable warp for this draw
	vec4 full_to_encoded_x[64];
	vec4 full_to_encoded_y[64];
	vec4 encoded_to_full_x[64]; // unused here; layout must match the C++ side
	vec4 encoded_to_full_y[64];
} warp_params;

layout(location = 0) in vec4 inUV;
layout(location = 1) in vec2 inNDC;

layout(location = 0) out vec4 outColor;

// Rotate vector v by quaternion q (same convention as glm::rotate).
vec3 q_rotate(vec4 q, vec3 v)
{
	vec3 t = 2.0 * cross(q.xyz, v);
	return v + q.w * t + cross(q.xyz, t);
}

// Sample one 256-entry axis LUT (packed in 64 vec4) at normalized source
// coordinate u, linearly interpolating between adjacent entries.
float lut_at(const vec4 lut[64], float u)
{
	float f = clamp(u, 0.0, 1.0) * 255.0;
	int i = min(int(f), 254);
	float frac = f - float(i);
	return mix(lut[i >> 2][i & 3], lut[(i + 1) >> 2][(i + 1) & 3], frac);
}

float sRGB_to_linear(float x)
{
	if (x <= 0.04045)
		return x / 12.92;
	return pow((x + 0.055) / 1.055, 2.4);
}

vec4 sRGB_to_linear_rgba(vec4 x)
{
	return vec4(
	        sRGB_to_linear(x.r),
	        sRGB_to_linear(x.g),
	        sRGB_to_linear(x.b),
	        x.a);
}

void main()
{
	vec2 uv_rgb;
	vec2 uv_a;

	if (warp_params.warp != 0u)
	{
		// Unproject the output pixel into a view-space ray (OpenXR: -Z forward, +Y up).
		// In Vulkan NDC, y=-1 (s.y=0) is framebuffer row 0 = top (+angleUp = tan_max.y),
		// and y=+1 (s.y=1) is bottom (angleDown = tan_min.y), matching scene.cpp:129 and
		// foveation.cpp:74.
		vec2 s = inNDC * 0.5 + 0.5;
		vec2 t = vec2(
		        mix(warp_params.tan_min.x, warp_params.tan_max.x, s.x),
		        mix(warp_params.tan_max.y, warp_params.tan_min.y, s.y));
		vec3 d_out = normalize(vec3(t, -1.0));

		// Rotate into capture space: d_src = q_rel * d_out
		vec3 d_src = q_rotate(warp_params.rotation, d_out);

		// Reproject into source normalized coordinates; out-of-FOV directions clamp to the edge
		vec2 t_src = d_src.xy / max(-d_src.z, 0.001);
		vec2 s_src = clamp(
		        vec2(
		                (t_src.x - warp_params.tan_min.x) / (warp_params.tan_max.x - warp_params.tan_min.x),
		                (warp_params.tan_max.y - t_src.y) / (warp_params.tan_max.y - warp_params.tan_min.y)),
		        0.0,
		        1.0);

		// Full-res -> encoded pixel mapping (per-axis LUT), then atlas UVs
		vec2 e = vec2(
		        lut_at(warp_params.full_to_encoded_x, s_src.x),
		        lut_at(warp_params.full_to_encoded_y, s_src.y));
		uv_rgb = (e + vec2(rgb_rect.xy)) / vec2(rgb_rect.zw);
		uv_a = (e + vec2(a_rect.xy)) / vec2(a_rect.zw);
	}
	else
	{
		uv_rgb = inUV.xy;
		uv_a = inUV.zw;
	}

	if (alpha == 1)
	{
		// Avoid sampling between the eyes
		vec2 a = uv_a;
		float d = a.x - 0.5;
		if (abs(d) * float(a_rect.z) < 1)
			a.x += (d > 0 ? 1.0 : -1.0) / float(a_rect.z);
		outColor = vec4(texture(rgb[0], uv_rgb).rgb, texture(rgb[1], a).r);
	}
	else
		outColor = texture(rgb[0], uv_rgb).rgba;

	if (do_srgb)
	{
		outColor = sRGB_to_linear_rgba(outColor);
	}

	if (alpha == 0)
	{
		outColor = outColor * scale + bias;
	}
	else if (outColor.a < 0.02)
	{
		outColor = vec4(0);
	}
	else
	{
		outColor.rgb /= outColor.a;
		outColor = outColor * scale + bias;
		outColor.rgb *= outColor.a;
	}
}

#endif
