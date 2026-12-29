#ifndef IPCBENCH_SRC_HIST_H_
#define IPCBENCH_SRC_HIST_H_

#include <array>
#include <cstdint>

namespace ipcbench {

// Log-linear histogram: fixed memory for any run length, percentiles within
// 0.8 %, exact min / max / mean.
class Histogram {
 public:
  Histogram() { Reset(); }

  void Reset() {
    count_ = sum_ = max_ = 0;
    min_ = UINT64_MAX;
    buckets_.fill(0);
  }

  void Add(uint64_t value) {
    unsigned i = static_cast<unsigned>(value);
    if (value >= kSubBuckets) {
      const unsigned shift = 63 - __builtin_clzll(value) - 7;
      i = (shift + 1) * kSubBuckets +
          static_cast<unsigned>((value >> shift) - kSubBuckets);
    }
    buckets_[i]++;
    count_++;
    sum_ += value;
    if (value < min_) min_ = value;
    if (value > max_) max_ = value;
  }

  uint64_t count() const { return count_; }
  uint64_t min() const { return min_; }
  uint64_t max() const { return max_; }
  double Mean() const {
    return static_cast<double>(sum_) / static_cast<double>(count_);
  }

  // Returns the smallest bucket upper bound that covers `percent` percent of
  // the samples.
  uint64_t Percentile(double percent) const {
    const double want = static_cast<double>(count_) * percent / 100.0;
    uint64_t seen = 0;
    for (unsigned i = 0; i < buckets_.size(); i++) {
      seen += buckets_[i];
      if (buckets_[i] && static_cast<double>(seen) >= want) {
        uint64_t high = i;
        if (i >= kSubBuckets) {
          const unsigned shift = i / kSubBuckets - 1;
          high = ((uint64_t{i % kSubBuckets} + kSubBuckets + 1) << shift) - 1;
        }
        return high < max_ ? high : max_;
      }
    }
    return max_;
  }

 private:
  static constexpr unsigned kSubBuckets = 128;

  uint64_t count_;
  uint64_t sum_;
  uint64_t min_;
  uint64_t max_;
  std::array<uint64_t, 58 * kSubBuckets> buckets_;
};

}  // namespace ipcbench

#endif  // IPCBENCH_SRC_HIST_H_
