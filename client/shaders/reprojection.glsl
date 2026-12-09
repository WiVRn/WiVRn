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

void main()
{
	gl_Position = vec4(vPosition, 0.0, 1.0);
	vec2 uv = vUV;
	outUV.xy = (uv + rgb_rect.xy) / rgb_rect.zw;
	outUV.zw = (uv + a_rect.xy) / a_rect.zw;
}
#endif

#ifdef FRAG_SHADER

layout(constant_id = 0) const int alpha = 1;
layout(constant_id = 1) const bool do_srgb = false;

layout(set = 0, binding = 0) uniform sampler2D rgb[alpha + 1];

layout(location = 0) in vec4 inUV;

layout(location = 0) out vec4 outColor;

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

// Lightweight 5-tap AMD FidelityFX CAS in gamma space (zero UBO / dynamic indexing)
vec3 cas_sharpen(vec2 uv, float sharpness)
{
	vec2 texel = 1.0 / vec2(rgb_rect.zw);
	vec2 uv_min = (vec2(rgb_rect.xy) + 0.5) * texel;
	vec2 uv_max = (vec2(rgb_rect.xy + rgb_rect.zw) - 0.5) * texel;

	vec3 e = texture(rgb[0], uv).rgb;
	vec3 b = texture(rgb[0], clamp(uv + vec2(0.0, -texel.y), uv_min, uv_max)).rgb;
	vec3 d = texture(rgb[0], clamp(uv + vec2(-texel.x, 0.0), uv_min, uv_max)).rgb;
	vec3 f = texture(rgb[0], clamp(uv + vec2(texel.x, 0.0), uv_min, uv_max)).rgb;
	vec3 h = texture(rgb[0], clamp(uv + vec2(0.0, texel.y), uv_min, uv_max)).rgb;

	vec3 mn = min(min(b, d), min(f, min(h, e)));
	vec3 mx = max(max(b, d), max(f, max(h, e)));

	vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-5)), 0.0, 1.0));
	float peak = -1.0 / mix(8.0, 5.0, sharpness);
	vec3 w = amp * peak;

	return clamp(((b + d + f + h) * w + e) / (1.0 + 4.0 * w), 0.0, 1.0);
}

void main()
{
	if (alpha == 1)
	{
		// Avoid sampling between the eyes
		vec2 a = inUV.zw;
		float d = a.x - 0.5;
		if (abs(d) *a_rect.z < 1)
			a.x += (d > 0 ? 1 : -1)  / float(a_rect.z);
		outColor = vec4(texture(rgb[0], inUV.xy).rgb, texture(rgb[1], a).r);
	}
	else
	{
		const float cas_sharpness = 0.50;
		outColor = vec4(cas_sharpen(inUV.xy, cas_sharpness), 1.0);
	}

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
