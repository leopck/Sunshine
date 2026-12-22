/**
 * @file src/productivity_video.h
 * @brief Loss-driven bitrate adaptation and static-screen refinement policy.
 *
 * Both classes are pure policy: no I/O, no locking, no platform types. The
 * control thread owns a BitrateController; the encode thread owns a
 * StaticRefinementTracker.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace productivity_video {

  /**
   * @brief Tuning values for BitrateController.
   *
   * Ratios are in permille so every step is exact integer arithmetic.
   */
  struct bitrate_controller_options_t {
    int floor_permille = 250;  ///< Lowest bitrate as a share of the target.
    int floor_min_kbps = 500;  ///< Absolute lower bound for the floor (never above the target).
    int decrease_permille = 850;  ///< Multiplier applied to the current bitrate on loss.
    int increase_permille = 50;  ///< Additive step, as a share of the target, after a clean run.
    int emit_threshold_permille = 50;  ///< Smallest change, relative to the last emitted bitrate, worth applying.
    std::chrono::milliseconds decrease_cooldown {2000};  ///< Minimum time between two decreases.
    std::chrono::milliseconds clean_window {2000};  ///< Minimum spacing between two counted clean reports.
    int clean_windows_before_increase = 3;  ///< Consecutive counted clean reports before the first increase.
  };

  /**
   * @brief AIMD bitrate controller driven by client loss reports.
   *
   * - No loss at the target: the bitrate stays at the target and nothing is emitted.
   * - Loss: multiply by 0.85, at most once per cooldown, never below the floor.
   * - Clean reports: after enough spaced clean reports, add 5% of the target per
   *   further clean window until the target is reached again.
   */
  class BitrateController {
  public:
    using clock = std::chrono::steady_clock;  ///< Clock used for cooldowns and clean windows.

    /**
     * @brief Create a controller pinned at the target bitrate.
     *
     * @param target_kbps Full bitrate requested by the client, in kbps.
     * @param options Tuning values.
     */
    explicit BitrateController(int target_kbps, bitrate_controller_options_t options = {}):
        options_ {options},
        target_kbps_ {std::max(target_kbps, 0)},
        floor_kbps_ {compute_floor(target_kbps_, options)},
        current_kbps_ {target_kbps_},
        emitted_kbps_ {target_kbps_} {
    }

    /**
     * @brief Feed one loss report.
     *
     * @param loss_count Frames lost since the previous report. Negative values are ignored.
     * @param interval_ms Length of the reported interval. Non-positive values are ignored.
     * @param now Time the report was received.
     * @return New bitrate in kbps when the encoder should be reconfigured.
     */
    std::optional<int> on_loss_report(std::int64_t loss_count, std::int64_t interval_ms, clock::time_point now) {
      if (loss_count < 0 || interval_ms <= 0 || target_kbps_ <= 0) {
        return std::nullopt;
      }

      if (loss_count > 0) {
        clean_windows_ = 0;
        clean_anchor_ = now;
        if (current_kbps_ <= floor_kbps_ || (last_decrease_ && now - *last_decrease_ < options_.decrease_cooldown)) {
          return std::nullopt;
        }
        last_decrease_ = now;
        const auto reduced = static_cast<std::int64_t>(current_kbps_) * options_.decrease_permille / 1000;
        current_kbps_ = static_cast<int>(std::max<std::int64_t>(reduced, floor_kbps_));
        return emit();
      }

      if (current_kbps_ >= target_kbps_) {
        return std::nullopt;
      }
      if (clean_anchor_ && now - *clean_anchor_ < options_.clean_window) {
        return std::nullopt;
      }
      clean_anchor_ = now;
      if (++clean_windows_ < options_.clean_windows_before_increase) {
        return std::nullopt;
      }
      const auto step = std::max<std::int64_t>(static_cast<std::int64_t>(target_kbps_) * options_.increase_permille / 1000, 1);
      current_kbps_ = static_cast<int>(std::min<std::int64_t>(current_kbps_ + step, target_kbps_));
      return emit();
    }

    /**
     * @brief Full bitrate requested by the client, in kbps.
     *
     * @return Target bitrate.
     */
    [[nodiscard]] int target_kbps() const noexcept {
      return target_kbps_;
    }

    /**
     * @brief Bitrate the controller currently asks for, in kbps.
     *
     * @return Current bitrate.
     */
    [[nodiscard]] int current_kbps() const noexcept {
      return current_kbps_;
    }

    /**
     * @brief Lowest bitrate the controller will ask for, in kbps.
     *
     * @return Floor bitrate.
     */
    [[nodiscard]] int floor_kbps() const noexcept {
      return floor_kbps_;
    }

  private:
    static int compute_floor(int target_kbps, const bitrate_controller_options_t &options) {
      const auto ratio_floor = static_cast<std::int64_t>(target_kbps) * options.floor_permille / 1000;
      return static_cast<int>(std::min<std::int64_t>(std::max<std::int64_t>(ratio_floor, options.floor_min_kbps), target_kbps));
    }

    std::optional<int> emit() {
      const auto delta = static_cast<std::int64_t>(current_kbps_) - emitted_kbps_;
      const auto threshold = static_cast<std::int64_t>(emitted_kbps_) * options_.emit_threshold_permille / 1000;
      const bool at_bound = current_kbps_ == target_kbps_ || current_kbps_ == floor_kbps_;
      if (delta == 0 || (!at_bound && (delta < 0 ? -delta : delta) < threshold)) {
        return std::nullopt;
      }
      emitted_kbps_ = current_kbps_;
      return current_kbps_;
    }

    bitrate_controller_options_t options_;
    int target_kbps_;
    int floor_kbps_;
    int current_kbps_;
    int emitted_kbps_;
    int clean_windows_ = 0;
    std::optional<clock::time_point> last_decrease_;
    std::optional<clock::time_point> clean_anchor_;
  };

  /**
   * @brief Spacing between static-screen refinement encodes.
   */
  inline constexpr std::chrono::milliseconds STATIC_REFINEMENT_INTERVAL {100};

  /**
   * @brief Limits how often an unchanged screen is encoded again.
   *
   * After motion stops, the last frame is encoded again a few times so the
   * rate control can sharpen text, then the encoder stays silent until the
   * next captured frame.
   */
  class StaticRefinementTracker {
  public:
    /**
     * @brief Create a tracker.
     *
     * @param max_repeats Extra encodes of the last frame after motion stops.
     */
    explicit StaticRefinementTracker(int max_repeats = 2):
        max_repeats_ {std::max(max_repeats, 0)} {
    }

    /**
     * @brief Record a newly captured frame and refill the refinement budget.
     */
    void on_real_frame() noexcept {
      seen_real_frame_ = true;
      remaining_ = max_repeats_;
    }

    /**
     * @brief Ask whether an idle timeout should encode the last frame again.
     *
     * @return True while refinement budget remains; consumes one repeat.
     */
    bool on_idle_timeout() noexcept {
      if (remaining_ <= 0) {
        return false;
      }
      --remaining_;
      return true;
    }

    /**
     * @brief Whether any captured frame has been seen.
     *
     * @return True after the first on_real_frame().
     */
    [[nodiscard]] bool has_real_frame() const noexcept {
      return seen_real_frame_;
    }

    /**
     * @brief Repeats left before the encoder goes silent.
     *
     * @return Remaining refinement encodes.
     */
    [[nodiscard]] int remaining() const noexcept {
      return remaining_;
    }

  private:
    int max_repeats_;
    int remaining_ = 0;
    bool seen_real_frame_ = false;
  };

}  // namespace productivity_video
