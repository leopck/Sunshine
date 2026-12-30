/**
 * @file src/productivity_displays.h
 * @brief Host display validation, XML formatting, and virtual-desktop mouse mapping for per-monitor streams.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace productivity {

  inline constexpr std::size_t MAX_DISPLAY_NAME_LENGTH = 128;  ///< Upper bound for validated display selectors.

  /**
   * @brief Live display selector reported by active capture workers.
   */
  struct live_display_t {
    std::string name;  ///< Exact, case-sensitive capture selector.
    bool active = false;  ///< Whether an active capture worker is capturing this display.
  };

  /**
   * @brief Attached host display with optional desktop geometry and mode metadata.
   */
  struct display_info_t {
    std::string name;  ///< Exact, case-sensitive capture selector (for example `\\.\DISPLAY1`).
    std::string friendly_name;  ///< Optional human-readable label.
    bool has_geometry = false;  ///< Whether desktop coordinates, size, and primary flag are valid.
    int x = 0;  ///< Virtual desktop left coordinate in pixels (may be negative).
    int y = 0;  ///< Virtual desktop top coordinate in pixels (may be negative).
    int width = 0;  ///< Width in pixels in desktop orientation.
    int height = 0;  ///< Height in pixels in desktop orientation.
    bool primary = false;  ///< Whether this display is the primary desktop monitor.
    bool active = false;  ///< Whether capture is currently active on this display.
    bool has_mode_details = false;  ///< Whether rotation, refresh rate, and HDR state are populated.
    int rotation = 0;  ///< Display rotation in degrees: 0, 90, 180, or 270.
    int refresh_x100 = 0;  ///< Refresh rate multiplied by 100 (for example 5994 for 59.94 Hz); 0 if unknown.
    bool hdr = false;  ///< Whether the display is currently outputting HDR.
  };

  /**
   * @brief Validate a client-supplied display selector before matching it against enumerated displays.
   *
   * Accepts printable ASCII selectors up to `MAX_DISPLAY_NAME_LENGTH` bytes, without leading or
   * trailing spaces, control characters, or parent-path traversal (`..`).
   */
  inline bool is_valid_display_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > MAX_DISPLAY_NAME_LENGTH) {
      return false;
    }
    if (name.front() == ' ' || name.back() == ' ') {
      return false;
    }
    if (name.find("..") != std::string_view::npos) {
      return false;
    }
    for (const char ch : name) {
      const auto byte = static_cast<unsigned char>(ch);
      if (byte < 0x20 || byte > 0x7E) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief Match a validated client selector to one unique enumerated host display.
   *
   * Returns a copy of the enumerated entry so callers pass host-owned strings to platform APIs,
   * never raw client text.
   */
  inline std::optional<display_info_t> find_display_by_name(
    std::span<const display_info_t> displays,
    std::string_view requested
  ) {
    if (!is_valid_display_name(requested)) {
      return std::nullopt;
    }

    const display_info_t *matched = nullptr;
    for (const auto &display : displays) {
      if (display.name == requested) {
        if (matched != nullptr) {
          // Reject ambiguous duplicate selectors.
          return std::nullopt;
        }
        matched = &display;
      }
    }

    if (matched == nullptr) {
      return std::nullopt;
    }
    return *matched;
  }

  /**
   * @brief Normalize a rotation angle in degrees to 0, 90, 180, or 270.
   */
  constexpr int normalize_rotation_degrees(int degrees) noexcept {
    switch (degrees) {
      case 0:
      case 90:
      case 180:
      case 270:
        return degrees;
      default:
        return 0;
    }
  }

  /**
   * @brief Convert a DXGI_MODE_ROTATION enum value (1..4) to degrees (0, 90, 180, 270).
   */
  constexpr int dxgi_rotation_to_degrees(int dxgi_rotation) noexcept {
    switch (dxgi_rotation) {
      case 2:  // DXGI_MODE_ROTATION_ROTATE90
        return 90;
      case 3:  // DXGI_MODE_ROTATION_ROTATE180
        return 180;
      case 4:  // DXGI_MODE_ROTATION_ROTATE270
        return 270;
      default:
        return 0;
    }
  }

  /**
   * @brief Convert a rational refresh rate to hundredths of a hertz (for example 60000/1001 -> 5994).
   */
  inline int refresh_rate_x100(std::uint64_t numerator, std::uint64_t denominator) noexcept {
    if (numerator == 0 || denominator == 0) {
      return 0;
    }
    const double scaled = (static_cast<double>(numerator) * 100.0) / static_cast<double>(denominator);
    if (!std::isfinite(scaled) || scaled <= 0.0 || scaled > 1000000.0) {
      return 0;
    }
    return static_cast<int>(std::llround(scaled));
  }

  /**
   * @brief Escape text for safe inclusion in XML elements and double- or single-quoted attributes.
   *
   * Drops C0 control bytes that are illegal in XML 1.0 (all bytes below 0x20 except tab, LF, CR).
   */
  inline std::string xml_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
      const auto byte = static_cast<unsigned char>(ch);
      switch (ch) {
        case '&':
          out.append("&amp;");
          break;
        case '<':
          out.append("&lt;");
          break;
        case '>':
          out.append("&gt;");
          break;
        case '"':
          out.append("&quot;");
          break;
        case '\'':
          out.append("&apos;");
          break;
        default:
          if (byte < 0x20 && ch != '\t' && ch != '\n' && ch != '\r') {
            continue;
          }
          out.push_back(ch);
          break;
      }
    }
    return out;
  }

  /**
   * @brief Merge live capture selectors with optional desktop-device and host DXGI metadata.
   *
   * Keeps the exact order and active state from `live_displays` so only live capturable outputs
   * appear in `GET /displaylist`.
   */
  inline std::vector<display_info_t> merge_display_list(
    std::span<const live_display_t> live_displays,
    std::span<const display_info_t> device_displays,
    std::span<const display_info_t> host_displays
  ) {
    std::vector<display_info_t> result;
    result.reserve(live_displays.size());

    for (const auto &live : live_displays) {
      display_info_t item;
      item.name = live.name;
      item.active = live.active;

      if (const auto host_it = std::ranges::find(host_displays, live.name, &display_info_t::name);
          host_it != host_displays.end()) {
        if (!host_it->friendly_name.empty()) {
          item.friendly_name = host_it->friendly_name;
        }
        if (host_it->has_geometry) {
          item.has_geometry = true;
          item.x = host_it->x;
          item.y = host_it->y;
          item.width = host_it->width;
          item.height = host_it->height;
          item.primary = host_it->primary;
        }
        if (host_it->has_mode_details) {
          item.has_mode_details = true;
          item.rotation = normalize_rotation_degrees(host_it->rotation);
          item.refresh_x100 = host_it->refresh_x100;
          item.hdr = host_it->hdr;
        }
      }

      if (const auto dev_it = std::ranges::find(device_displays, live.name, &display_info_t::name);
          dev_it != device_displays.end()) {
        if (!dev_it->friendly_name.empty()) {
          item.friendly_name = dev_it->friendly_name;
        }
        if (!item.has_geometry && dev_it->has_geometry) {
          item.has_geometry = true;
          item.x = dev_it->x;
          item.y = dev_it->y;
          item.width = dev_it->width;
          item.height = dev_it->height;
          item.primary = dev_it->primary;
        }
      }

      result.emplace_back(std::move(item));
    }

    return result;
  }

  /**
   * @brief Format a `GET /displaylist` XML response in the upstream #6302 schema plus optional mode tags.
   */
  inline std::string format_display_list_xml(
    int status_code,
    std::span<const display_info_t> displays,
    std::string_view status_message = {}
  ) {
    std::string xml;
    xml.reserve(128 + displays.size() * 220);
    xml.append("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n");
    xml.append("<root status_code=\"");
    xml.append(std::to_string(status_code));
    xml.push_back('"');
    if (!status_message.empty()) {
      xml.append(" status_message=\"");
      xml.append(xml_escape(status_message));
      xml.push_back('"');
    }
    xml.push_back('>');

    for (const auto &display : displays) {
      xml.append("<Display>");
      xml.append("<Name>");
      xml.append(xml_escape(display.name));
      xml.append("</Name>");
      xml.append("<Active>");
      xml.push_back(display.active ? '1' : '0');
      xml.append("</Active>");
      if (!display.friendly_name.empty()) {
        xml.append("<FriendlyName>");
        xml.append(xml_escape(display.friendly_name));
        xml.append("</FriendlyName>");
      }
      if (display.has_geometry) {
        xml.append("<X>");
        xml.append(std::to_string(display.x));
        xml.append("</X><Y>");
        xml.append(std::to_string(display.y));
        xml.append("</Y><Width>");
        xml.append(std::to_string(display.width));
        xml.append("</Width><Height>");
        xml.append(std::to_string(display.height));
        xml.append("</Height><Primary>");
        xml.push_back(display.primary ? '1' : '0');
        xml.append("</Primary>");
      }
      if (display.has_mode_details) {
        xml.append("<Rotation>");
        xml.append(std::to_string(normalize_rotation_degrees(display.rotation)));
        xml.append("</Rotation>");
        if (display.refresh_x100 > 0) {
          xml.append("<RefreshX100>");
          xml.append(std::to_string(display.refresh_x100));
          xml.append("</RefreshX100>");
        }
        xml.append("<Hdr>");
        xml.push_back(display.hdr ? '1' : '0');
        xml.append("</Hdr>");
      }
      xml.append("</Display>");
    }

    xml.append("</root>");
    return xml;
  }

  /**
   * @brief Pure touch-port geometry used to map absolute client coordinates into host desktop space.
   */
  struct abs_mouse_port_t {
    int offset_x = 0;  ///< Streamed area horizontal offset in host virtual desktop [0..env_width].
    int offset_y = 0;  ///< Streamed area vertical offset in host virtual desktop [0..env_height].
    int width = 0;  ///< Client surface width mapped by this port.
    int height = 0;  ///< Client surface height mapped by this port.
    int env_width = 0;  ///< Full host virtual desktop width in physical pixels.
    int env_height = 0;  ///< Full host virtual desktop height in physical pixels.
    float client_offset_x = 0.0f;  ///< Horizontal letterbox margin in client coordinates.
    float client_offset_y = 0.0f;  ///< Vertical letterbox margin in client coordinates.
    float scalar_inv = 1.0f;  ///< Inverse scale from client surface to physical capture pixels.
    float scalar_tpcoords = 1.0f;  ///< Physical-to-logical ratio (1.0 when unscaled).
  };

  /**
   * @brief Virtual-desktop bounding box computed from attached displays.
   */
  struct desktop_bounds_t {
    int left = 0;  ///< Minimum X coordinate across all displays (may be negative).
    int top = 0;  ///< Minimum Y coordinate across all displays (may be negative).
    int width = 0;  ///< Total bounding width in pixels.
    int height = 0;  ///< Total bounding height in pixels.

    constexpr bool empty() const noexcept {
      return width <= 0 || height <= 0;
    }
  };

  /**
   * @brief Compute the virtual-desktop bounding box across displays with valid geometry.
   */
  inline desktop_bounds_t virtual_desktop_bounds(std::span<const display_info_t> displays) noexcept {
    bool found = false;
    int min_x = 0;
    int min_y = 0;
    int max_x = 0;
    int max_y = 0;
    for (const auto &d : displays) {
      if (!d.has_geometry || d.width <= 0 || d.height <= 0) {
        continue;
      }
      if (!found) {
        min_x = d.x;
        min_y = d.y;
        max_x = d.x + d.width;
        max_y = d.y + d.height;
        found = true;
      } else {
        min_x = std::min(min_x, d.x);
        min_y = std::min(min_y, d.y);
        max_x = std::max(max_x, d.x + d.width);
        max_y = std::max(max_y, d.y + d.height);
      }
    }
    if (!found) {
      return {};
    }
    return {min_x, min_y, max_x - min_x, max_y - min_y};
  }

  /**
   * @brief Build an absolute-mouse port for a pinned session spanning the full virtual desktop.
   *
   * Pinned sessions receive absolute mouse positions normalized to `[0, env_width] x [0, env_height]`
   * so any window can drive the cursor across all monitors, including negative desktop origins.
   */
  constexpr abs_mouse_port_t make_virtual_desktop_port(int env_width, int env_height) noexcept {
    if (env_width <= 0 || env_height <= 0) {
      return {};
    }
    return abs_mouse_port_t {
      .offset_x = 0,
      .offset_y = 0,
      .width = env_width,
      .height = env_height,
      .env_width = env_width,
      .env_height = env_height,
      .client_offset_x = 0.0f,
      .client_offset_y = 0.0f,
      .scalar_inv = 1.0f,
      .scalar_tpcoords = 1.0f,
    };
  }

  /**
   * @brief Map absolute client coordinates into host virtual-desktop coordinates `[0, env_width] x [0, env_height]`.
   *
   * Shared by `input.cpp::client_to_touchport()` and unit tests.
   */
  inline std::optional<std::pair<float, float>> map_client_to_touchport(
    const abs_mouse_port_t &port,
    float client_x,
    float client_y,
    float ref_width,
    float ref_height
  ) noexcept {
    if (port.width <= 0 || port.height <= 0 || port.env_width <= 0 || port.env_height <= 0 ||
        ref_width <= 0.0f || ref_height <= 0.0f || port.scalar_tpcoords == 0.0f) {
      return std::nullopt;
    }

    const float scalar_x = static_cast<float>(port.width) / ref_width;
    const float scalar_y = static_cast<float>(port.height) / ref_height;

    float x = std::clamp(client_x, 0.0f, ref_width) * scalar_x;
    float y = std::clamp(client_y, 0.0f, ref_height) * scalar_y;

    x = std::clamp(x, port.client_offset_x, (ref_width * scalar_x) - port.client_offset_x);
    y = std::clamp(y, port.client_offset_y, (ref_height * scalar_y) - port.client_offset_y);

    x = (x - port.client_offset_x) * port.scalar_inv;
    y = (y - port.client_offset_y) * port.scalar_inv;

    const float final_x = (x + static_cast<float>(port.offset_x) * port.scalar_tpcoords) / port.scalar_tpcoords;
    const float final_y = (y + static_cast<float>(port.offset_y) * port.scalar_tpcoords) / port.scalar_tpcoords;
    return std::pair {final_x, final_y};
  }

  /**
   * @brief Resolved display assignment returned in `<ProductivityDisplay>` on pinned `/launch` and `/resume`.
   */
  struct display_assignment_t {
    display_info_t display;  ///< Host-enumerated display assigned to this pinned session.
    desktop_bounds_t desktop;  ///< Bounding box of the full virtual desktop across all attached displays.
    std::uint64_t total_pixels = 0;  ///< Sum of Width*Height across all attached displays.
  };

  /**
   * @brief Resolve a `display` query parameter (empty = default capture display, non-empty = exact match)
   *        and compute the virtual-desktop bounding box for `<ProductivityDisplay>`.
   *
   * Never copies raw client text into the returned `display.name`; always returns an enumerated host entry.
   */
  inline std::optional<display_assignment_t> resolve_display_assignment(
    std::span<const display_info_t> displays,
    std::string_view requested,
    std::string_view configured_output = {}
  ) {
    if (displays.empty()) {
      return std::nullopt;
    }

    std::optional<display_info_t> matched;
    if (requested.empty()) {
      // Empty `display=` pins the session to the display Sunshine would capture by default.
      if (!configured_output.empty()) {
        matched = find_display_by_name(displays, configured_output);
      }
      if (!matched) {
        for (const auto &d : displays) {
          if (d.has_geometry && d.primary) {
            matched = d;
            break;
          }
        }
      }
      if (!matched) {
        matched = displays.front();
      }
    } else {
      matched = find_display_by_name(displays, requested);
    }

    if (!matched) {
      return std::nullopt;
    }

    desktop_bounds_t desktop = virtual_desktop_bounds(displays);
    if (desktop.empty() && matched->has_geometry && matched->width > 0 && matched->height > 0) {
      desktop = {matched->x, matched->y, matched->width, matched->height};
    }

    std::uint64_t total_pixels = 0;
    for (const auto &d : displays) {
      if (d.has_geometry && d.width > 0 && d.height > 0) {
        total_pixels += static_cast<std::uint64_t>(d.width) * static_cast<std::uint64_t>(d.height);
      }
    }

    return display_assignment_t {std::move(*matched), desktop, total_pixels};
  }

  /**
   * @brief Enumerate attached host displays with desktop coordinates and mode details.
   *
   * Implemented via DXGI and Win32 QueryDisplayConfig on Windows without starting desktop duplication.
   * Returns an empty list on non-Windows platforms.
   */
  std::vector<display_info_t> enumerate_host_displays();

  /**
   * @brief Validate and resolve a client `display=` or `display=<Name>` parameter against live host displays.
   *
   * Never returns raw client text; returns `std::nullopt` if invalid, absent, or ambiguous.
   */
  std::optional<display_assignment_t> resolve_display_assignment_from_host(std::string_view requested);

}  // namespace productivity
