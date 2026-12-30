/**
 * @file src/video_capture_groups.h
 * @brief Share capture workers only between streams using the same encoder backend.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// local includes
#include "thread_safe.h"

namespace video {
  struct encoder_t;

  /**
   * @brief Share a capture display with encoders without extending its lifetime between sessions.
   *
   * Adapted from upstream LizardByte/Sunshine PR #6373 to prevent encoders from acquiring
   * a retiring display while capture waits to reinitialize.
   *
   * @tparam T Display type owned by the capture worker.
   */
  template<class T>
  class capture_display_t {
  public:
    /**
     * @brief Make a fully initialized display available to encoders.
     * @param display Display owned by the capture worker.
     */
    void publish(const std::shared_ptr<T> &display) {
      std::lock_guard lock {mutex_};
      current_ = display;
    }

    /**
     * @brief Stop new acquisitions before waiting for existing encoders to release the display.
     */
    void withdraw() {
      std::lock_guard lock {mutex_};
      current_.reset();
    }

    /**
     * @brief Pin the display for one encoding session in a single ownership check.
     * @return A strong reference, or an empty pointer during startup or reinitialization.
     */
    std::shared_ptr<T> acquire() {
      std::lock_guard lock {mutex_};
      return current_.lock();
    }

  private:
    std::mutex mutex_;  ///< Serializes acquisition with display replacement.
    std::weak_ptr<T> current_;  ///< Display currently accepting encoding sessions.
  };

  /**
   * @brief Identity of one capture worker: encoder backend plus optional pinned display selector.
   */
  struct capture_group_key_t {
    const encoder_t *encoder = nullptr;  ///< Stable encoder backend identity.
    std::string pinned_display;  ///< Empty for unpinned sessions; exact display selector when pinned.

    bool operator==(const capture_group_key_t &) const = default;
    auto operator<=>(const capture_group_key_t &) const = default;
  };

  /**
   * @brief Broadcast the latest monitor request to every active capture group and track live outputs.
   */
  class display_switch_state_t {
  public:
    /**
     * @brief A capture selector shared by every running capture worker.
     */
    struct display_t {
      std::string name;  ///< Exact, case-sensitive capture selector.
      bool active = false;  ///< Whether capture is active on this display.
    };

    /**
     * @brief Monitor request observed by one capture worker.
     */
    struct request_t {
      std::uint64_t generation = 0;  ///< Changes whenever a monitor request is consumed.
      std::optional<int> index;  ///< Requested monitor index for the current stream epoch.

      /**
       * @brief Apply a switch once to this worker's refreshed display list.
       *
       * @param display_index Selected display, already kept by name across re-enumeration.
       * @param display_count Number of displays in the refreshed list.
       * @param applied_generation Last switch applied by this worker.
       */
      void apply(int &display_index, std::size_t display_count, std::uint64_t &applied_generation) const {
        if (generation == applied_generation || !index.has_value() || display_count == 0) {
          return;
        }
        display_index = std::clamp(*index, 0, static_cast<int>(display_count) - 1);
        applied_generation = generation;
      }
    };

    /**
     * @brief Start a capture group, resetting stale requests between streaming sessions.
     */
    void start_worker() {
      std::lock_guard lock {mutex_};
      if (workers_++ == 0) {
        request_ = {};
      }
    }

    /**
     * @brief Release a stopped capture group's participation in the stream epoch.
     */
    void stop_worker() {
      std::lock_guard lock {mutex_};
      if (--workers_ == 0) {
        outputs_.clear();
      }
    }

    /**
     * @brief Publish a capture worker's enumerated selectors after its display opens.
     * @param key Capture group identity `(encoder, pinned_display)`.
     * @param names Selectors in capture order.
     * @param active Exact selector opened by this worker.
     */
    void publish(capture_group_key_t key, std::vector<std::string> names, std::string active) {
      std::lock_guard lock {mutex_};
      outputs_[std::move(key)] = {std::move(names), std::move(active)};
    }

    /**
     * @brief Publish an unpinned worker's selectors by index (upstream PR #6302 convenience).
     */
    void publish(const encoder_t &encoder, const std::vector<std::string> &names, int active) {
      if (active < 0 || static_cast<std::size_t>(active) >= names.size()) {
        return;
      }
      publish(capture_group_key_t {&encoder, {}}, names, names[static_cast<std::size_t>(active)]);
    }

    /**
     * @brief Withdraw a capture worker's selectors during reinitialization or shutdown.
     */
    void withdraw(const capture_group_key_t &key) {
      std::lock_guard lock {mutex_};
      outputs_.erase(key);
    }

    /**
     * @brief Withdraw an unpinned worker's selectors.
     */
    void withdraw(const encoder_t &encoder) {
      withdraw(capture_group_key_t {&encoder, {}});
    }

    /**
     * @brief List outputs that every running capture worker can unambiguously select.
     * @return Empty list while capture is starting or any worker is reinitializing.
     */
    std::vector<display_t> displays() const {
      std::lock_guard lock {mutex_};
      std::vector<display_t> result;
      if (workers_ == 0 || outputs_.empty() || outputs_.size() != workers_) {
        return result;
      }
      const bool has_pinned = std::ranges::any_of(outputs_, [](const auto &entry) {
        return !entry.first.pinned_display.empty();
      });
      for (const auto &name : outputs_.begin()->second.names) {
        if (selectable(name)) {
          const bool active = has_pinned
            ? std::ranges::any_of(outputs_, [&name](const auto &entry) {
                return entry.second.active == name;
              })
            : std::ranges::all_of(outputs_, [&name](const auto &entry) {
                return entry.second.active == name;
              });
          result.push_back({name, active});
        }
      }
      return result;
    }

    /**
     * @brief Consume pending requests once and share their generation with every worker.
     *
     * @param event Shared monitor-switch event produced by input handling.
     * @return Most recent request, even when another worker consumed the raw event.
     */
    request_t poll(const safe::mail_raw_t::event_t<int> &event) {
      std::lock_guard lock {mutex_};
      if (const auto request = event->try_pop(); request.has_value()) {
        request_.index = *request;
        ++request_.generation;
      }
      return request_;
    }

  private:
    struct outputs_t {
      std::vector<std::string> names;  ///< Client selectors in native capture order.
      std::string active;  ///< Output currently opened by this worker.
    };

    bool selectable(const std::string &name) const {
      return !name.empty() && workers_ != 0 && outputs_.size() == workers_ &&
             std::ranges::all_of(outputs_, [&name](const auto &entry) {
               return std::ranges::count(entry.second.names, name) == 1;
             });
    }

    mutable std::mutex mutex_;  ///< Serializes event consumption and capture group lifetimes.
    std::map<capture_group_key_t, outputs_t> outputs_;  ///< Open devices by capture worker key.
    std::size_t workers_ = 0;  ///< Number of active capture groups.
    request_t request_;  ///< Latest request shared during this streaming epoch.
  };

  /**
   * @brief Access the monitor switch requests and live output state shared by capture workers.
   */
  display_switch_state_t &capture_display_switches();

  /**
   * @brief Result of selecting a display for an unpinned or pinned capture worker.
   */
  struct display_selection_result_t {
    std::optional<int> index;  ///< Selected index in `display_names`, or empty if a pinned display is absent.
    std::string display_name;  ///< Display name to open, or empty when a pinned display is unavailable.
  };

  /**
   * @brief Choose which display a capture worker should open.
   *
   * A pinned worker ignores `configured_output`, `previous_display_name`, and global display-switch
   * requests, matches `pinned_display` case-sensitively, and never falls back to another monitor.
   * An unpinned worker preserves the existing fallback and hotkey-switching behavior.
   */
  inline display_selection_result_t select_capture_display(
    std::span<const std::string> display_names,
    std::string_view pinned_display,
    std::string_view configured_output,
    std::string_view previous_display_name,
    const display_switch_state_t::request_t &switch_request,
    std::uint64_t &applied_generation
  ) {
    if (!pinned_display.empty()) {
      for (std::size_t i = 0; i < display_names.size(); ++i) {
        if (display_names[i] == pinned_display) {
          return {static_cast<int>(i), display_names[i]};
        }
      }
      return {std::nullopt, {}};
    }

    if (display_names.empty()) {
      return {std::nullopt, std::string {configured_output}};
    }

    int index = 0;
    if (!previous_display_name.empty()) {
      for (std::size_t i = 0; i < display_names.size(); ++i) {
        if (display_names[i] == previous_display_name) {
          index = static_cast<int>(i);
          break;
        }
      }
    } else if (!configured_output.empty()) {
      for (std::size_t i = 0; i < display_names.size(); ++i) {
        if (display_names[i] == configured_output) {
          index = static_cast<int>(i);
          break;
        }
      }
    }

    switch_request.apply(index, display_names.size(), applied_generation);
    return {index, display_names[static_cast<std::size_t>(index)]};
  }

  /**
   * @brief Retry budget before ending a pinned session whose monitor disappeared.
   */
  inline constexpr std::chrono::seconds PINNED_DISPLAY_RETRY_TIMEOUT {30};

  /**
   * @brief Tracks the bounded retry window when a pinned display disconnects during capture.
   */
  class pinned_display_retry_t {
  public:
    using clock = std::chrono::steady_clock;  ///< Monotonic clock used to bound retries.

    explicit pinned_display_retry_t(std::chrono::milliseconds timeout = PINNED_DISPLAY_RETRY_TIMEOUT):
        timeout_ {timeout} {
    }

    /**
     * @brief Clear the active retry timer after the pinned display reopens.
     */
    void reset() noexcept {
      started_at_.reset();
    }

    /**
     * @brief Record a failed attempt to find or open the pinned display.
     * @param now Current steady-clock timestamp.
     * @return True while retries remain within the timeout window; false once expired.
     */
    bool should_continue(clock::time_point now) noexcept {
      if (!started_at_) {
        started_at_ = now;
        return timeout_.count() > 0;
      }
      return (now - *started_at_) < timeout_;
    }

  private:
    std::chrono::milliseconds timeout_;  ///< Maximum retry duration before giving up.
    std::optional<clock::time_point> started_at_;  ///< Timestamp of the first failed attempt.
  };

  /**
   * @brief Maintain independent capture worker lifetimes keyed by `(encoder, pinned_display)`.
   *
   * @tparam T Capture worker context managed by safe::shared_t.
   */
  template<class T>
  class capture_group_pool_t {
  public:
    using group_t = safe::shared_t<T>;  ///< Reference-counted capture worker storage.
    using ptr_t = typename group_t::ptr_t;  ///< Handle keeping one worker alive.

    /**
     * @brief Configure the callbacks that start and stop each capture worker.
     *
     * @param construct Callback starting a newly referenced worker group.
     * @param destruct Callback stopping a group after its final stream leaves.
     */
    capture_group_pool_t(typename group_t::construct_f construct, typename group_t::destruct_f destruct):
        construct_ {std::move(construct)},
        destruct_ {std::move(destruct)} {
    }

    /**
     * @brief Acquire the capture worker for an unpinned stream's encoder backend.
     *
     * @param encoder Stable encoder identity; null does not acquire a group.
     * @return Shared worker handle, or an empty handle when startup fails.
     */
    ptr_t ref(const encoder_t *encoder) {
      return ref(encoder, {});
    }

    /**
     * @brief Acquire the capture worker for `(encoder, pinned_display)`.
     *
     * Two sessions with the same encoder and same pinned display share one worker; different
     * displays or pinned vs unpinned sessions receive independent workers.
     *
     * @param encoder Stable encoder identity; null does not acquire a group.
     * @param pinned_display Exact display selector for pinned sessions, or empty for unpinned.
     * @return Shared worker handle, or an empty handle when startup fails.
     */
    ptr_t ref(const encoder_t *encoder, std::string_view pinned_display) {
      if (!encoder) {
        return {};
      }
      std::lock_guard lock {mutex_};
      capture_group_key_t key {encoder, std::string {pinned_display}};
      auto &group = groups_[std::move(key)];
      if (!group) {
        group = std::make_unique<group_t>(construct_, destruct_);
      }
      return group->ref();
    }

  private:
    typename group_t::construct_f construct_;  ///< Worker startup callback.
    typename group_t::destruct_f destruct_;  ///< Worker shutdown callback.
    std::mutex mutex_;  ///< Protects stable group allocation.
    std::map<capture_group_key_t, std::unique_ptr<group_t>> groups_;  ///< One group per `(encoder, pinned_display)`.
  };
}  // namespace video
