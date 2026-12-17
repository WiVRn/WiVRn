/*
 * WiVRn VR streaming
 * Copyright (C) 2026  galister <galister-dev@pm.me>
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

#include <memory>

class scene;

namespace linux_hid
{

enum class device_type
{
	keyboard,
	mouse,
};

// Probe readable evdev devices
bool evdev_accessible(device_type type);

class input_handler
{
	struct impl;
	std::unique_ptr<impl> state;

public:
	input_handler();
	~input_handler();

	input_handler(const input_handler &) = delete;
	input_handler & operator=(const input_handler &) = delete;

	void poll(scene & current_scene, bool keyboard_enabled, bool mouse_enabled);
};

} // namespace linux_hid
