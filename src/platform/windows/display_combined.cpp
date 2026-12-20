/**
 * @file src/platform/windows/display_combined.cpp
 * @brief Combined VRAM capture of all outputs on the Windows virtual desktop.
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// local includes
#include "display.h"
#include "misc.h"
#include "src/config.h"
#include "src/logging.h"
#include "utf_utils.h"

namespace platf {
  using namespace std::literals;
}

namespace platf::dxgi {
  struct display_combined_vram_t::impl_t {
    struct child_t {
      std::shared_ptr<display_ddup_vram_t> capture;
      std::string display_name;
      int destination_x = 0;
      int destination_y = 0;
      int source_width = 0;
      int source_height = 0;

      std::thread capture_thread;

      // Access to all fields below is serialized by state_mutex. A child image
      // cannot enter free_images until the compositor has finished with it.
      std::shared_ptr<img_d3d_t> latest;
      std::vector<std::shared_ptr<platf::img_t>> free_images;
      struct shared_texture_t {
        const img_d3d_t *image = nullptr;
        HANDLE handle = nullptr;
        texture2d_t texture;
        keyed_mutex_t mutex;
      };
      std::vector<shared_texture_t> parent_textures;
    };

    explicit impl_t(display_combined_vram_t &display):
        display {display} {
    }

    void fail(child_t &child, capture_e status) {
      BOOST_LOG(error) << "Combined capture failed on output ["sv << child.display_name
                       << "]; every output is required (capture status "sv
                       << static_cast<int>(status) << ')';
      {
        std::scoped_lock lock {state_mutex};
        if (!failure) {
          failure = status;
        }
      }
      frame_cv.notify_one();
    }

    void capture_child(child_t &child) {
      syncThreadDesktop();
      while (!stopping.load(std::memory_order_relaxed)) {
        auto pull_free_image = [this, &child](std::shared_ptr<platf::img_t> &img_out) {
          if (stopping.load(std::memory_order_relaxed)) {
            return false;
          }

          std::scoped_lock lock {state_mutex};
          if (stopping.load(std::memory_order_relaxed)) {
            return false;
          }

          if (child.free_images.empty()) {
            img_out = child.capture->alloc_img();
          } else {
            img_out = std::move(child.free_images.back());
            child.free_images.pop_back();
          }
          return img_out != nullptr;
        };

        std::shared_ptr<platf::img_t> frame;
        auto status = child.capture->snapshot(pull_free_image, frame, 200ms, cursor_requested.load(std::memory_order_relaxed));
        auto release_status = child.capture->release_snapshot();
        if (stopping.load(std::memory_order_relaxed)) {
          return;
        }
        if (release_status != capture_e::ok) {
          fail(child, release_status);
          return;
        }
        if (status == capture_e::timeout) {
          continue;
        }
        if (status != capture_e::ok || !frame) {
          fail(child, status == capture_e::ok ? capture_e::capture_error : status);
          return;
        }

        auto d3d_frame = std::static_pointer_cast<img_d3d_t>(frame);
        {
          std::scoped_lock lock {state_mutex};
          if (stopping.load(std::memory_order_relaxed)) {
            return;
          }

          if (child.latest && child.latest.get() != d3d_frame.get()) {
            child.free_images.emplace_back(std::move(child.latest));
          }
          child.latest = std::move(d3d_frame);
          ++generation;
          last_update_timestamp = frame->frame_timestamp.value_or(std::chrono::steady_clock::now());
        }
        frame_cv.notify_one();
      }
    }

    bool start(bool cursor) {
      if (capture_started) {
        BOOST_LOG(error) << "Combined display capture cannot be restarted on the same backend instance"sv;
        return false;
      }
      capture_started = true;
      cursor_requested.store(cursor, std::memory_order_relaxed);
      stopping.store(false, std::memory_order_relaxed);

      try {
        for (auto &child : children) {
          child.capture_thread = std::thread {&impl_t::capture_child, this, std::ref(child)};
        }
      } catch (const std::system_error &exception) {
        BOOST_LOG(error) << "Failed to start a combined output capture thread: "sv << exception.what();
        stop();
        return false;
      }
      return true;
    }

    void stop() {
      stopping.store(true, std::memory_order_relaxed);
      frame_cv.notify_all();
      for (auto &child : children) {
        if (child.capture_thread.joinable()) {
          child.capture_thread.join();
        }
      }
      std::scoped_lock lock {state_mutex};
      for (auto &child : children) {
        child.parent_textures.clear();
        child.latest.reset();
        child.free_images.clear();
      }
    }

    display_combined_vram_t &display;
    std::vector<child_t> children;
    device1_t parent_device1;

    std::mutex state_mutex;
    std::condition_variable frame_cv;
    std::uint64_t generation = 0;
    std::uint64_t consumed_generation = 0;
    std::optional<capture_e> failure;
    std::chrono::steady_clock::time_point last_update_timestamp {};

    std::atomic<bool> stopping {true};
    std::atomic<bool> cursor_requested {true};
    bool capture_started = false;
  };

  display_combined_vram_t::display_combined_vram_t():
      impl {std::make_unique<impl_t>(*this)} {
  }

  display_combined_vram_t::~display_combined_vram_t() {
    impl->stop();
  }

  int display_combined_vram_t::init(const ::video::config_t &config, const std::string &display_name) {
    if (display_name != combined_display_name) {
      BOOST_LOG(error) << "The combined VRAM backend requires the exact combined display sentinel"sv;
      return -1;
    }

    const int virtual_left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int virtual_top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    env_width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    env_height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (env_width <= 0 || env_height <= 0) {
      BOOST_LOG(error) << "Combined capture could not determine the virtual desktop dimensions"sv;
      return -1;
    }

    struct output_info_t {
      std::string display_name;
      RECT desktop_coordinates;
      std::string adapter_description;
    };

    factory1_t enum_factory;
    auto status = CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &enum_factory);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to create DXGI factory for combined output enumeration [0x"sv
                       << util::hex(status).to_string_view() << ']';
      return -1;
    }

    syncThreadDesktop();
    std::vector<output_info_t> outputs;
    for (UINT adapter_index = 0;; ++adapter_index) {
      adapter_t::pointer adapter_p = nullptr;
      status = enum_factory->EnumAdapters1(adapter_index, &adapter_p);
      if (status == DXGI_ERROR_NOT_FOUND) {
        break;
      }
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to enumerate adapters for combined capture [0x"sv
                         << util::hex(status).to_string_view() << ']';
        return -1;
      }
      adapter_t adapter {adapter_p};

      DXGI_ADAPTER_DESC1 adapter_desc {};
      status = adapter->GetDesc1(&adapter_desc);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to read an adapter descriptor during combined capture initialization [0x"sv
                         << util::hex(status).to_string_view() << ']';
        return -1;
      }

      for (UINT output_index = 0;; ++output_index) {
        output_t::pointer output_p = nullptr;
        status = adapter->EnumOutputs(output_index, &output_p);
        if (status == DXGI_ERROR_NOT_FOUND) {
          break;
        }
        if (FAILED(status)) {
          BOOST_LOG(error) << "Failed to enumerate outputs for combined capture [0x"sv
                           << util::hex(status).to_string_view() << ']';
          return -1;
        }
        output_t output {output_p};

        DXGI_OUTPUT_DESC desc {};
        status = output->GetDesc(&desc);
        if (FAILED(status)) {
          BOOST_LOG(error) << "Failed to read an output descriptor during combined capture initialization [0x"sv
                           << util::hex(status).to_string_view() << ']';
          return -1;
        }
        if (!desc.AttachedToDesktop) {
          continue;
        }

        auto name = utf_utils::to_utf8(desc.DeviceName);
        const auto existing = std::ranges::find_if(outputs, [&name](const output_info_t &candidate) {
          return candidate.display_name == name;
        });
        if (existing != outputs.end()) {
          BOOST_LOG(error) << "Combined capture found duplicate output name ["sv << name
                           << "]; unambiguous per-output capture is required"sv;
          return -1;
        }

        if (desc.Rotation != DXGI_MODE_ROTATION_IDENTITY) {
          BOOST_LOG(error) << "Combined capture does not support rotated output ["sv << name
                           << "] (DXGI rotation "sv << static_cast<int>(desc.Rotation)
                           << "); set every display to landscape with identity rotation"sv;
          return -1;
        }

        const auto &rect = desc.DesktopCoordinates;
        const auto rect_width = static_cast<std::int64_t>(rect.right) - rect.left;
        const auto rect_height = static_cast<std::int64_t>(rect.bottom) - rect.top;
        const auto virtual_right = static_cast<std::int64_t>(virtual_left) + env_width;
        const auto virtual_bottom = static_cast<std::int64_t>(virtual_top) + env_height;
        if (rect_width <= 0 || rect_height <= 0 || rect.left < virtual_left || rect.top < virtual_top ||
            rect.right > virtual_right || rect.bottom > virtual_bottom) {
          BOOST_LOG(error) << "Combined capture output ["sv << name
                           << "] has desktop coordinates outside the virtual desktop; retry after the display topology stabilizes"sv;
          return -1;
        }

        for (const auto &other : outputs) {
          const auto &a = rect;
          const auto &b = other.desktop_coordinates;
          if (std::max(a.left, b.left) < std::min(a.right, b.right) &&
              std::max(a.top, b.top) < std::min(a.bottom, b.bottom)) {
            BOOST_LOG(error) << "Combined capture does not support overlapping or cloned outputs ["
                             << other.display_name << "] and ["sv << name
                             << "]; use extended desktop mode with disjoint output rectangles"sv;
            return -1;
          }
        }

        outputs.push_back({std::move(name), rect, utf_utils::to_utf8(adapter_desc.Description)});
      }
    }

    if (outputs.empty()) {
      BOOST_LOG(error) << "Combined capture found no outputs attached to the desktop"sv;
      return -1;
    }
    if (env_width != GetSystemMetrics(SM_CXVIRTUALSCREEN) || env_height != GetSystemMetrics(SM_CYVIRTUALSCREEN) ||
        virtual_left != GetSystemMetrics(SM_XVIRTUALSCREEN) || virtual_top != GetSystemMetrics(SM_YVIRTUALSCREEN)) {
      BOOST_LOG(error) << "The virtual desktop changed during combined capture initialization; retry capture"sv;
      return -1;
    }

    const output_info_t *parent_output = &outputs.front();
    if (!config::video.adapter_name.empty()) {
      const auto match = std::ranges::find_if(outputs, [](const output_info_t &candidate) {
        return candidate.adapter_description == config::video.adapter_name;
      });
      if (match == outputs.end()) {
        BOOST_LOG(error) << "Combined capture could not find an output on configured adapter ["sv
                         << config::video.adapter_name << ']';
        return -1;
      }
      parent_output = &*match;
    }

    // Use the configured encoder/output adapter for the parent compositor.
    // Other outputs remain independent children with cross-adapter candidates.
    if (display_base_t::init(config, parent_output->display_name)) {
      BOOST_LOG(error) << "Failed to initialize the parent D3D11 compositor for combined capture"sv;
      return -1;
    }
    display_refresh_rate = {0, 1};
    display_refresh_rate_rounded = 0;
    status = device->QueryInterface(IID_ID3D11Device1, (void **) &impl->parent_device1);
    if (FAILED(status) || !impl->parent_device1) {
      BOOST_LOG(error) << "The parent D3D11 device cannot open NT shared capture textures [0x"sv
                       << util::hex(status).to_string_view() << ']';
      return -1;
    }

    offset_x = 0;
    offset_y = 0;
    env_offset_x = virtual_left;
    env_offset_y = virtual_top;
    env_logical_width = env_width;
    env_logical_height = env_height;
    width = env_width;
    height = env_height;
    logical_width = width;
    logical_height = height;
    width_before_rotation = width;
    height_before_rotation = height;
    display_rotation = DXGI_MODE_ROTATION_IDENTITY;
    capture_format = DXGI_FORMAT_UNKNOWN;
    output_name.clear();

    impl->children.resize(outputs.size());
    for (std::size_t index = 0; index < outputs.size(); ++index) {
      auto &child = impl->children[index];
      child.display_name = outputs[index].display_name;
      child.capture = std::make_shared<display_ddup_vram_t>();
      if (child.capture->init(config, child.display_name, true)) {
        BOOST_LOG(error) << "Combined capture requires every attached output, but output ["
                         << child.display_name << "] could not be initialized"sv;
        return -1;
      }
      if (child.capture->display_rotation != DXGI_MODE_ROTATION_IDENTITY) {
        BOOST_LOG(error) << "Combined output ["sv << child.display_name
                         << "] changed to a non-identity rotation during initialization"sv;
        return -1;
      }

      child.destination_x = child.capture->offset_x;
      child.destination_y = child.capture->offset_y;
      child.source_width = child.capture->width;
      child.source_height = child.capture->height;
      if (child.destination_x < 0 || child.destination_y < 0 ||
          static_cast<std::int64_t>(child.destination_x) + child.source_width > width ||
          static_cast<std::int64_t>(child.destination_y) + child.source_height > height) {
        BOOST_LOG(error) << "Combined output ["sv << child.display_name
                         << "] no longer matches the virtual desktop coordinates enumerated initially"sv;
        return -1;
      }
    }

    return 0;
  }

  capture_e display_combined_vram_t::capture(
    const push_captured_image_cb_t &push_captured_image_cb,
    const pull_free_image_cb_t &pull_free_image_cb,
    const std::atomic<bool> *cursor
  ) {
    if (!impl->start(cursor && cursor->load(std::memory_order_relaxed))) {
      return capture_e::capture_error;
    }
    auto stop_children = util::fail_guard([this]() {
      impl->stop();
    });
    return display_base_t::capture(push_captured_image_cb, pull_free_image_cb, cursor);
  }

  capture_e display_combined_vram_t::snapshot(
    const pull_free_image_cb_t &pull_free_image_cb,
    std::shared_ptr<platf::img_t> &img_out,
    std::chrono::milliseconds timeout,
    bool cursor_visible
  ) {
    impl->cursor_requested.store(cursor_visible, std::memory_order_relaxed);
    std::unique_lock lock {impl->state_mutex};
    if (impl->generation == impl->consumed_generation && !impl->failure && !impl->stopping.load(std::memory_order_relaxed)) {
      impl->frame_cv.wait_for(lock, timeout, [this]() {
        return impl->failure || impl->generation != impl->consumed_generation ||
               impl->stopping.load(std::memory_order_relaxed);
      });
    }

    if (impl->stopping.load(std::memory_order_relaxed)) {
      return capture_e::interrupted;
    }
    if (impl->failure) {
      return *impl->failure;
    }
    if (impl->generation == impl->consumed_generation) {
      return capture_e::timeout;
    }
    impl->consumed_generation = impl->generation;

    DXGI_FORMAT combined_format = DXGI_FORMAT_UNKNOWN;
    for (const auto &child : impl->children) {
      // Dummy images can contain only a cursor. They are not sufficient to
      // compose a frame because doing so would silently omit this output.
      if (!child.latest || child.latest->dummy || child.capture->capture_format == DXGI_FORMAT_UNKNOWN) {
        return capture_e::timeout;
      }
      if (combined_format == DXGI_FORMAT_UNKNOWN) {
        combined_format = child.latest->format;
      } else if (child.latest->format != combined_format) {
        BOOST_LOG(error) << "Combined capture requires identical formats on every output; output ["sv
                         << child.display_name << "] uses ["sv << dxgi_format_to_string(child.latest->format)
                         << "] while another output uses ["sv << dxgi_format_to_string(combined_format) << ']';
        return capture_e::capture_error;
      }
      if (child.latest->width != child.source_width || child.latest->height != child.source_height) {
        BOOST_LOG(error) << "Combined output ["sv << child.display_name
                         << "] changed dimensions; reinitializing the entire desktop capture"sv;
        return capture_e::reinit;
      }
    }
    if (capture_format != DXGI_FORMAT_UNKNOWN && capture_format != combined_format) {
      BOOST_LOG(error) << "Combined output capture format changed unexpectedly; refusing to mix encoder image formats"sv;
      return capture_e::capture_error;
    }
    capture_format = combined_format;

    std::shared_ptr<platf::img_t> parent_base;
    if (!pull_free_image_cb(parent_base)) {
      return capture_e::interrupted;
    }
    auto parent = std::static_pointer_cast<img_d3d_t>(parent_base);
    if (complete_img(parent.get(), false)) {
      BOOST_LOG(error) << "Failed to allocate the combined virtual desktop image on the parent D3D11 device"sv;
      return capture_e::capture_error;
    }
    if (!parent->capture_mutex) {
      BOOST_LOG(error) << "The combined virtual desktop image has no keyed mutex"sv;
      return capture_e::capture_error;
    }

    texture_lock_helper parent_lock {parent->capture_mutex.get()};
    if (!parent_lock.lock()) {
      return capture_e::capture_error;
    }
    parent->blank = false;

    // Clear once per composed frame so virtual-desktop gaps are always black.
    const std::array<float, 4> black {0.0f, 0.0f, 0.0f, 0.0f};
    device_ctx->ClearRenderTargetView(parent->capture_rt.get(), black.data());

    for (auto &child : impl->children) {
      const auto &source = child.latest;
      if (!source->capture_mutex || !source->encoder_texture_handle) {
        BOOST_LOG(error) << "Combined output ["sv << child.display_name
                         << "] did not produce a shareable keyed-mutex texture"sv;
        return capture_e::capture_error;
      }

      auto cached = std::ranges::find_if(child.parent_textures, [&source](const impl_t::child_t::shared_texture_t &entry) {
        return entry.image == source.get() && entry.handle == source->encoder_texture_handle;
      });
      if (cached == child.parent_textures.end()) {
        impl_t::child_t::shared_texture_t opened;
        opened.image = source.get();
        opened.handle = source->encoder_texture_handle;
        auto status = impl->parent_device1->OpenSharedResource1(
          source->encoder_texture_handle,
          IID_ID3D11Texture2D,
          (void **) &opened.texture
        );
        if (FAILED(status) || !opened.texture) {
          BOOST_LOG(error) << "Failed to open shared texture from output ["sv << child.display_name
                           << "] on the parent D3D11 device [0x"sv << util::hex(status).to_string_view()
                           << "]; combined capture requires cross-device NT resource sharing"sv;
          return capture_e::capture_error;
        }
        status = opened.texture->QueryInterface(IID_IDXGIKeyedMutex, (void **) &opened.mutex);
        if (FAILED(status) || !opened.mutex) {
          BOOST_LOG(error) << "Failed to query parent-device IDXGIKeyedMutex for output ["sv << child.display_name
                           << "] [0x"sv << util::hex(status).to_string_view() << ']';
          return capture_e::capture_error;
        }
        if (child.parent_textures.size() >= 4) {
          child.parent_textures.erase(child.parent_textures.begin());
        }
        child.parent_textures.push_back(std::move(opened));
        cached = std::prev(child.parent_textures.end());
      }

      texture_lock_helper source_lock {cached->mutex.get()};
      if (!source_lock.lock()) {
        BOOST_LOG(error) << "Failed to lock the latest texture from combined output ["sv << child.display_name << ']';
        return capture_e::capture_error;
      }

      const D3D11_BOX source_box {
        0,
        0,
        0,
        static_cast<UINT>(child.source_width),
        static_cast<UINT>(child.source_height),
        1,
      };
      device_ctx->CopySubresourceRegion(
        parent->capture_texture.get(),
        0,
        static_cast<UINT>(child.destination_x),
        static_cast<UINT>(child.destination_y),
        0,
        cached->texture.get(),
        0,
        &source_box
      );
    }

    parent->frame_timestamp = impl->last_update_timestamp;
    img_out = std::move(parent_base);
    return capture_e::ok;
  }

  capture_e display_combined_vram_t::release_snapshot() {
    return capture_e::ok;
  }
}  // namespace platf::dxgi
