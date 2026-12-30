/**
 * @file tests/unit/test_productivity_displays.cpp
 * @brief Unit tests for per-monitor capture groups, display validation/XML, mouse mapping, and feature bits.
 */

// standard includes
#include <array>
#include <chrono>
#include <cstdint>
#include <latch>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef SUNSHINE_TESTS
  // test includes
  #include "../tests_common.h"
  // local includes
  #include <src/compat/moonlight.h>
  #include <src/platform/common.h>
  #include <src/productivity_displays.h>
  #include <src/productivity_session.h>
  #include <src/video.h>
  #include <src/video_capture_groups.h>
#else
  // standalone Linux test build
  #include <gtest/gtest.h>
  #include <src/compat/moonlight.h>
  #include <src/productivity_displays.h>
  #include <src/productivity_session.h>
  #include <src/video_capture_groups.h>

namespace video {
  struct encoder_t {};
}  // namespace video

namespace platf::platform_caps {
  using caps_t = std::uint32_t;
  constexpr caps_t pen_touch = 0x01;
  constexpr caps_t controller_touch = 0x02;
  constexpr caps_t controller_model = 0x04;
}  // namespace platf::platform_caps
#endif

namespace {
  using namespace std::chrono_literals;

  struct mock_capture_ctx_t {
    int id = 0;
  };

  std::vector<productivity::display_info_t> sample_multi_monitor_layout() {
    productivity::display_info_t left;
    left.name = R"(\\.\DISPLAY2)";
    left.friendly_name = "Left 1080p";
    left.has_geometry = true;
    left.x = -1920;
    left.y = 0;
    left.width = 1920;
    left.height = 1080;
    left.primary = false;
    left.has_mode_details = true;
    left.rotation = 0;
    left.refresh_x100 = 5994;
    left.hdr = false;

    productivity::display_info_t primary;
    primary.name = R"(\\.\DISPLAY1)";
    primary.friendly_name = R"(Studio & "HDR" <1>)";
    primary.has_geometry = true;
    primary.x = 0;
    primary.y = -360;
    primary.width = 2560;
    primary.height = 1440;
    primary.primary = true;
    primary.has_mode_details = true;
    primary.rotation = 0;
    primary.refresh_x100 = 14400;
    primary.hdr = true;

    productivity::display_info_t right_portrait;
    right_portrait.name = R"(\\.\DISPLAY3)";
    right_portrait.friendly_name = "Portrait's Edge";
    right_portrait.has_geometry = true;
    right_portrait.x = 2560;
    right_portrait.y = -240;
    right_portrait.width = 1080;
    right_portrait.height = 1920;
    right_portrait.primary = false;
    right_portrait.has_mode_details = true;
    right_portrait.rotation = 90;
    right_portrait.refresh_x100 = 6000;
    right_portrait.hdr = false;

    return {left, primary, right_portrait};
  }
}  // namespace

/**
 * @brief Capture group keys isolate different displays, share the same display, and keep unpinned behavior unchanged.
 */
TEST(ProductivityCaptureGroupTest, SeparatesPinnedDisplaysSharesSameDisplayAndKeepsUnpinned) {
  int starts = 0;
  int stops = 0;
  video::capture_group_pool_t<mock_capture_ctx_t> pool {
    [&starts](mock_capture_ctx_t &ctx) {
      ctx.id = ++starts;
      return 0;
    },
    [&stops](mock_capture_ctx_t &) {
      ++stops;
    },
  };

  video::encoder_t nvenc {};
  video::encoder_t sw {};

  // Two different displays on the same encoder get two separate workers.
  auto d1_a = pool.ref(&nvenc, R"(\\.\DISPLAY1)");
  auto d2 = pool.ref(&nvenc, R"(\\.\DISPLAY2)");
  ASSERT_TRUE(d1_a);
  ASSERT_TRUE(d2);
  EXPECT_NE(d1_a.get(), d2.get());
  EXPECT_EQ(starts, 2);

  // A second session pinned to the same display shares the existing worker.
  auto d1_b = pool.ref(&nvenc, R"(\\.\DISPLAY1)");
  ASSERT_TRUE(d1_b);
  EXPECT_EQ(d1_b.get(), d1_a.get());
  EXPECT_EQ(starts, 2);

  // Unpinned sessions on the same encoder get their own worker, separate from pinned ones.
  auto unpinned_a = pool.ref(&nvenc);
  auto unpinned_b = pool.ref(&nvenc, "");
  ASSERT_TRUE(unpinned_a);
  ASSERT_TRUE(unpinned_b);
  EXPECT_EQ(unpinned_a.get(), unpinned_b.get());
  EXPECT_NE(unpinned_a.get(), d1_a.get());
  EXPECT_NE(unpinned_a.get(), d2.get());
  EXPECT_EQ(starts, 3);

  // Different encoder on the same pinned display gets a separate worker.
  auto d1_sw = pool.ref(&sw, R"(\\.\DISPLAY1)");
  ASSERT_TRUE(d1_sw);
  EXPECT_NE(d1_sw.get(), d1_a.get());
  EXPECT_EQ(starts, 4);

  // Null encoder never acquires a worker.
  EXPECT_FALSE(pool.ref(nullptr));
  EXPECT_FALSE(pool.ref(nullptr, R"(\\.\DISPLAY1)"));

  // Releasing one display does not stop the other display's worker.
  d2 = {};
  EXPECT_EQ(stops, 1);
  EXPECT_EQ(d1_a->id, 1);

  d1_a = {};
  EXPECT_EQ(stops, 1);  // d1_b still holds the DISPLAY1 worker alive.
  d1_b = {};
  EXPECT_EQ(stops, 2);

  unpinned_a = {};
  unpinned_b = {};
  d1_sw = {};
  EXPECT_EQ(stops, 4);
}

/**
 * @brief Upstream PR #6373: an encoder cannot acquire a display once capture withdraws it for reinit.
 */
TEST(ProductivityCaptureDisplayTest, WithdrawsBeforeWaitingForLastEncoder) {
  video::capture_display_t<int> display;
  EXPECT_FALSE(display.acquire());

  auto original = std::make_shared<int>(1);
  display.publish(original);
  auto encoding = display.acquire();
  ASSERT_EQ(encoding, original);

  std::latch ready {1};
  std::latch resume {1};
  std::shared_ptr<int> late;
  std::jthread encoder {[&ready, &resume, &late, &display] {
    ready.count_down();
    resume.wait();
    late = display.acquire();
  }};
  ready.wait();
  display.withdraw();
  resume.count_down();
  encoder.join();

  EXPECT_FALSE(late);
  encoding.reset();
  EXPECT_EQ(original.use_count(), 1);
  original.reset();

  auto replacement = std::make_shared<int>(2);
  display.publish(replacement);
  EXPECT_EQ(display.acquire(), replacement);
}

/**
 * @brief Multi-worker display_switch_state_t tracks pinned workers independently and returns empty while restarting.
 */
TEST(ProductivityCaptureGroupTest, MultiWorkerDisplayStateReportsPinnedActiveAnd503WhileRestarting) {
  video::display_switch_state_t state;
  video::encoder_t nvenc {};
  const std::vector<std::string> names {R"(\\.\DISPLAY1)", R"(\\.\DISPLAY2)", R"(\\.\DISPLAY3)"};

  // No workers -> empty (503).
  EXPECT_TRUE(state.displays().empty());

  state.start_worker();
  // Worker started but not yet published -> empty (503).
  EXPECT_TRUE(state.displays().empty());

  const video::capture_group_key_t key1 {&nvenc, R"(\\.\DISPLAY1)"};
  const video::capture_group_key_t key2 {&nvenc, R"(\\.\DISPLAY2)"};
  state.publish(key1, names, R"(\\.\DISPLAY1)");
  auto single = state.displays();
  ASSERT_EQ(single.size(), 3U);
  EXPECT_TRUE(single[0].active);
  EXPECT_FALSE(single[1].active);
  EXPECT_FALSE(single[2].active);

  // Second pinned worker on the same encoder starts -> empty until it publishes.
  state.start_worker();
  EXPECT_TRUE(state.displays().empty());

  state.publish(key2, names, R"(\\.\DISPLAY2)");
  auto both = state.displays();
  ASSERT_EQ(both.size(), 3U);
  EXPECT_TRUE(both[0].active);
  EXPECT_TRUE(both[1].active);
  EXPECT_FALSE(both[2].active);

  // Worker 2 withdraws for reinit -> empty (503) until it republishes or stops.
  state.withdraw(key2);
  EXPECT_TRUE(state.displays().empty());
  state.stop_worker();

  auto after_stop = state.displays();
  ASSERT_EQ(after_stop.size(), 3U);
  EXPECT_TRUE(after_stop[0].active);
  EXPECT_FALSE(after_stop[1].active);

  state.withdraw(key1);
  state.stop_worker();
  EXPECT_TRUE(state.displays().empty());
}

/**
 * @brief Pinned display selection never falls back to another monitor and ignores global switch requests.
 */
TEST(ProductivitySelectionTest, PinnedSelectionNeverFallsBackAndIgnoresGlobalSwitches) {
  const std::vector<std::string> displays {R"(\\.\DISPLAY1)", R"(\\.\DISPLAY2)"};
  video::display_switch_state_t::request_t switch_req;
  switch_req.generation = 5;
  switch_req.index = 0;
  std::uint64_t applied = 0;

  // Pinned DISPLAY2 ignores a switch request targeting index 0.
  const auto ok = video::select_capture_display(displays, R"(\\.\DISPLAY2)", R"(\\.\DISPLAY1)", R"(\\.\DISPLAY1)", switch_req, applied);
  ASSERT_TRUE(ok.index.has_value());
  EXPECT_EQ(*ok.index, 1);
  EXPECT_EQ(ok.display_name, R"(\\.\DISPLAY2)");
  EXPECT_EQ(applied, 0U);

  // Case mismatch must not match or fall back.
  const auto wrong_case = video::select_capture_display(displays, R"(\\.\display2)", R"(\\.\DISPLAY1)", "", switch_req, applied);
  EXPECT_FALSE(wrong_case.index.has_value());
  EXPECT_TRUE(wrong_case.display_name.empty());

  // When pinned DISPLAY2 disappears, selection returns empty instead of falling back to DISPLAY1.
  const std::vector<std::string> only_first {R"(\\.\DISPLAY1)"};
  const auto disappeared = video::select_capture_display(only_first, R"(\\.\DISPLAY2)", R"(\\.\DISPLAY1)", R"(\\.\DISPLAY2)", switch_req, applied);
  EXPECT_FALSE(disappeared.index.has_value());
  EXPECT_TRUE(disappeared.display_name.empty());

  // Empty enumeration also returns empty with no fallback to configured output.
  const std::vector<std::string> none;
  const auto empty_list = video::select_capture_display(none, R"(\\.\DISPLAY2)", R"(\\.\DISPLAY1)", R"(\\.\DISPLAY2)", switch_req, applied);
  EXPECT_FALSE(empty_list.index.has_value());
  EXPECT_TRUE(empty_list.display_name.empty());

  // Unpinned selection preserves existing behavior: keeps previous display, applies switch once.
  const auto unpinned = video::select_capture_display(displays, "", R"(\\.\DISPLAY2)", R"(\\.\DISPLAY2)", switch_req, applied);
  ASSERT_TRUE(unpinned.index.has_value());
  EXPECT_EQ(*unpinned.index, 0);
  EXPECT_EQ(unpinned.display_name, R"(\\.\DISPLAY1)");
  EXPECT_EQ(applied, 5U);
}

/**
 * @brief Pinned display retry continues for 30 seconds and resets once the display returns.
 */
TEST(ProductivitySelectionTest, PinnedDisplayRetryBoundsWindowToThirtySeconds) {
  video::pinned_display_retry_t retry;
  const auto t0 = video::pinned_display_retry_t::clock::time_point {};

  EXPECT_TRUE(retry.should_continue(t0));
  EXPECT_TRUE(retry.should_continue(t0 + 15s));
  EXPECT_TRUE(retry.should_continue(t0 + 29999ms));
  EXPECT_FALSE(retry.should_continue(t0 + 30s));
  EXPECT_FALSE(retry.should_continue(t0 + 35s));

  // Reopening resets the retry window for any later disconnect.
  retry.reset();
  EXPECT_TRUE(retry.should_continue(t0 + 40s));
  EXPECT_TRUE(retry.should_continue(t0 + 69s));
  EXPECT_FALSE(retry.should_continue(t0 + 70s));
}

/**
 * @brief Display selector validation rejects unsafe inputs and lookup matches only unique host entries.
 */
TEST(ProductivityDisplayLookupTest, ValidatesDisplayNamesAndResolvesAssignments) {
  // Valid selectors.
  EXPECT_TRUE(productivity::is_valid_display_name(R"(\\.\DISPLAY1)"));
  EXPECT_TRUE(productivity::is_valid_display_name("DP-1"));
  EXPECT_TRUE(productivity::is_valid_display_name("HDMI 2"));
  EXPECT_TRUE(productivity::is_valid_display_name("HDMI & DP"));
  EXPECT_TRUE(productivity::is_valid_display_name(std::string(productivity::MAX_DISPLAY_NAME_LENGTH, 'A')));

  // Invalid selectors.
  EXPECT_FALSE(productivity::is_valid_display_name(""));
  EXPECT_FALSE(productivity::is_valid_display_name(std::string(productivity::MAX_DISPLAY_NAME_LENGTH + 1, 'A')));
  EXPECT_FALSE(productivity::is_valid_display_name(" DISPLAY1"));
  EXPECT_FALSE(productivity::is_valid_display_name("DISPLAY1 "));
  EXPECT_FALSE(productivity::is_valid_display_name("DISPLAY\n1"));
  EXPECT_FALSE(productivity::is_valid_display_name("DISPLAY\r1"));
  EXPECT_FALSE(productivity::is_valid_display_name("DISPLAY\t1"));
  EXPECT_FALSE(productivity::is_valid_display_name(std::string_view {"DISPLAY\01", 9}));
  EXPECT_FALSE(productivity::is_valid_display_name("DISPLAY\x7F"));
  EXPECT_FALSE(productivity::is_valid_display_name("DISPLAY\x80"));
  EXPECT_FALSE(productivity::is_valid_display_name(R"(\\.\..\DISPLAY1)"));
  EXPECT_FALSE(productivity::is_valid_display_name(".."));

  const auto layout = sample_multi_monitor_layout();

  // Exact case-sensitive match returns enumerated host display.
  const auto found = productivity::find_display_by_name(layout, R"(\\.\DISPLAY2)");
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(found->name, R"(\\.\DISPLAY2)");
  EXPECT_EQ(found->x, -1920);
  EXPECT_EQ(found->width, 1920);

  // Unknown and wrong-case names are rejected.
  EXPECT_FALSE(productivity::find_display_by_name(layout, R"(\\.\display2)").has_value());
  EXPECT_FALSE(productivity::find_display_by_name(layout, R"(\\.\DISPLAY99)").has_value());

  // Duplicate ambiguous names are rejected.
  auto duplicated = layout;
  duplicated.push_back(layout.front());
  EXPECT_FALSE(productivity::find_display_by_name(duplicated, R"(\\.\DISPLAY2)").has_value());

  // Empty `display=` pins to configured output if set, otherwise primary monitor.
  const auto default_primary = productivity::resolve_display_assignment(layout, "");
  ASSERT_TRUE(default_primary.has_value());
  EXPECT_EQ(default_primary->display.name, R"(\\.\DISPLAY1)");
  EXPECT_EQ(default_primary->desktop.left, -1920);
  EXPECT_EQ(default_primary->desktop.top, -360);
  EXPECT_EQ(default_primary->desktop.width, 5560);
  EXPECT_EQ(default_primary->desktop.height, 2040);
  EXPECT_EQ(default_primary->total_pixels, 7833600ULL);

  const auto default_configured = productivity::resolve_display_assignment(layout, "", R"(\\.\DISPLAY3)");
  ASSERT_TRUE(default_configured.has_value());
  EXPECT_EQ(default_configured->display.name, R"(\\.\DISPLAY3)");
  EXPECT_EQ(default_configured->desktop.left, -1920);
  EXPECT_EQ(default_configured->desktop.width, 5560);

  // Explicit `display=<Name>` pins to that display and still includes full virtual desktop bounds.
  const auto explicit_left = productivity::resolve_display_assignment(layout, R"(\\.\DISPLAY2)");
  ASSERT_TRUE(explicit_left.has_value());
  EXPECT_EQ(explicit_left->display.name, R"(\\.\DISPLAY2)");
  EXPECT_EQ(explicit_left->display.x, -1920);
  EXPECT_EQ(explicit_left->desktop.left, -1920);
  EXPECT_EQ(explicit_left->desktop.top, -360);

  // Unknown explicit display or empty display list returns nullopt (404).
  EXPECT_FALSE(productivity::resolve_display_assignment(layout, R"(\\.\DISPLAY4)").has_value());
  EXPECT_FALSE(productivity::resolve_display_assignment({}, "").has_value());
}

/**
 * @brief XML output escapes all special characters in text and attributes and formats negative coordinates cleanly.
 */
TEST(ProductivityDisplayXmlTest, FormatsEscapedXmlWithNegativeCoordinatesAndOptionalModeTags) {
  auto layout = sample_multi_monitor_layout();
  layout[0].active = false;
  layout[1].active = true;
  layout[2].active = false;
  layout[2].has_mode_details = false;  // Verify optional tags are omitted when absent.

  // Also check XML escaping with forbidden C0 control character stripped.
  const std::string escaped = productivity::xml_escape("A&B<C>D\"E'F\x01G");
  EXPECT_EQ(escaped, "A&amp;B&lt;C&gt;D&quot;E&apos;FG");

  const std::string xml = productivity::format_display_list_xml(200, layout);
  EXPECT_NE(xml.find(R"(status_code="200")"), std::string::npos);
  EXPECT_NE(xml.find(R"(<Name>\\.\DISPLAY2</Name><Active>0</Active>)"), std::string::npos);
  EXPECT_NE(xml.find("<X>-1920</X><Y>0</Y><Width>1920</Width><Height>1080</Height><Primary>0</Primary>"), std::string::npos);
  EXPECT_NE(xml.find("<Rotation>0</Rotation><RefreshX100>5994</RefreshX100><Hdr>0</Hdr>"), std::string::npos);
  EXPECT_NE(xml.find("<FriendlyName>Studio &amp; &quot;HDR&quot; &lt;1&gt;</FriendlyName>"), std::string::npos);
  EXPECT_NE(xml.find("<X>0</X><Y>-360</Y><Width>2560</Width><Height>1440</Height><Primary>1</Primary>"), std::string::npos);
  EXPECT_NE(xml.find("<Rotation>0</Rotation><RefreshX100>14400</RefreshX100><Hdr>1</Hdr>"), std::string::npos);
  EXPECT_NE(xml.find("<FriendlyName>Portrait&apos;s Edge</FriendlyName>"), std::string::npos);

  // Verify status_message attribute escaping on error responses.
  const std::string err_xml = productivity::format_display_list_xml(503, {}, R"(Retry "now" & <soon>)");
  EXPECT_NE(err_xml.find(R"(status_code="503")"), std::string::npos);
  EXPECT_NE(err_xml.find(R"(status_message="Retry &quot;now&quot; &amp; &lt;soon&gt;")"), std::string::npos);
  EXPECT_EQ(err_xml.find("<Display>"), std::string::npos);

  // Verify rotation & rational refresh rate helpers.
  EXPECT_EQ(productivity::dxgi_rotation_to_degrees(1), 0);
  EXPECT_EQ(productivity::dxgi_rotation_to_degrees(2), 90);
  EXPECT_EQ(productivity::dxgi_rotation_to_degrees(3), 180);
  EXPECT_EQ(productivity::dxgi_rotation_to_degrees(4), 270);
  EXPECT_EQ(productivity::dxgi_rotation_to_degrees(99), 0);
  EXPECT_EQ(productivity::refresh_rate_x100(60000, 1001), 5994);
  EXPECT_EQ(productivity::refresh_rate_x100(144, 1), 14400);
  EXPECT_EQ(productivity::refresh_rate_x100(60, 0), 0);
}

/**
 * @brief Virtual-desktop absolute mouse mapping handles negative origins, mixed resolutions, and cross-monitor drags.
 */
TEST(ProductivityMouseMappingTest, MapsVirtualDesktopCoordinatesWithNegativeOriginsAndMixedResolutions) {
  const auto layout = sample_multi_monitor_layout();
  const auto bounds = productivity::virtual_desktop_bounds(layout);
  ASSERT_EQ(bounds.left, -1920);
  ASSERT_EQ(bounds.top, -360);
  ASSERT_EQ(bounds.width, 5560);   // -1920 to 2560 + 1080 = 3640 -> 5560
  ASSERT_EQ(bounds.height, 2040);  // -360 to -240 + 1920 = 1680 -> 2040

  const auto port = productivity::make_virtual_desktop_port(bounds.width, bounds.height);
  ASSERT_EQ(port.offset_x, 0);
  ASSERT_EQ(port.offset_y, 0);
  ASSERT_EQ(port.width, 5560);
  ASSERT_EQ(port.height, 2040);

  // Helper: client sends (host_x - bounds.left, host_y - bounds.top) with reference = (bounds.width, bounds.height).
  // Host adds bounds.left / bounds.top back when Windows maps [0, env_width] x [0, env_height] over the virtual screen.
  const auto roundtrip = [&](float host_x, float host_y, float ref_scale = 1.0f) {
    const float ref_w = static_cast<float>(bounds.width) * ref_scale;
    const float ref_h = static_cast<float>(bounds.height) * ref_scale;
    const float client_x = (host_x - static_cast<float>(bounds.left)) * ref_scale;
    const float client_y = (host_y - static_cast<float>(bounds.top)) * ref_scale;
    const auto mapped = productivity::map_client_to_touchport(port, client_x, client_y, ref_w, ref_h);
    EXPECT_TRUE(mapped.has_value());
    return std::pair {
      static_cast<float>(bounds.left) + mapped->first,
      static_cast<float>(bounds.top) + mapped->second,
    };
  };

  // Top-left and center of Left 1080p monitor at negative X (-1920, 0).
  const auto left_tl = roundtrip(-1920.0f, 0.0f);
  EXPECT_NEAR(left_tl.first, -1920.0f, 1e-3f);
  EXPECT_NEAR(left_tl.second, 0.0f, 1e-3f);

  const auto left_mid = roundtrip(-960.0f, 540.0f);
  EXPECT_NEAR(left_mid.first, -960.0f, 1e-3f);
  EXPECT_NEAR(left_mid.second, 540.0f, 1e-3f);

  // Top-left of Primary 1440p monitor at negative Y (0, -360).
  const auto primary_tl = roundtrip(0.0f, -360.0f);
  EXPECT_NEAR(primary_tl.first, 0.0f, 1e-3f);
  EXPECT_NEAR(primary_tl.second, -360.0f, 1e-3f);

  // Bottom-right of Right portrait monitor (3640, 1680), including scaled client reference size.
  const auto right_br = roundtrip(3640.0f, 1680.0f, 0.5f);
  EXPECT_NEAR(right_br.first, 3640.0f, 1e-3f);
  EXPECT_NEAR(right_br.second, 1680.0f, 1e-3f);

  // Cross-monitor drag: window on Left monitor sends a coordinate over Right portrait monitor.
  const auto drag_across = roundtrip(3100.0f, 1200.0f);
  EXPECT_NEAR(drag_across.first, 3100.0f, 1e-3f);
  EXPECT_NEAR(drag_across.second, 1200.0f, 1e-3f);

  // Out-of-bounds client coordinates clamp cleanly to [0, env_width] x [0, env_height].
  const auto clamped_low = productivity::map_client_to_touchport(port, -50.0f, -10.0f, 5560.0f, 2040.0f);
  ASSERT_TRUE(clamped_low.has_value());
  EXPECT_FLOAT_EQ(clamped_low->first, 0.0f);
  EXPECT_FLOAT_EQ(clamped_low->second, 0.0f);

  const auto clamped_high = productivity::map_client_to_touchport(port, 9999.0f, 9999.0f, 5560.0f, 2040.0f);
  ASSERT_TRUE(clamped_high.has_value());
  EXPECT_FLOAT_EQ(clamped_high->first, 5560.0f);
  EXPECT_FLOAT_EQ(clamped_high->second, 2040.0f);

  // Invalid dimensions fail safely.
  EXPECT_FALSE(productivity::map_client_to_touchport(port, 10.0f, 10.0f, 0.0f, 1080.0f).has_value());
  EXPECT_FALSE(productivity::map_client_to_touchport(productivity::make_virtual_desktop_port(0, 1080), 10.0f, 10.0f, 100.0f, 100.0f).has_value());

  // Unpinned single-monitor port keeps its monitor offset and letterbox margins intact.
  const productivity::abs_mouse_port_t unpinned_left {
    .offset_x = 0,
    .offset_y = 360,
    .width = 1920,
    .height = 1080,
    .env_width = 5560,
    .env_height = 2040,
    .client_offset_x = 0.0f,
    .client_offset_y = 0.0f,
    .scalar_inv = 1.0f,
    .scalar_tpcoords = 1.0f,
  };
  const auto unpinned_center = productivity::map_client_to_touchport(unpinned_left, 960.0f, 540.0f, 1920.0f, 1080.0f);
  ASSERT_TRUE(unpinned_center.has_value());
  EXPECT_FLOAT_EQ(unpinned_center->first, 960.0f);
  EXPECT_FLOAT_EQ(unpinned_center->second, 900.0f);  // 360 + 540
}

/**
 * @brief No productivity feature bit overlaps any upstream platform_caps value, and clipboard type is 0x5580.
 */
TEST(ProductivityProtocolConstantsTest, FeatureBitsNeverOverlapPlatformCapsAndMatchContract) {
  constexpr std::array<std::uint32_t, 5> host_bits {
    LI_FF_CLIPBOARD_V1,
    LI_FF_COMBINED_DISPLAY_V1,
    LI_FF_CLIPBOARD_EXT_FORMATS_V1,
    LI_FF_PRODUCTIVITY_BULK_V1,
    LI_FF_PER_MONITOR_V1,
  };
  constexpr std::array<std::uint32_t, 5> client_bits {
    ML_FF_CLIPBOARD_V1,
    ML_FF_COMBINED_DISPLAY_V1,
    ML_FF_CLIPBOARD_EXT_FORMATS_V1,
    ML_FF_PRODUCTIVITY_BULK_V1,
    ML_FF_PER_MONITOR_V1,
  };

  EXPECT_EQ(static_cast<std::uint32_t>(LI_FF_CLIPBOARD_V1), 0x00100000U);
  EXPECT_EQ(static_cast<std::uint32_t>(LI_FF_COMBINED_DISPLAY_V1), 0x00200000U);
  EXPECT_EQ(static_cast<std::uint32_t>(LI_FF_CLIPBOARD_EXT_FORMATS_V1), 0x00400000U);
  EXPECT_EQ(static_cast<std::uint32_t>(LI_FF_PRODUCTIVITY_BULK_V1), 0x00800000U);
  EXPECT_EQ(static_cast<std::uint32_t>(LI_FF_PER_MONITOR_V1), 0x01000000U);

  const std::uint32_t all_platform_caps =
    platf::platform_caps::pen_touch |
    platf::platform_caps::controller_touch |
    platf::platform_caps::controller_model;

  std::uint32_t combined = 0;
  for (std::size_t i = 0; i < host_bits.size(); ++i) {
    // Each flag must be a single bit, equal on host and client, unique, and disjoint from platform_caps.
    EXPECT_EQ(host_bits[i], client_bits[i]);
    EXPECT_NE(host_bits[i], 0U);
    EXPECT_EQ(host_bits[i] & (host_bits[i] - 1U), 0U);
    EXPECT_EQ(host_bits[i] & all_platform_caps, 0U);
    EXPECT_EQ(host_bits[i] & combined, 0U);
    combined |= host_bits[i];
  }

  // Clipboard control message type moved off 0x5505 to 0x5580.
  EXPECT_EQ(stream::CLIPBOARD_CONTROL_TYPE, 0x5580U);
  EXPECT_NE(stream::CLIPBOARD_CONTROL_TYPE, 0x5504U);
  EXPECT_NE(stream::CLIPBOARD_CONTROL_TYPE, 0x5505U);
}
