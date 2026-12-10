/*
 * WiVRn VR streaming
 * Real-time CPU thread scheduling helper (SCHED_FIFO or rtkit D-Bus fallback)
 */

#pragma once

#include "util/u_logging.h"

#include <algorithm>
#include <cstdint>
#include <gio/gio.h>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace wivrn
{

inline bool set_thread_realtime_priority(const char * thread_name, bool allow_rt = true)
{
	const uint64_t tid = static_cast<uint64_t>(syscall(SYS_gettid));

	// 1. Try direct SCHED_FIFO first (succeeds when cap_sys_nice or RLIMIT_RTPRIO is granted).
	if (allow_rt)
	{
		struct sched_param sp{};
		sp.sched_priority = 20;
		if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0)
		{
			U_LOG_I("rt_priority: '%s' (tid %lu) -> SCHED_FIFO prio %d", thread_name, (unsigned long)tid, sp.sched_priority);
			return true;
		}
	}

	// 2. Fall back to systemd/rtkit-daemon over system D-Bus (works unprivileged).
	static std::mutex rtkit_mutex;
	std::lock_guard lock(rtkit_mutex);

	GError * err = nullptr;
	GDBusConnection * bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
	if (not bus)
	{
		if (err)
		{
			U_LOG_W("rt_priority: '%s' system D-Bus unavailable: %s", thread_name, err->message);
			g_error_free(err);
		}
		return false;
	}

	auto get_prop = [&](const char * prop_name, int64_t fallback) -> int64_t {
		GError * perr = nullptr;
		GVariant * reply = g_dbus_connection_call_sync(
		        bus,
		        "org.freedesktop.RealtimeKit1",
		        "/org/freedesktop/RealtimeKit1",
		        "org.freedesktop.DBus.Properties",
		        "Get",
		        g_variant_new("(ss)", "org.freedesktop.RealtimeKit1", prop_name),
		        G_VARIANT_TYPE("(v)"),
		        G_DBUS_CALL_FLAGS_NONE,
		        500,
		        nullptr,
		        &perr);
		if (not reply)
		{
			if (perr)
				g_error_free(perr);
			return fallback;
		}
		GVariant * inner = nullptr;
		g_variant_get(reply, "(v)", &inner);
		int64_t val = fallback;
		if (inner)
		{
			if (g_variant_is_of_type(inner, G_VARIANT_TYPE_INT32))
				val = g_variant_get_int32(inner);
			else if (g_variant_is_of_type(inner, G_VARIANT_TYPE_INT64))
				val = g_variant_get_int64(inner);
			else if (g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32))
				val = g_variant_get_uint32(inner);
			g_variant_unref(inner);
		}
		g_variant_unref(reply);
		return val;
	};

	bool ok = false;
	if (allow_rt)
	{
		const int64_t max_rt_prio = std::clamp<int64_t>(get_prop("MaxRealtimePriority", 20), 1, 20);
		const int64_t max_rttime = std::max<int64_t>(get_prop("RTTimeUSecMax", 200000), 10000);

		struct rlimit rl{};
		if (getrlimit(RLIMIT_RTTIME, &rl) == 0)
		{
			const rlim_t target = static_cast<rlim_t>(max_rttime);
			if (rl.rlim_max == RLIM_INFINITY or rl.rlim_max > target or rl.rlim_cur > target)
			{
				struct rlimit nrl{
				        .rlim_cur = std::min(rl.rlim_cur, target),
				        .rlim_max = std::min(rl.rlim_max, target),
				};
				if (nrl.rlim_cur == 0)
					nrl.rlim_cur = target;
				if (nrl.rlim_max == 0)
					nrl.rlim_max = target;
				setrlimit(RLIMIT_RTTIME, &nrl);
			}
		}

		GError * cerr = nullptr;
		GVariant * reply = g_dbus_connection_call_sync(
		        bus,
		        "org.freedesktop.RealtimeKit1",
		        "/org/freedesktop/RealtimeKit1",
		        "org.freedesktop.RealtimeKit1",
		        "MakeThreadRealtime",
		        g_variant_new("(tu)", tid, static_cast<uint32_t>(max_rt_prio)),
		        nullptr,
		        G_DBUS_CALL_FLAGS_NONE,
		        500,
		        nullptr,
		        &cerr);
		if (reply)
		{
			g_variant_unref(reply);
			U_LOG_I("rt_priority: '%s' (tid %lu) -> rtkit SCHED_RR prio %ld", thread_name, (unsigned long)tid, (long)max_rt_prio);
			ok = true;
		}
		else if (cerr)
		{
			U_LOG_W("rt_priority: '%s' MakeThreadRealtime failed: %s", thread_name, cerr->message);
			g_error_free(cerr);
		}
	}

	if (not ok)
	{
		const int32_t min_nice = static_cast<int32_t>(std::clamp<int64_t>(get_prop("MinNiceLevel", -15), -20, 0));
		GError * cerr = nullptr;
		GVariant * reply = g_dbus_connection_call_sync(
		        bus,
		        "org.freedesktop.RealtimeKit1",
		        "/org/freedesktop/RealtimeKit1",
		        "org.freedesktop.RealtimeKit1",
		        "MakeThreadHighPriority",
		        g_variant_new("(ti)", tid, min_nice),
		        nullptr,
		        G_DBUS_CALL_FLAGS_NONE,
		        500,
		        nullptr,
		        &cerr);
		if (reply)
		{
			g_variant_unref(reply);
			U_LOG_I("rt_priority: '%s' (tid %lu) -> rtkit nice %d", thread_name, (unsigned long)tid, min_nice);
			ok = true;
		}
		else if (cerr)
		{
			U_LOG_W("rt_priority: '%s' MakeThreadHighPriority failed: %s", thread_name, cerr->message);
			g_error_free(cerr);
		}
	}

	g_object_unref(bus);
	return ok;
}

} // namespace wivrn
