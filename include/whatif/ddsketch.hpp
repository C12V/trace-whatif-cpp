#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace whatif {

class DDSketch {
public:
    static constexpr double kDefaultAlpha = 0.01;
    static constexpr std::size_t kMaxAutoSlots = 2000000;
    static constexpr double kMinPositiveValue = 1.0;
    static constexpr double kMaxValue = 1e17;

    static std::size_t required_slots(double alpha,
                                      double min_value = kMinPositiveValue,
                                      double max_value = kMaxValue);

    explicit DDSketch(double alpha = kDefaultAlpha, std::size_t slot_count = 0);

    void add(double value);
    void merge(const DDSketch& other);
    void clear();

    double quantile(double q) const;
    double mean() const noexcept;
    double min() const noexcept { return count_ == 0 ? 0.0 : min_; }
    double max() const noexcept { return count_ == 0 ? 0.0 : max_; }
    uint64_t count() const noexcept { return count_; }
    uint64_t zero_count() const noexcept { return zero_count_; }
    uint64_t negative_clamped_count() const noexcept { return neg_clamped_count_; }
    uint64_t overflow_count() const noexcept { return overflow_count_; }
    double alpha() const noexcept { return alpha_; }
    std::size_t slot_count() const noexcept { return slots_.size(); }

private:
    double alpha_;
    double gamma_;
    double log_gamma_;
    std::vector<uint64_t> slots_;
    uint64_t zero_count_ = 0;
    uint64_t overflow_count_ = 0;
    uint64_t neg_clamped_count_ = 0;
    uint64_t count_ = 0;
    double sum_ = 0.0;
    double min_ = 0.0;
    double max_ = 0.0;

    std::size_t bucket_index(double value) const noexcept;
    double bucket_value(std::size_t idx) const noexcept;
};

}
