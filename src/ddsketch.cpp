#include "whatif/ddsketch.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace whatif {

DDSketch::DDSketch(double alpha, std::size_t slot_count)
    : alpha_(alpha), slots_(slot_count, 0) {
    if (alpha_ <= 0.0 || alpha_ >= 1.0) {
        throw std::invalid_argument("DDSketch alpha must be in (0, 1)");
    }
    if (slot_count == 0) {
        throw std::invalid_argument("DDSketch slot_count must be > 0");
    }
    gamma_ = (1.0 + alpha_) / (1.0 - alpha_);
    log_gamma_ = std::log(gamma_);
}

std::size_t DDSketch::bucket_index(double value) const noexcept {
    // Logarithmic mapping covers [1, 1e17] inside 2048 slots for alpha = 0.01.
    double raw = std::ceil(std::log(value) / log_gamma_);
    if (raw <= 0.0) {
        return 0;
    }
    if (raw >= static_cast<double>(slots_.size())) {
        return slots_.size() - 1;
    }
    return static_cast<std::size_t>(raw);
}

double DDSketch::bucket_value(std::size_t idx) const noexcept {
    return (2.0 * std::pow(gamma_, static_cast<double>(idx))) / (gamma_ + 1.0);
}

void DDSketch::add(double value) {
    if (!std::isfinite(value)) {
        return;
    }
    if (value < 0.0) {
        value = 0.0;
        ++neg_clamped_count_;
    }

    if (count_ == 0) {
        min_ = value;
        max_ = value;
    } else {
        if (value < min_) {
            min_ = value;
        }
        if (value > max_) {
            max_ = value;
        }
    }
    sum_ += value;
    ++count_;

    if (value < kMinPositiveValue) {
        ++zero_count_;
        return;
    }
    if (value > kMaxValue) {
        ++overflow_count_;
        ++slots_.back();
        return;
    }
    ++slots_[bucket_index(value)];
}

void DDSketch::merge(const DDSketch& other) {
    if (other.slots_.size() != slots_.size() || std::fabs(other.alpha_ - alpha_) > 1e-12) {
        throw std::invalid_argument("Incompatible DDSketch parameters for merge");
    }
    if (other.count_ == 0) {
        return;
    }
    if (count_ == 0) {
        min_ = other.min_;
        max_ = other.max_;
    } else {
        min_ = std::min(min_, other.min_);
        max_ = std::max(max_, other.max_);
    }
    sum_ += other.sum_;
    count_ += other.count_;
    zero_count_ += other.zero_count_;
    overflow_count_ += other.overflow_count_;
    neg_clamped_count_ += other.neg_clamped_count_;
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        slots_[i] += other.slots_[i];
    }
}

void DDSketch::clear() {
    std::fill(slots_.begin(), slots_.end(), 0);
    zero_count_ = 0;
    overflow_count_ = 0;
    neg_clamped_count_ = 0;
    count_ = 0;
    sum_ = 0.0;
    min_ = 0.0;
    max_ = 0.0;
}

double DDSketch::mean() const noexcept {
    return count_ == 0 ? 0.0 : (sum_ / static_cast<double>(count_));
}

double DDSketch::quantile(double q) const {
    if (count_ == 0) {
        return 0.0;
    }
    if (q <= 0.0) {
        return min_;
    }
    if (q >= 1.0) {
        return max_;
    }

    double rank = q * static_cast<double>(count_ - 1);
    uint64_t target = static_cast<uint64_t>(std::floor(rank));
    if (target < zero_count_) {
        return 0.0;
    }
    uint64_t cumulative = zero_count_;
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        if (slots_[i] == 0) {
            continue;
        }
        cumulative += slots_[i];
        if (cumulative > target) {
            double est = bucket_value(i);
            return std::clamp(est, min_, max_);
        }
    }
    return max_;
}

}
