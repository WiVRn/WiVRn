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
#include "encoder_settings.h"

#include "driver/configuration.h"
#include "driver/wivrn_session.h"
#include "util/u_logging.h"
#include "utils/wivrn_vk_bundle.h"
#include "video_encoder.h"
#include "wivrn_packets.h"

#include <magic_enum.hpp>
#include <string>
#include <vulkan/vulkan.hpp>

#include "wivrn_config.h"

#if WIVRN_USE_NVENC
#include "video_encoder_nvenc.h"
#endif
#if WIVRN_USE_VAAPI
#include "ffmpeg/video_encoder_va.h"
#include <libavutil/ffversion.h>
#endif

namespace wivrn
{

static const double passthrough_bitrate_factor = 0.05;

static void split_bitrate(std::array<wivrn::encoder_settings, 3> & encoders, uint64_t bitrate)
{
	assert(bitrate > 0);
	double total_weight = 0;
	for (auto [i, encoder]: std::ranges::enumerate_view(encoders))
	{
		double w = encoder.width * encoder.height;
		if (i == 2)
			w *= passthrough_bitrate_factor;
		switch (encoder.codec)
		{
			case wivrn::h264:
				w *= 2;
				break;
			case wivrn::h265:
			case wivrn::av1:
			case wivrn::raw:
				break;
		}
		encoder.bitrate = w;
		total_weight += w;
	}

	for (auto & encoder: encoders)
	{
		encoder.bitrate_multiplier = encoder.bitrate / total_weight;
		encoder.bitrate = encoder.bitrate_multiplier * bitrate;
	}
}

void print_encoders(const std::array<wivrn::encoder_settings, 3> & encoders)
{
	std::stringstream str;
	str << "Encoder configuration:";
	for (auto & encoder: encoders)
	{
		if (encoder.width == 0 or encoder.height == 0)
			continue;
		str << "\n\t* " << encoder.encoder_name << " (" << magic_enum::enum_name(encoder.codec) << " " << encoder.bit_depth << "-bit)"
		    << "\n\t  size: " << encoder.width << "x" << encoder.height
		    << "\n\t  bitrate: " << int(encoder.bitrate / 100'000) / 10. << "Mbit/s";
	}
	U_LOG_I("%s", str.str().c_str());
}

static void check_video_size(std::string_view encoder_name, video_codec codec, uint16_t & width, uint16_t & height)
{
#if WIVRN_USE_NVENC
	if (encoder_name == encoder_nvenc)
	{
		auto max = video_encoder_nvenc::get_max_size(codec);
		width = std::min<uint16_t>(max[0], width);
		height = std::min<uint16_t>(max[1], height);
	}
#endif
}

namespace
{
class prober
{
	wivrn::vk_bundle & vk;
	const from_headset::headset_info_packet & info;
	const bool nvidia;

#if WIVRN_USE_VAAPI
	std::unordered_map<video_codec, bool> vaapi_support;

	bool check_vaapi(video_codec codec)
	{
		if (auto it = vaapi_support.find(codec); it != vaapi_support.end())
			return it->second;
		try
		{
			video_encoder_va test(
			        vk,
			        encoder_settings{
			                .width = 800,
			                .height = 800,
			                .codec = codec,
			                .fps = 60,
			                .bitrate = 50'000'000,
			                .bit_depth = 8,
			        },
			        0);
			vaapi_support[codec] = true;
			return true;
		}
		catch (std::exception & e)
		{
			vaapi_support[codec] = false;
			U_LOG_I("vaapi not supported for %s", std::string(magic_enum::enum_name(codec)).c_str());
			return false;
		}
	}
#endif

#if WIVRN_USE_NVENC
	std::unordered_map<video_codec, bool> nvenc_support;

	bool check_nvenc(video_codec codec)
	{
		if (auto it = nvenc_support.find(codec); it != nvenc_support.end())
			return it->second;
		try
		{
			video_encoder_nvenc test(
			        vk,
			        encoder_settings{
			                .width = 800,
			                .height = 800,
			                .codec = codec,
			                .fps = 60,
			                .bitrate = 50'000'000,
			                .bit_depth = 8,
			        },
			        0);
			nvenc_support[codec] = true;
			return true;
		}
		catch (std::exception & e)
		{
			nvenc_support[codec] = false;
			U_LOG_I("nvenc not supported for %s", std::string(magic_enum::enum_name(codec)).c_str());
			return false;
		}
	}
#endif

	static bool is_nvidia(vk::raii::PhysicalDevice & physical_device)
	{
		auto props = physical_device.getProperties();
		return props.vendorID == 0x10DE;
	}

#if WIVRN_USE_VULKAN_ENCODE

	bool has_vk(video_codec codec)
	{
		if (vk.encode_queues.empty())
			return false;
		if (not std::get<vk::PhysicalDeviceVideoMaintenance1FeaturesKHR>(vk.feat).videoMaintenance1)
		{
			U_LOG_I("Cannot use vulkan video encode without VideoMaintenance1 feature");
			return false;
		}
		auto prop = vk.physical_device.getQueueFamilyProperties2<vk::StructureChain<vk::QueueFamilyProperties2, vk::QueueFamilyVideoPropertiesKHR>>();
		const auto flags = prop.at(vk.encode_queues[0].family_index).get<vk::QueueFamilyVideoPropertiesKHR>().videoCodecOperations;
		switch (codec)
		{
			case h264: {
				auto res = vk.has_device_ext(VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME) and flags & vk::VideoCodecOperationFlagBitsKHR::eEncodeH264;
				if (not res)
					U_LOG_I("GPU does not support H.264 Vulkan video encode");
				return res;
			}
			case h265: {
				auto res = vk.has_device_ext(VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME) and flags & vk::VideoCodecOperationFlagBitsKHR::eEncodeH265;
				if (not res)
					U_LOG_I("GPU does not support H.265 Vulkan video encode");
				return res;
			}
			case av1: {
				auto res = vk.has_device_ext(VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME) and flags & vk::VideoCodecOperationFlagBitsKHR::eEncodeAv1;
				if (not res)
					U_LOG_I("GPU does not support AV1 Vulkan video encode");
				return res;
			}
			case raw:
				return false;
		}
		U_LOG_E("Invalid codec %d", int(codec));
		return false;
	}
#endif

public:
	prober(wivrn::vk_bundle & vk, const from_headset::headset_info_packet & info) :
	        vk(vk), info(info), nvidia(is_nvidia(vk.physical_device)) {}

	std::pair<std::string, video_codec> select_encoder(const configuration::encoder & config)
	{
		if (config.codec == video_codec::raw or config.name == encoder_raw)
			return {encoder_raw, video_codec::raw};

		std::vector<video_codec> codecs;
		if (config.codec)
		{
			codecs.push_back(*config.codec);
		}
		else
		{
			codecs.reserve(info.supported_codecs.size());
			for (const auto & capability: info.supported_codecs)
				codecs.push_back(capability.codec);
		}

#if WIVRN_USE_VULKAN_ENCODE
		if (config.name.empty() or config.name == encoder_vulkan)
		{
			for (auto codec: codecs)
			{
				if (codec == video_codec::av1 and (config.name.empty() or codecs.size() > 1))
					continue;

				if (has_vk(codec))
					return {encoder_vulkan, codec};
			}
		}
#endif

#if WIVRN_USE_NVENC
		if ((nvidia and config.name.empty()) or config.name == encoder_nvenc)
		{
			for (auto codec: codecs)
			{
				if (check_nvenc(codec))
					return {encoder_nvenc, codec};
			}
		}
#endif

#if WIVRN_USE_VAAPI
		if (config.name.empty() or config.name == encoder_vaapi)
		{
			for (auto codec: codecs)
			{
				if (check_vaapi(codec))
					return {encoder_vaapi, codec};
			}
		}
#endif
		if (config.name != encoder_x264)
			U_LOG_W("No suitable hardware accelerated codec found");
#if WIVRN_USE_X264
		if (config.name.empty() or config.name == encoder_x264)
			return {encoder_x264, video_codec::h264};
#endif

		throw std::runtime_error("Failed to find a suitable video encoder");
	}
};
} // namespace

static uint16_t align(uint16_t value, uint16_t alignment)
{
	return ((value + alignment - 1) / alignment) * alignment;
}

std::array<encoder_settings, 3> get_encoder_settings(wivrn::vk_bundle & bundle, wivrn_session & session)
{
	configuration config;

	std::array<wivrn::encoder_settings, 3> res;
	const auto & info = session.get_info();
	const auto settings = *session.get_settings();

	prober prober{bundle, info};

	for (auto [src, dst]: std::ranges::zip_view(config.encoders, res))
	{
		dst.fps = session.default_fps();
		dst.options = src.options;
		dst.device = src.device;

		std::tie(dst.encoder_name, dst.codec) = prober.select_encoder(src);
	}

	auto width = align(info.stream_eye_width, 64);
	auto height = align(info.stream_eye_height, 64);
	const bool sbs_mode = config.single_stream_sbs and res[0].codec != video_codec::raw;

	if (sbs_mode)
	{
		uint16_t sbs_width = width * 2;
		uint16_t sbs_height = height;
		check_video_size(res[0].encoder_name, res[0].codec, sbs_width, sbs_height);
		// Ensure even 64-aligned eye width after any max_size clamp
		width = (sbs_width / 2) & ~uint16_t(63);
		height = sbs_height & ~uint16_t(63);

		res[0].width = width * 2;
		res[0].height = height;
		// Sentinel: codec[1] == raw signals single-stream SBS mode to client with zero protocol changes
		res[1].codec = video_codec::raw;
		res[1].width = 0;
		res[1].height = 0;
		res[2].width = width;
		res[2].height = height / 2;
	}
	else
	{
		// Ensure we don't try to encode too large images (only for left/right, ignore alpha)
		for (size_t i = 0; i < 2; ++i)
			check_video_size(res[i].encoder_name, res[i].codec, width, height);

		for (auto [i, dst]: std::ranges::enumerate_view(res))
		{
			dst.width = width;
			dst.height = height;
			if (i == 2) // alpha channel
				dst.height /= 2;
		}
	}

	auto bit_depth = config.bit_depth ? config.bit_depth : info.bit_depth;

	if (bit_depth and bit_depth != 8 and bit_depth != 10)
		throw std::runtime_error("invalid bit-depth setting. supported values: 8, 10");

	const bool all_encoders_10bit = std::ranges::all_of(res, [&](const encoder_settings & encoder) {
		if (encoder.width == 0)
			return true;
		auto it = std::ranges::find(info.supported_codecs, encoder.codec, &video_codec_capability::codec);
		return it != info.supported_codecs.end() and it->supports_10bit;
	});

	if (bit_depth == 10 and not all_encoders_10bit)
	{
		U_LOG_I("Using 8-bit encoding due to mixed encoder support.");
		bit_depth = 8;
	}
	else if (not bit_depth)
	{
		bit_depth = all_encoders_10bit ? 10 : 8;
	}

	auto check_format = [&](vk::Format format) {
		try
		{
			auto props = bundle.physical_device.getImageFormatProperties(
			        format,
			        vk::ImageType::e2D,
			        vk::ImageTiling::eOptimal,
			        vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc);
			return props.maxArrayLayers >= 3 and
			       props.maxExtent.depth >= 1 and
			       props.maxExtent.width >= res[0].width and
			       props.maxExtent.height >= res[0].height;
		}
		catch (vk::FormatNotSupportedError &)
		{
			return false;
		}
	};

#if WIVRN_USE_VAAPI
	auto check_vaapi = [&](int bit_depth) {
		for (const auto & encoder: res)
		{
			if (encoder.encoder_name == encoder_vaapi)
			{
				try
				{
					video_encoder_va{
					        bundle,
					        encoder_settings{
					                .width = 800,
					                .height = 800,
					                .codec = encoder.codec,
					                .fps = 60,
					                .bitrate = 50'000'000,
					                .bit_depth = bit_depth,
					        },
					        0};
				}
				catch (std::exception & e)
				{
					U_LOG_I("vaapi not supported for %s %d bits", std::string(magic_enum::enum_name(encoder.codec)).c_str(), bit_depth);
					return false;
				}
			}
		}
		return true;
	};
#else
	auto check_vaapi = [&](int) {
		return true;
	};
#endif

	if (bit_depth == 10 and not(check_format(vk::Format::eR16Unorm) and check_vaapi(*bit_depth)))
	{
		U_LOG_W("GPU does not have sufficient support for 10-bit images, reverting to 8");
		bit_depth = 8;
	}
	if (bit_depth == 8 and not check_format(vk::Format::eR8Unorm))
	{
		U_LOG_W("GPU does not have sufficient support for 8-bit images");
	}

	for (auto & i: res)
		i.bit_depth = bit_depth.value_or(10);

	split_bitrate(res, settings.bitrate_bps);
	return res;
}
} // namespace wivrn
