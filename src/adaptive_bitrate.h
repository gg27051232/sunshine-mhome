/**
 * @file src/adaptive_bitrate.h
 * @brief Server-side adaptive bitrate controller (Sunshine MHome Edition).
 *
 * Standard Moonlight clients report packet loss on the control channel
 * (IDX_LOSS_STATS); enhanced clients with a private ABR protocol are not
 * required. The controller steps the encoder bitrate down quickly when
 * loss appears and climbs back slowly after stable intervals, bounded by
 * the client-requested bitrate above and a floor below. The feedback
 * shape (loss proportion as the congestion signal, bitrate as a total
 * budget) follows the approach Foundation Sunshine documents for its
 * ABR; the tier values here are this project's own.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cmath>
#include <optional>

namespace adaptive_bitrate {
  /**
   * @brief Fine-grained bitrate controller driven by loss feedback.
   *
   * Tiers are proportional so steps stay fine at any operating point:
   * severe loss cuts to 70%, moderate loss to 85%, any loss to 92%;
   * recovery adds 6% (at least 250 kbps) after five consecutive clean
   * reports, with a three-report cooldown after every cut so the rate
   * does not oscillate around the congestion point.
   */
  class controller_t {
  public:
    /**
     * @brief Create a controller capped at the client-requested bitrate.
     * @param cap_kbps Client-requested bitrate ceiling in kbps.
     * @param floor_kbps Minimum bitrate in kbps.
     */
    explicit controller_t(int cap_kbps, int floor_kbps = 2000):
        cap_kbps_ {std::max(cap_kbps, 0)},
        floor_kbps_ {std::clamp(floor_kbps, 0, std::max(cap_kbps, 0))},
        current_kbps_ {cap_kbps_} {
    }

    /**
     * @brief Current target bitrate.
     * @return Bitrate in kbps.
     */
    [[nodiscard]] int current_kbps() const {
      return current_kbps_;
    }

    /**
     * @brief Feed one loss report and get the new bitrate when it changes.
     * @param loss_count Packets reported lost since the previous report.
     * @param interval_ms Milliseconds since the previous report.
     * @return New bitrate in kbps, or nullopt when unchanged.
     *
     * @examples
     * auto next = controller.on_feedback(12, 1000);
     * @examples_end
     */
    std::optional<int> on_feedback(int loss_count, int interval_ms) {
      if (cap_kbps_ <= floor_kbps_) {
        return std::nullopt;
      }
      // Normalize to losses per second so report cadence does not matter.
      const double loss_per_second = interval_ms > 0 ? loss_count * 1000.0 / interval_ms : loss_count;
      if (loss_count > 0) {
        clean_reports_ = 0;
        cooldown_reports_ = 3;
        double factor = 0.92;
        if (loss_per_second >= 50) {
          factor = 0.70;
        } else if (loss_per_second >= 10) {
          factor = 0.85;
        }
        return apply(static_cast<int>(std::lround(current_kbps_ * factor)));
      }
      if (cooldown_reports_ > 0) {
        --cooldown_reports_;
        return std::nullopt;
      }
      if (++clean_reports_ < 5) {
        return std::nullopt;
      }
      clean_reports_ = 0;
      const int step = std::max(250, static_cast<int>(std::lround(current_kbps_ * 0.06)));
      return apply(current_kbps_ + step);
    }

  private:
    /**
     * @brief Clamp and store a candidate bitrate.
     * @param candidate_kbps Proposed bitrate in kbps.
     * @return New bitrate when it differs from the current one.
     */
    std::optional<int> apply(int candidate_kbps) {
      const int next = std::clamp(candidate_kbps, floor_kbps_, cap_kbps_);
      if (next == current_kbps_) {
        return std::nullopt;
      }
      current_kbps_ = next;
      return next;
    }

    int cap_kbps_;  ///< Client-requested ceiling.
    int floor_kbps_;  ///< Lower bound.
    int current_kbps_;  ///< Current target.
    int clean_reports_ = 0;  ///< Consecutive loss-free reports.
    int cooldown_reports_ = 0;  ///< Reports to wait before climbing after a cut.
  };
}  // namespace adaptive_bitrate
