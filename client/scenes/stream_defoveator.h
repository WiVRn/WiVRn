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

#pragma once

#include "vk/allocation.h"
#include "wivrn_packets.h"
#include <vulkan/vulkan_raii.hpp>
#include <openxr/openxr.h>
#include <glm/glm.hpp>

class stream_defoveator
{
	struct vertex;
	static const uint32_t view_count = 2;
	// Vertex buffer
	buffer_allocation buffer;
	size_t vertices_size = 0;

	vk::raii::Device & device;
	vk::raii::PhysicalDevice & physical_device;

	// Graphic pipeline
	vk::raii::RenderPass renderpass = nullptr;
	vk::raii::DescriptorPool ds_pool = nullptr;
	struct pipeline_t
	{
		vk::raii::DescriptorSetLayout descriptor_set_layout = nullptr;
		vk::DescriptorSet ds;
		vk::raii::PipelineLayout layout = nullptr;
		vk::raii::Pipeline pipeline = nullptr;
	};
	pipeline_t pipeline_rgb[view_count];
	pipeline_t pipeline_a[view_count];

	// Rotation warp: per-view uniform buffer (binding 1) holding the
	// output->capture quaternion, FOV tangents, warp enable flag, and the
	// full-res <-> encoded pixel mapping LUTs. One range per view, so the
	// shader needs no view index. The LUTs are vec4[64] on both sides so the
	// std140 16-byte array stride is unambiguous (a bare float[256] would
	// pack at stride 4 in C++ but 16 in GLSL). Entry k of a 256-entry LUT is
	// component (k & 3) of element (k >> 2), i.e. lut[k >> 2][k & 3].
	static constexpr uint32_t warp_lut_entries = 256;
	static constexpr uint32_t warp_lut_vec4s = warp_lut_entries / 4;
	struct warp_ubo
	{
		glm::vec4 rotation; // xyz = imaginary part, w = real part (q_rel)
		glm::vec2 tan_min;  // tangent-space FOV minimum (left, down)
		glm::vec2 tan_max;  // tangent-space FOV maximum (right, up)
		uint32_t warp;      // 0 or 1: enable warp for this draw
		uint32_t _pad[3]{}; // pad to 48 bytes to match GLSL std140 vec4 array alignment
		glm::vec4 full_to_encoded_x[warp_lut_vec4s];
		glm::vec4 full_to_encoded_y[warp_lut_vec4s];
		glm::vec4 encoded_to_full_x[warp_lut_vec4s];
		glm::vec4 encoded_to_full_y[warp_lut_vec4s];
	};
	static_assert(offsetof(warp_ubo, full_to_encoded_x) == 48);
	static_assert(sizeof(warp_ubo) == 4144);
	// Per-view byte stride aligned to max(256, minUniformBufferOffsetAlignment) in ctor
	vk::DeviceSize warp_ubo_stride = 0;
	buffer_allocation warp_ubo_buffer;
	vk::DescriptorBufferInfo warp_ubo_descriptor[view_count];

	// Destination images
	std::vector<vk::Image> output_images;
	std::vector<vk::raii::ImageView> output_image_views;
	std::vector<vk::raii::Framebuffer> framebuffers;
	vk::Extent2D output_extent;

	void ensure_vertices(size_t num_vertices);
	vertex * get_vertices(size_t view);

	pipeline_t & ensure_pipeline(size_t view, vk::Sampler rgb, vk::Sampler a);

public:
	struct input
	{
		vk::ImageView rgb;
		vk::Sampler sampler_rgb;
		vk::Rect2D rect_rgb;
		vk::ImageLayout layout_rgb;
		vk::ImageView a;
		vk::Sampler sampler_a;
		vk::Rect2D rect_a;
		vk::ImageLayout layout_a;
	};

	stream_defoveator(
	        vk::raii::Device & device,
	        vk::raii::PhysicalDevice & physical_device,
	        std::vector<vk::Image> output_images,
	        vk::Extent2D output_extent,
	        vk::Format format);

	stream_defoveator(const stream_defoveator &) = delete;

	void reset_pipelines();

	void defoveate(
	        vk::raii::CommandBuffer & command_buffer,
	        const std::array<wivrn::to_headset::foveation_parameter, 2> & foveation,
	        const std::array<XrExtent2Di, 2> & output_extents,
	        const std::array<input, 2> & inputs,
	        std::array<float, 4> scale,
	        std::array<float, 4> bias,
	        int destination,
	        bool warp_enabled,
	        std::array<glm::quat, 2> warp_rotation,
	        std::array<std::array<float, 2>, 2> warp_tan_fov_min,
	        std::array<std::array<float, 2>, 2> warp_tan_fov_max);

	static XrExtent2Di defoveated_size(const wivrn::to_headset::foveation_parameter &);
};
