/**
 * @file src/productivity_displays.cpp
 * @brief Host display selector resolution for per-monitor streams.
 */
#include "productivity_displays.h"

// standard includes
#include <algorithm>

// local includes
#include "config.h"
#include "display_device.h"

namespace productivity {

#ifndef _WIN32
  std::vector<display_info_t> enumerate_host_displays() {
    return {};
  }
#endif

  std::optional<display_assignment_t> resolve_display_assignment_from_host(std::string_view requested) {
    if (!requested.empty() && !is_valid_display_name(requested)) {
      return std::nullopt;
    }

    const auto configured_output = display_device::map_output_name(config::video.output_name);
    const auto host_displays = enumerate_host_displays();
    if (!host_displays.empty()) {
      return resolve_display_assignment(host_displays, requested, configured_output);
    }

    // Non-Windows fallback: match against active devices enumerated by libdisplaydevice.
    const auto devices = display_device::enumerate_devices();
    std::vector<display_info_t> active_displays;
    active_displays.reserve(devices.size());
    for (const auto &device : devices) {
      if (!device.m_info || device.m_display_name.empty()) {
        continue;
      }
      display_info_t info;
      info.name = device.m_display_name;
      info.friendly_name = device.m_friendly_name;
      info.has_geometry = true;
      info.x = device.m_info->m_origin_point.m_x;
      info.y = device.m_info->m_origin_point.m_y;
      info.width = static_cast<int>(device.m_info->m_resolution.m_width);
      info.height = static_cast<int>(device.m_info->m_resolution.m_height);
      info.primary = device.m_info->m_primary;
      active_displays.emplace_back(std::move(info));
    }

    return resolve_display_assignment(active_displays, requested, configured_output);
  }

}  // namespace productivity
