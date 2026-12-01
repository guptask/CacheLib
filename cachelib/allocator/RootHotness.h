/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace facebook {
namespace cachelib {

// Hotness of root prefixes. Every access adds to a score that halves every
// `halfLifeSecs`; the time of the last access breaks ties between equal scores.
//
// Recording is lock free: a root maps to a slot of a fixed table, and each
// slot has a few cache-line-sized stripes that threads pick by thread so a hot
// root does not serialize them. Roots that map to the same slot share their
// score, which is fine for ordering roots by hotness. A score is a fixed point
// number with 4 fractional bits that saturates, and decay rounds up so a root
// that was ever accessed keeps a small positive score.
class RootHotness {
 public:
  explicit RootHotness(uint32_t halfLifeSecs = 600, size_t numSlots = 4096)
      : halfLifeSecs_(std::max(1u, halfLifeSecs)),
        numSlots_(std::max<size_t>(1, numSlots)),
        cells_(numSlots_ * kStripes) {}

  void recordAccess(uint64_t root, uint32_t nowSecs, double weight = 1.0) {
    const uint64_t add = static_cast<uint64_t>(
        std::max(1.0, std::min(weight, 1e9) * kScale + 0.5));
    auto& cell = cells_[slotOf(root) * kStripes + stripe()].v;
    uint64_t cur = cell.load(std::memory_order_relaxed);
    for (;;) {
      const uint32_t sec = secOf(cur);
      const uint64_t score = decayed(scoreOf(cur), sec, nowSecs) + add;
      const uint64_t next = pack(std::min<uint64_t>(score, UINT32_MAX),
                                 std::max(sec, nowSecs));
      if (cell.compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
        return;
      }
    }
  }

  // 0 for a root that was never seen.
  double score(uint64_t root, uint32_t nowSecs) const {
    return snapshot(root, nowSecs).score;
  }

  uint32_t lastAccess(uint64_t root) const {
    return snapshot(root, 0).lastAccessSecs;
  }

  // true if `a` is colder than `b`.
  bool colder(uint64_t a, uint64_t b, uint32_t nowSecs) const {
    return colder(snapshot(a, nowSecs), snapshot(b, nowSecs));
  }

  // The coldest of `roots` other than `exclude`. Returns false if there is none.
  bool coldest(const std::vector<uint64_t>& roots,
               uint64_t exclude,
               uint32_t nowSecs,
               uint64_t& out) const {
    return pick(roots, exclude, nowSecs, out, /* hottest */ false);
  }

  bool hottest(const std::vector<uint64_t>& roots,
               uint64_t exclude,
               uint32_t nowSecs,
               uint64_t& out) const {
    return pick(roots, exclude, nowSecs, out, /* hottest */ true);
  }

  // Also forgets the roots that share the slot.
  void forget(uint64_t root) {
    for (size_t i = 0; i < kStripes; ++i) {
      cells_[slotOf(root) * kStripes + i].v.store(0, std::memory_order_relaxed);
    }
  }

  // Number of slots in use. Walks the table.
  size_t size() const {
    size_t n = 0;
    for (size_t slot = 0; slot < numSlots_; ++slot) {
      for (size_t i = 0; i < kStripes; ++i) {
        if (cells_[slot * kStripes + i].v.load(std::memory_order_relaxed) !=
            0) {
          ++n;
          break;
        }
      }
    }
    return n;
  }

 private:
  static constexpr size_t kStripes = 4;
  static constexpr double kScale = 16.0;

  struct alignas(64) Cell {
    // high 32 bits: score in 1/kScale units, low 32 bits: time of the update
    std::atomic<uint64_t> v{0};
  };

  struct Snapshot {
    double score{0};
    uint32_t lastAccessSecs{0};
  };

  static uint64_t pack(uint64_t score, uint32_t sec) {
    return (score << 32) | sec;
  }
  static uint32_t secOf(uint64_t v) { return static_cast<uint32_t>(v); }
  static uint64_t scoreOf(uint64_t v) { return v >> 32; }

  uint64_t decayed(uint64_t score, uint32_t sec, uint32_t nowSecs) const {
    if (nowSecs <= sec || score == 0) {
      return score;
    }
    const double age = static_cast<double>(nowSecs - sec);
    const auto decayed = static_cast<uint64_t>(std::ceil(
        static_cast<double>(score) *
        std::exp2(-age / static_cast<double>(halfLifeSecs_))));
    return std::max<uint64_t>(1, decayed);
  }

  Snapshot snapshot(uint64_t root, uint32_t nowSecs) const {
    Snapshot s;
    double total = 0;
    for (size_t i = 0; i < kStripes; ++i) {
      const uint64_t v = cells_[slotOf(root) * kStripes + i].v.load(
          std::memory_order_relaxed);
      if (v == 0) {
        continue;
      }
      total += static_cast<double>(decayed(scoreOf(v), secOf(v), nowSecs));
      s.lastAccessSecs = std::max(s.lastAccessSecs, secOf(v));
    }
    s.score = total / kScale;
    return s;
  }

  static bool colder(const Snapshot& a, const Snapshot& b) {
    if (a.score != b.score) {
      return a.score < b.score;
    }
    return a.lastAccessSecs < b.lastAccessSecs;
  }

  bool pick(const std::vector<uint64_t>& roots,
            uint64_t exclude,
            uint32_t nowSecs,
            uint64_t& out,
            bool hottest) const {
    bool found = false;
    Snapshot best;
    for (auto root : roots) {
      if (root == exclude) {
        continue;
      }
      const auto s = snapshot(root, nowSecs);
      if (!found || (hottest ? colder(best, s) : colder(s, best))) {
        out = root;
        best = s;
        found = true;
      }
    }
    return found;
  }

  size_t slotOf(uint64_t root) const { return mix(root) % numSlots_; }

  // One stripe per thread, spread round robin.
  static size_t stripe() {
    static std::atomic<size_t> next{0};
    thread_local const size_t mine =
        next.fetch_add(1, std::memory_order_relaxed) % kStripes;
    return mine;
  }

  static uint64_t mix(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x;
  }

  const uint32_t halfLifeSecs_;
  const size_t numSlots_;
  std::vector<Cell> cells_;
};

} // namespace cachelib
} // namespace facebook
