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

#include "pose_list.h"
#include "driver/clock_offset.h"
#include "driver/configuration.h"
#include "driver/polynomial_interpolator.h"
#include "math/m_api.h"
#include "math/m_eigen_interop.hpp"
#include "math/m_space.h"
#include "math/m_vec3.h"
#include "os/os_time.h"
#include "util/u_logging.h"
#include "xrt/xrt_defines.h"
#include <Eigen/Core>
#include <Eigen/Geometry>
#include <cstdlib>
#include <iostream>
#include <magic_enum.hpp>
#include <string_view>

using namespace xrt::auxiliary::math;

namespace wivrn
{

xrt_space_relation pose_list::interpolate(const xrt_space_relation & a, const xrt_space_relation & b, float t)
{
	xrt_space_relation result;
	xrt_space_relation_flags flags = xrt_space_relation_flags(a.relation_flags & b.relation_flags);

	if (math_quat_dot(&a.pose.orientation, &b.pose.orientation) > 0)
	{
		m_space_relation_interpolate(const_cast<xrt_space_relation *>(&a), const_cast<xrt_space_relation *>(&b), t, flags, &result);
	}
	else
	{
		xrt_space_relation b2{
		        .relation_flags = b.relation_flags,
		        .pose = {
		                .orientation = {
		                        .x = -b.pose.orientation.x,
		                        .y = -b.pose.orientation.y,
		                        .z = -b.pose.orientation.z,
		                        .w = -b.pose.orientation.w,
		                },
		                .position = b.pose.position,
		        },
		        .linear_velocity = b.linear_velocity,
		        .angular_velocity = b.angular_velocity,
		};

		m_space_relation_interpolate(const_cast<xrt_space_relation *>(&a), &b2, t, flags, &result);
	}
	return result;
}

xrt_space_relation pose_list::extrapolate(const xrt_space_relation & a, const xrt_space_relation & b, int64_t ta, int64_t tb, int64_t t)
{
	float h = (tb - ta) / 1.e9;

	xrt_space_relation res = t < ta ? a : b;

	xrt_vec3 lin_vel = res.relation_flags & XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT ? res.linear_velocity : (b.pose.position - a.pose.position) / h;

	float dt = (t - tb) / 1.e9;

	res.pose.position = res.pose.position + lin_vel * dt;

	if (res.relation_flags & XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT)
	{
		xrt_vec3 dtheta = res.angular_velocity * dt;
		xrt_quat dq;
		math_quat_exp_so3(&dtheta, &dq);

		// OpenXR angular_velocity is in baseSpace (world frame) => left-multiply dq * q
		map_quat(res.pose.orientation) = map_quat(dq) * map_quat(res.pose.orientation);
	}

	return res;
}

static bool should_use_raw_tracking()
{
	if (const char * env = std::getenv("WIVRN_RAW_TRACKING"))
		return std::string_view(env) != "0" && std::string_view(env) != "false";
	return configuration().raw_tracking;
}

pose_list::pose_list(wivrn::device_id id) : raw_tracking(should_use_raw_tracking()), device(id)
{
	if (auto dump = std::getenv("WIVRN_DUMP"); dump and dump == std::string_view("list"))
		std::cerr << "WIVRN_DUMP_" << magic_enum::enum_name(id) << std::endl;
	if (auto dump = std::getenv(std::format("WIVRN_DUMP_{}", magic_enum::enum_name(id)).c_str()))
		dumper.emplace(dump);
}

std::pair<XrTime, XrTime> pose_list::get_bounds() const
{
	return positions.get_bounds();
}

void pose_list::update_tracking(const from_headset::tracking & tracking, const clock_offset & offset)
{
	if (source or not offset)
		return;

	for (const auto & pose: tracking.device_poses)
	{
		if (pose.device != device)
			continue;

		return add_sample(tracking.production_timestamp, tracking.timestamp, pose, offset);
	}
}

void pose_list::set_derived(pose_list * source, xrt_pose offset, bool force)
{
	if (force)
	{
		derive_forced = true;
	}
	else if (derive_forced)
	{
		return;
	}
	// TODO: check for loops?
	if (source == this)
		this->source = nullptr;
	else
	{
		this->offset = offset;
		this->source = source;
	}
}

std::tuple<XrTime, xrt_space_relation, device_id> pose_list::get_pose_at(XrTime at_timestamp_ns)
{
	if (auto source = this->source.load())
	{
		auto res = source->get_pose_at(at_timestamp_ns);
		math_pose_transform(&std::get<1>(res).pose, &offset, &std::get<1>(res).pose);
		return res;
	}

	return std::tuple_cat(get_at(at_timestamp_ns), std::make_tuple(device));
}

void pose_list::reset()
{
	std::lock_guard lock(mutex);
	positions.reset();
	orientations.reset();
	raw_samples.fill({});
	raw_write_idx = 0;
}

void pose_list::add_sample(XrTime production_timestamp, XrTime timestamp, const from_headset::tracking::pose & pose, const clock_offset & offset)
{
	production_timestamp = offset.from_headset(production_timestamp);
	timestamp = offset.from_headset(timestamp);

	// TODO keep the tracked flag

	polynomial_interpolator<3>::sample position{production_timestamp, timestamp};
	if (pose.flags & from_headset::pose_flags::position_valid)
		position.y.emplace(
		        pose.pose.position.x,
		        pose.pose.position.y,
		        pose.pose.position.z);
	if (pose.flags & from_headset::pose_flags::linear_velocity_valid)
		position.dy.emplace(
		        pose.linear_velocity.x,
		        pose.linear_velocity.y,
		        pose.linear_velocity.z);

	polynomial_interpolator<4, true>::sample orientation{production_timestamp, timestamp};
	if (pose.flags & from_headset::pose_flags::orientation_valid)
	{
		orientation.y.emplace(
		        pose.pose.orientation.w,
		        pose.pose.orientation.x,
		        pose.pose.orientation.y,
		        pose.pose.orientation.z);

		if (pose.flags & from_headset::pose_flags::angular_velocity_valid)
		{
			Eigen::Quaternionf q{
			        pose.pose.orientation.w,
			        pose.pose.orientation.x,
			        pose.pose.orientation.y,
			        pose.pose.orientation.z};

			Eigen::Quaternionf ω{
			        0,
			        pose.angular_velocity.x,
			        pose.angular_velocity.y,
			        pose.angular_velocity.z};

			orientation.dy.emplace(0.5 * (ω * q).coeffs());
		}
	}

	std::lock_guard lock(mutex);
	positions.add_sample(position);
	orientations.add_sample(orientation);

	if (raw_tracking)
	{
		xrt_space_relation rel{};
		uint64_t rflags = 0;
		if (pose.flags & from_headset::pose_flags::position_valid)
		{
			rflags |= XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT;
			rel.pose.position = {pose.pose.position.x, pose.pose.position.y, pose.pose.position.z};
		}
		if (pose.flags & from_headset::pose_flags::orientation_valid)
		{
			rflags |= XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT;
			rel.pose.orientation = {pose.pose.orientation.x, pose.pose.orientation.y, pose.pose.orientation.z, pose.pose.orientation.w};
		}
		if (pose.flags & from_headset::pose_flags::linear_velocity_valid)
		{
			rflags |= XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT;
			rel.linear_velocity = {pose.linear_velocity.x, pose.linear_velocity.y, pose.linear_velocity.z};
		}
		if (pose.flags & from_headset::pose_flags::angular_velocity_valid)
		{
			rflags |= XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT;
			rel.angular_velocity = {pose.angular_velocity.x, pose.angular_velocity.y, pose.angular_velocity.z};
		}
		rel.relation_flags = xrt_space_relation_flags(rflags);
		raw_samples[raw_write_idx % raw_samples.size()] = raw_sample{
		        .production_timestamp = production_timestamp,
		        .timestamp = timestamp,
		        .relation = rel,
		        .valid = true,
		};
		++raw_write_idx;
	}

	if (dumper)
	{
		debug_data item{
		        .in = true,
		        .production_timestamp = production_timestamp,
		        .timestamp = timestamp,
		        .now = os_monotonic_get_ns(),
		};
		if (position.y)
			Eigen::Map<Eigen::Vector<float, 3>>(item.position.data()) = *position.y;
		if (position.dy)
			Eigen::Map<Eigen::Vector<float, 3>>(item.dposition.data()) = *position.dy;
		if (orientation.y)
			Eigen::Map<Eigen::Vector<float, 4>>(item.orientation.data()) = *orientation.y;
		if (orientation.dy)
			Eigen::Map<Eigen::Vector<float, 4>>(item.dorientation.data()) = *orientation.dy;
		dumper->write(item);
	}
}

std::pair<XrTime, xrt_space_relation> pose_list::get_at(XrTime at_timestamp_ns)
{
	std::lock_guard lock(mutex);

	if (raw_tracking)
	{
		const raw_sample * newest = nullptr;
		const raw_sample * before = nullptr;
		const raw_sample * after = nullptr;
		XrTime max_prod = 0;

		for (const auto & s: raw_samples)
		{
			if (not s.valid)
				continue;
			if (s.production_timestamp > max_prod)
				max_prod = s.production_timestamp;
		}
		if (max_prod == 0)
			return {0, {}};

		XrTime target_ts = std::min(at_timestamp_ns, max_prod + (wivrn::max_extrapolation_ns * 11) / 10);

		// Strictly use the freshest IMU burst (within 2.5 ms of max_prod) and prefer
		// higher production_timestamp first so 6-10 ms stale predictions targeting the
		// same display timestamp never override fresh 500 Hz controller IMU samples.
		const XrTime fresh_cutoff = max_prod - 2'500'000;
		for (const auto & s: raw_samples)
		{
			if (not s.valid or s.production_timestamp < fresh_cutoff)
				continue;

			if (not newest)
			{
				newest = &s;
			}
			else if (s.production_timestamp > newest->production_timestamp + 200'000)
			{
				// Strictly fresher IMU packet always wins if within reasonable projection range
				if (std::abs(s.timestamp - target_ts) <= 60'000'000)
					newest = &s;
			}
			else if (newest->production_timestamp <= s.production_timestamp + 200'000 and
			         std::abs(s.timestamp - target_ts) < std::abs(newest->timestamp - target_ts))
			{
				newest = &s;
			}

			if (s.timestamp <= target_ts)
			{
				if (not before or
				    s.production_timestamp > before->production_timestamp + 200'000 or
				    (before->production_timestamp <= s.production_timestamp + 200'000 and s.timestamp > before->timestamp))
					before = &s;
			}
			if (s.timestamp >= target_ts)
			{
				if (not after or
				    s.production_timestamp > after->production_timestamp + 200'000 or
				    (after->production_timestamp <= s.production_timestamp + 200'000 and s.timestamp < after->timestamp))
					after = &s;
			}
		}

		if (not newest)
			return {0, {}};

		if (std::abs(newest->timestamp - target_ts) > 1'000'000'000)
			return {0, {}};

		xrt_space_relation res{};
		if (before and after and before != after and
		    std::abs(before->production_timestamp - after->production_timestamp) <= 2'500'000 and
		    (after->timestamp - before->timestamp) > 0 and (after->timestamp - before->timestamp) <= 10'000'000 and
		    std::max(before->production_timestamp, after->production_timestamp) >= newest->production_timestamp - 200'000)
		{
			float t = float(target_ts - before->timestamp) / float(after->timestamp - before->timestamp);
			res = interpolate(before->relation, after->relation, std::clamp(t, 0.0f, 1.0f));
			return {std::max(before->production_timestamp, after->production_timestamp), res};
		}

		res = newest->relation;
		float dt = float(target_ts - newest->timestamp) * 1.e-9f;
		// Clamp forward projection delta to avoid overshoot on tracking drops
		dt = std::clamp(dt, -0.05f, 0.055f);
		if (res.relation_flags & XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT)
			res.pose.position = res.pose.position + res.linear_velocity * dt;
		if (res.relation_flags & XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT)
		{
			xrt_vec3 dtheta = res.angular_velocity * dt;
			xrt_quat dq;
			math_quat_exp_so3(&dtheta, &dq);
			// OpenXR angular_velocity is in baseSpace (world frame) => left-multiply dq * q
			map_quat(res.pose.orientation) = map_quat(dq) * map_quat(res.pose.orientation);
			math_quat_normalize(&res.pose.orientation);
		}
		if (device == device_id::LEFT_GRIP)
		{
			static XrTime last_log_ns = 0;
			XrTime now_ns = os_monotonic_get_ns();
			if (now_ns - last_log_ns > 2'000'000'000)
			{
				last_log_ns = now_ns;
				U_LOG_I("ctrl_pred(L): dt=%.2fms prod_age=%.2fms sample_pred=%.2fms lin_v=%d ang_v=%d",
				        dt * 1000.0f,
				        (now_ns - newest->production_timestamp) * 1e-6,
				        (newest->timestamp - newest->production_timestamp) * 1e-6,
				        bool(res.relation_flags & XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT),
				        bool(res.relation_flags & XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT));
			}
		}
		return {newest->production_timestamp, res};
	}

	xrt_space_relation ret{};
	auto flags = [&](int f) {
		ret.relation_flags = xrt_space_relation_flags(int(ret.relation_flags) | f);
	};

	auto position = positions.get_at(at_timestamp_ns);
	auto orientation = orientations.get_at(at_timestamp_ns);

	if (position.y)
	{
		flags(XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT);
		ret.pose.position = {
		        position.y->x(),
		        position.y->y(),
		        position.y->z()};
	}

	if (position.dy)
	{
		flags(XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT);
		ret.linear_velocity = {
		        position.dy->x(),
		        position.dy->y(),
		        position.dy->z()};
	}

	if (orientation.y)
	{
		if (auto norm2 = orientation.y->squaredNorm(); norm2 > 0.1)
		{
			flags(XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT);

			orientation.y->normalize();

			ret.pose.orientation = {
			        .x = (*orientation.y)[1],
			        .y = (*orientation.y)[2],
			        .z = (*orientation.y)[3],
			        .w = (*orientation.y)[0]};
		}

		if (orientation.dy)
		{
			Eigen::Quaternionf q{
			        (*orientation.y)[0],
			        (*orientation.y)[1],
			        (*orientation.y)[2],
			        (*orientation.y)[3]};
			Eigen::Quaternionf dq{
			        (*orientation.dy)[0],
			        (*orientation.dy)[1],
			        (*orientation.dy)[2],
			        (*orientation.dy)[3]};
			Eigen::Quaternionf half_ω = dq * q.conjugate();

			flags(XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT);
			ret.angular_velocity = {
			        2 * half_ω.x(),
			        2 * half_ω.y(),
			        2 * half_ω.z(),
			};
		}
	}

	if (dumper)
	{
		debug_data item{
		        .in = false,
		        .production_timestamp = position.production_timestamp,
		        .timestamp = at_timestamp_ns,
		        .now = os_monotonic_get_ns(),
		};
		if (position.y)
			Eigen::Map<Eigen::Vector<float, 3>>(item.position.data()) = *position.y;
		if (position.dy)
			Eigen::Map<Eigen::Vector<float, 3>>(item.dposition.data()) = *position.dy;
		if (orientation.y)
			Eigen::Map<Eigen::Vector<float, 4>>(item.orientation.data()) = *orientation.y;
		if (orientation.dy)
			Eigen::Map<Eigen::Vector<float, 4>>(item.dorientation.data()) = *orientation.dy;
		dumper->write(item);
	}

	return {position.production_timestamp, ret};
}

} // namespace wivrn
