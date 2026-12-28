#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace exch {

// Lock-free log-linear histogram of nanosecond values: 16 buckets per power of two, so a
// reported percentile is within about 6% of the true value.
class LatencyHistogram {
    static constexpr unsigned kSubBits = 4;
    static constexpr std::uint64_t kSubBuckets = 1U << kSubBits;
    static constexpr std::size_t kBuckets = (64 - kSubBits + 1) * kSubBuckets;

public:
    using Counts = std::array<std::uint64_t, kBuckets>;

    void record(std::uint64_t value) {
        buckets_[index_of(value)].fetch_add(1, std::memory_order_relaxed);
    }

    void add_to(Counts& counts) const {
        for (std::size_t i = 0; i < kBuckets; ++i) {
            counts[i] += buckets_[i].load(std::memory_order_relaxed);
        }
    }

    // fraction in (0, 1]. Returns the upper bound of the bucket holding that rank.
    [[nodiscard]] static std::uint64_t percentile(const Counts& counts, double fraction) {
        std::uint64_t total = 0;
        for (const std::uint64_t count : counts) total += count;
        if (total == 0) return 0;
        const auto rank = static_cast<std::uint64_t>(fraction * static_cast<double>(total - 1)) + 1;
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < kBuckets; ++i) {
            seen += counts[i];
            if (seen >= rank) return upper_bound_of(i);
        }
        return upper_bound_of(kBuckets - 1);
    }

private:
    static std::size_t index_of(std::uint64_t value) {
        if (value < kSubBuckets) return static_cast<std::size_t>(value);
        unsigned high_bit = 0;
        for (unsigned step = 32; step != 0; step /= 2) {
            if ((value >> (high_bit + step)) != 0) high_bit += step;
        }
        const unsigned shift = high_bit - kSubBits;
        return static_cast<std::size_t>((shift + 1) * kSubBuckets +
                                        ((value >> shift) & (kSubBuckets - 1)));
    }

    static std::uint64_t upper_bound_of(std::size_t index) {
        if (index < kSubBuckets) return index;
        const auto shift = static_cast<unsigned>(index / kSubBuckets - 1);
        const std::uint64_t lower = (kSubBuckets + index % kSubBuckets) << shift;
        return lower + ((std::uint64_t{1} << shift) - 1);
    }

    std::array<std::atomic<std::uint64_t>, kBuckets> buckets_{};
};

}  // namespace exch
