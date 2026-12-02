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
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace facebook {
namespace cachelib {

// Evicts whole slabs of the coldest root to Navy and promotes them back, see
// CacheAllocator::allocateWithRoot. Needs a Navy cache.
struct RootSlabTierConfig {
  bool enabled{false};

  // a root's access count halves after this long without accesses.
  uint32_t hotnessHalfLifeSecs{600};

  // period of the background demotions and promotions of the tier. 0 leaves
  // the worker to grant slabs to roots and promote queued rests, on demand.
  std::chrono::milliseconds workerInterval{0};

  // the worker demotes cold slabs while a pool has fewer free slabs.
  uint32_t minFreeSlabsPerPool{1};

  // limit of slabs the worker demotes or promotes per pool and iteration.
  uint32_t maxSlabsPerIteration{2};

  // A rooted allocation that finds nothing of its root to evict asks the
  // background root slab worker for a slab (see
  // CacheAllocator::grantSlabToRoot) and waits up to this long for it. No
  // slab is ever released on the allocating thread: a release waits for the
  // items of the slab to be let go, and their holders may be waiting for the
  // allocating thread. Short, since the allocation simply fails if the slab
  // comes later, as one that finds nothing to evict does. 0 does not wait;
  // the allocation fails and a later one finds the slab.
  uint32_t slabRequestWaitMs{20};

  // A root that took a slab of a class keeps its slabs of that class for at
  // least this long: they are not taken away for another root or demoted,
  // so that slabs do not go back and forth between roots that each need one.
  // The root may still give up its own emptiest slab, see grantSlabToRoot().
  uint32_t slabHoldMs{1000};

  // A promotion that can not get DRAM for a whole image keeps the image in
  // Navy and holds off further promotions of the root for this long.
  uint32_t promoteRetryIntervalMs{100};

  // A read miss whose key is in an image another thread is promoting, or
  // whose root is being demoted, waits up to this long for that to finish,
  // then looks again. The work it waits for always ends, and a read that
  // missed holds no item of the root, so the wait is safe; it is long enough
  // for a demotion to be written to navy. 0 returns the miss.
  uint32_t missWaitMs{1000};

  // A demoted slab is written as images of about this many bytes each, every
  // one with its own key filter, so that a read miss reads and promotes one
  // chunk instead of the whole slab. 0 writes one image per slab.
  uint32_t imageChunkBytes{256 * 1024};
};

struct RootSlabTierStats {
  uint64_t slabsDemoted{0};
  uint64_t itemsDemoted{0};
  uint64_t slabsPromoted{0};
  uint64_t itemsPromoted{0};
  // images navy refused; their items were dropped.
  uint64_t imageWriteFailures{0};
  // images navy evicted before they were promoted.
  uint64_t imagesDropped{0};
  // promoted items whose memory could not be filled, or whose image navy
  // evicted while a promotion held it.
  uint64_t itemsLostOnPromote{0};
  // stale image copies skipped on promotion because the key was written or
  // removed after its slab went to navy.
  uint64_t itemsSuperseded{0};
  uint64_t imagesInNvm{0};
  // slabs a root without anything to evict took from another root while the
  // tier is not active, see CacheAllocator::reclaimRootSlab().
  uint64_t slabsReclaimed{0};
  // slabs a root gave up to allocate because its eviction search found
  // nothing, see CacheAllocator::grantSlabToRoot().
  uint64_t ownSlabsReleased{0};
  // slabs the background worker gave to roots that asked for one, and
  // requests it could not serve, see CacheAllocator::grantSlabToRoot().
  uint64_t slabsGranted{0};
  uint64_t slabRequestsFailed{0};
};

// Bloom filter of the keys of one slab image, kept in DRAM with the image's
// index entry so that a read miss only reads the images that may hold its key.
// About 10 bits and 4 probes per key, for roughly a 1% false positive rate.
// An empty filter may contain any key.
class SlabImageKeyFilter {
 public:
  static constexpr uint32_t kBitsPerKey = 10;
  static constexpr uint32_t kProbes = 4;

  // 64-bit FNV-1a of the key, mixed. Stable within a process, which is all
  // the index needs since it is not persisted.
  static uint64_t hashKey(std::string_view key) noexcept {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const char c : key) {
      h ^= static_cast<uint8_t>(c);
      h *= 0x100000001b3ULL;
    }
    // murmur3 finalizer, so both halves are usable as independent hashes
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
  }

  SlabImageKeyFilter() = default;

  explicit SlabImageKeyFilter(const std::vector<uint64_t>& keyHashes) {
    if (keyHashes.empty()) {
      return;
    }
    const size_t numBits =
        std::max<size_t>(64, keyHashes.size() * kBitsPerKey);
    words_.assign((numBits + 63) / 64, 0);
    for (const auto h : keyHashes) {
      forEachProbe(h, [this](size_t bit) {
        words_[bit / 64] |= uint64_t{1} << (bit % 64);
      });
    }
  }

  bool mayContain(uint64_t keyHash) const noexcept {
    if (words_.empty()) {
      return true;
    }
    bool all = true;
    forEachProbe(keyHash, [this, &all](size_t bit) {
      all = all && (words_[bit / 64] & (uint64_t{1} << (bit % 64))) != 0;
    });
    return all;
  }

  bool empty() const noexcept { return words_.empty(); }

  size_t sizeBytes() const noexcept { return words_.size() * sizeof(uint64_t); }

 private:
  // double hashing: probe i is h1 + i * h2
  template <typename Fn>
  void forEachProbe(uint64_t h, Fn&& fn) const {
    const size_t numBits = words_.size() * 64;
    const uint64_t h1 = h & 0xffffffffULL;
    const uint64_t h2 = (h >> 32) | 1;
    for (uint32_t i = 0; i < kProbes; ++i) {
      fn(static_cast<size_t>((h1 + i * h2) % numBits));
    }
  }

  std::vector<uint64_t> words_;
};

// Navy key prefix of the objects that hold the items of one evicted slab.
inline constexpr std::string_view kSlabImageKeyPrefix = "\x01\x02slab-image:";

inline bool isSlabImageKey(std::string_view key) {
  return key.size() >= kSlabImageKeyPrefix.size() &&
         key.substr(0, kSlabImageKeyPrefix.size()) == kSlabImageKeyPrefix;
}

// A slab image is a sequence of records:
//   u32 keySize | key | u32 payloadSize | payload
// where the payload is a serialized NvmItem.
class SlabImageWriter {
 public:
  // @param headroom  bytes kept free in front of the records, for a header the
  //                  caller writes in place, so that the image is not copied
  //                  to be wrapped (see NvmCache::putSlabImage)
  // @param reserve   expected size of the records
  explicit SlabImageWriter(size_t headroom = 0, size_t reserve = 0)
      : headroom_(headroom) {
    buf_.reserve(headroom + reserve);
    buf_.resize(headroom);
  }

  void add(std::string_view key, std::string_view payload) {
    append(static_cast<uint32_t>(key.size()));
    buf_.append(key);
    append(static_cast<uint32_t>(payload.size()));
    buf_.append(payload);
    ++numRecords_;
  }

  // Adds a record whose payload the caller writes in place, so that it is not
  // built elsewhere and copied in.
  // @return where the `payloadSize` bytes of the payload go; valid until the
  //         next call that adds to the writer
  char* addInPlace(std::string_view key, size_t payloadSize) {
    append(static_cast<uint32_t>(key.size()));
    buf_.append(key);
    append(static_cast<uint32_t>(payloadSize));
    const size_t at = buf_.size();
    buf_.resize(at + payloadSize);
    ++numRecords_;
    return buf_.data() + at;
  }

  // A point to go back to with rollback(), e.g. when a payload could not be
  // written after addInPlace().
  struct Mark {
    size_t bufferSize;
    size_t numRecords;
  };
  Mark mark() const noexcept { return {buf_.size(), numRecords_}; }
  void rollback(Mark m) {
    buf_.resize(m.bufferSize);
    numRecords_ = m.numRecords;
  }

  // the records
  std::string_view data() const noexcept {
    return std::string_view(buf_).substr(headroom_);
  }
  size_t numRecords() const noexcept { return numRecords_; }

  // the headroom followed by the records
  char* buffer() noexcept { return buf_.data(); }
  size_t bufferSize() const noexcept { return buf_.size(); }
  size_t headroom() const noexcept { return headroom_; }

 private:
  void append(uint32_t v) {
    buf_.append(reinterpret_cast<const char*>(&v), sizeof(v));
  }

  size_t headroom_{0};
  std::string buf_;
  size_t numRecords_{0};
};

class SlabImageReader {
 public:
  explicit SlabImageReader(std::string_view data) : data_(data) {}

  // Reads the next record. Returns false at the end or on malformed data.
  bool next(std::string_view& key, std::string_view& payload) {
    return readSized(key) && readSized(payload);
  }

 private:
  bool readSized(std::string_view& out) {
    uint32_t size;
    if (data_.size() - pos_ < sizeof(size)) {
      return false;
    }
    std::memcpy(&size, data_.data() + pos_, sizeof(size));
    pos_ += sizeof(size);
    if (data_.size() - pos_ < size) {
      return false;
    }
    out = data_.substr(pos_, size);
    pos_ += size;
    return true;
  }

  std::string_view data_;
  size_t pos_{0};
};

// In-memory index of the slab images that sit in Navy, by root. Not persisted:
// images left in Navy after a restart are only ever reclaimed by Navy.
//
// Stale keys. A key of a root that is written or removed while a copy of it
// sits in an image of the root is recorded as superseded, so promotion skips
// the copy. Recording happens while the root has images and also while a
// demotion or promotion of the root is in flight (see Hold): a demotion
// collects items before its image is indexed, a promotion inserts items after
// its images left the index, and a write in either window must not be missed.
// Keys are recorded by their 64-bit hash (SlabImageKeyFilter::hashKey()); a
// collision only makes a promotion drop a copy it could have kept.
//
// The index is split in shards by root, each with its own lock, so roots that
// fall in different shards do not contend. Every call is about one root, or
// about one image, whose key names its root (see makeKey()), except roots()
// and numImages().
class RootNvmIndex {
 public:
  struct Image {
    std::string key;
    uint32_t numItems{0};
    uint64_t bytes{0};
    int8_t pid{0};
    // keys of the image's records; empty may contain any key
    SlabImageKeyFilter keys{};
  };

  using KeyHashSet = std::unordered_set<uint64_t>;

  static constexpr size_t kShards = 64;

  // Keeps recording superseded keys of a root while it is alive. Taken by a
  // demotion before its slab release starts and by a promotion before it
  // takes images.
  //
  // A demotion unlinks the slab's items before their image is indexed, so a
  // read in between finds the key nowhere. Reads wait for the demotions of
  // their root (waitForDemotions()) to close that window.
  class Hold {
   public:
    enum class Kind { kPromotion, kDemotion };

    Hold() = default;
    Hold(RootNvmIndex& idx, uint64_t root, Kind kind = Kind::kPromotion)
        : idx_(&idx), root_(root), kind_(kind) {
      idx_->beginHold(root_, kind_);
    }
    Hold(Hold&& other) noexcept
        : idx_(std::exchange(other.idx_, nullptr)),
          root_(other.root_),
          kind_(other.kind_) {}
    Hold& operator=(Hold&& other) noexcept {
      if (this != &other) {
        reset();
        idx_ = std::exchange(other.idx_, nullptr);
        root_ = other.root_;
        kind_ = other.kind_;
      }
      return *this;
    }
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;
    ~Hold() { reset(); }

    void reset() {
      if (idx_ != nullptr) {
        idx_->endHold(root_, kind_);
        idx_ = nullptr;
      }
    }

   private:
    RootNvmIndex* idx_{nullptr};
    uint64_t root_{0};
    Kind kind_{Kind::kPromotion};
  };

  // Waits until no demotion of the root is in flight, up to `timeout`.
  // @return true if one was in flight, so a key of the root that missed may
  //         be in an image now
  bool waitForDemotions(uint64_t root, std::chrono::milliseconds timeout) {
    if (!mayHaveImages(root)) {
      return false;
    }
    auto& s = shardOf(root);
    std::unique_lock<std::mutex> l(s.mutex);
    if (s.demotions.count(root) == 0) {
      return false;
    }
    s.claimDone.wait_for(l, timeout,
                         [&] { return s.demotions.count(root) == 0; });
    return true;
  }

  // `<prefix><root>/<seq>`. The root in the key lets calls about an image find
  // its shard; see rootOfImageKey().
  std::string makeKey(uint64_t root) {
    return std::string(kSlabImageKeyPrefix) + std::to_string(root) + "/" +
           std::to_string(seq_.fetch_add(1, std::memory_order_relaxed));
  }

  // The root an image key of makeKey() names, 0 if it is not one.
  static uint64_t rootOfImageKey(std::string_view imageKey) noexcept {
    if (!isSlabImageKey(imageKey)) {
      return 0;
    }
    uint64_t root = 0;
    for (size_t i = kSlabImageKeyPrefix.size(); i < imageKey.size(); ++i) {
      const char c = imageKey[i];
      if (c == '/') {
        return root;
      }
      if (c < '0' || c > '9') {
        return 0;
      }
      root = root * 10 + static_cast<uint64_t>(c - '0');
    }
    return 0;
  }

  void add(uint64_t root, Image image) {
    auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    s.images[root].push_back(std::move(image));
    bucketCount_[bucketOf(root)].fetch_add(1, std::memory_order_seq_cst);
    numImages_.fetch_add(1, std::memory_order_relaxed);
  }

  // Lock free hint: false means the root has no images and no demotion or
  // promotion in flight, true that it may.
  bool mayHaveImages(uint64_t root) const {
    return bucketCount_[bucketOf(root)].load(std::memory_order_seq_cst) != 0;
  }

  // A key of the root was written or removed, so a copy of it in an image of
  // the root is stale. Does nothing if the root has no images and is not held.
  void supersede(uint64_t root, std::string_view key) {
    if (!mayHaveImages(root)) {
      return;
    }
    const auto keyHash = SlabImageKeyFilter::hashKey(key);
    auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    if (s.images.count(root) != 0 || s.holds.count(root) != 0) {
      s.superseded[root].insert(keyHash);
      // after the key is in the set, see supersedeSeq()
      supersedeSeq_[bucketOf(root)].fetch_add(1, std::memory_order_seq_cst);
    }
  }

  // Whether the key of the root was superseded while the root had images or
  // was held.
  bool isSuperseded(uint64_t root, std::string_view key) const {
    if (!mayHaveImages(root)) {
      return false;
    }
    const auto keyHash = SlabImageKeyFilter::hashKey(key);
    const auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    auto it = s.superseded.find(root);
    return it != s.superseded.end() && it->second.count(keyHash) != 0;
  }

  // Changes whenever a key of the root, or of a root of the same bucket, is
  // superseded. Lock free, so a caller can tell cheaply whether its copy of
  // snapshotSuperseded() is still current.
  uint64_t supersedeSeq(uint64_t root) const {
    return supersedeSeq_[bucketOf(root)].load(std::memory_order_seq_cst);
  }

  // Copies the hashes of the stale keys of the root into `out`.
  // @return supersedeSeq() of the root as of the copy
  uint64_t snapshotSuperseded(uint64_t root, KeyHashSet& out) const {
    const auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    auto it = s.superseded.find(root);
    if (it != s.superseded.end()) {
      out = it->second;
    } else {
      out.clear();
    }
    return supersedeSeq_[bucketOf(root)].load(std::memory_order_seq_cst);
  }

  // Removes and returns up to `maxImages` images of the root. `superseded`
  // gets the hashes of the stale keys of the root known at this point. The
  // stale keys stay recorded while the root has images or is held.
  std::vector<Image> take(uint64_t root,
                          size_t maxImages = SIZE_MAX,
                          KeyHashSet* superseded = nullptr) {
    auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    auto it = s.images.find(root);
    if (it == s.images.end()) {
      return {};
    }
    if (superseded != nullptr) {
      auto sit = s.superseded.find(root);
      if (sit != s.superseded.end()) {
        *superseded = sit->second;
      }
    }
    auto& all = it->second;
    const size_t n = std::min(maxImages, all.size());
    std::vector<Image> images(std::make_move_iterator(all.end() - n),
                              std::make_move_iterator(all.end()));
    all.resize(all.size() - n);
    if (all.empty()) {
      s.images.erase(it);
    }
    bucketCount_[bucketOf(root)].fetch_sub(static_cast<uint32_t>(n),
                                           std::memory_order_seq_cst);
    numImages_.fetch_sub(n, std::memory_order_relaxed);
    forgetIfIdleLocked(s, root);
    return images;
  }

  // Copies of up to `maxImages` images of the root, the ones take() would
  // return first. They stay indexed.
  std::vector<Image> peek(uint64_t root, size_t maxImages = SIZE_MAX) const {
    const auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    auto it = s.images.find(root);
    if (it == s.images.end()) {
      return {};
    }
    const auto& all = it->second;
    const size_t n = std::min(maxImages, all.size());
    return std::vector<Image>(all.end() - n, all.end());
  }

  // Copies of the indexed images of the root whose key filter may contain
  // the key, see SlabImageKeyFilter::hashKey(). They stay indexed.
  // @param claimed  if set, gets the keys of the root's images that a
  //                 promotion has claimed and that may contain the key
  std::vector<Image> peekForKey(
      uint64_t root,
      uint64_t keyHash,
      std::vector<std::string>* claimed = nullptr) const {
    const auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    std::vector<Image> out;
    auto it = s.images.find(root);
    if (it != s.images.end()) {
      for (const auto& image : it->second) {
        if (image.keys.mayContain(keyHash)) {
          out.push_back(image);
        }
      }
    }
    if (claimed != nullptr) {
      for (const auto& [key, info] : s.claimed) {
        if (info.root == root && info.keys.mayContain(keyHash)) {
          claimed->push_back(key);
        }
      }
    }
    return out;
  }

  // pool of the first image of the root, if it has any.
  bool poolOf(uint64_t root, int8_t& pid) const {
    const auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    auto it = s.images.find(root);
    if (it == s.images.end() || it->second.empty()) {
      return false;
    }
    pid = it->second.front().pid;
    return true;
  }

  // Ownership of an image's records. Whoever removes an image from the index
  // owns its records and runs their destructors if they go away: evict() for
  // navy's eviction, claim() for a promotion that has read the image.
  //
  // Takes the image out of the index for a promotion that has read it.
  // @return false if it is no longer indexed: navy dropped it, and the
  //         destructors ran there, or another promotion claimed it.
  bool claim(const std::string& imageKey) {
    const auto root = rootOfImageKey(imageKey);
    auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    Image removed;
    if (!removeLocked(s, root, imageKey, &removed)) {
      return false;
    }
    s.claimed.emplace(imageKey, Claim{root, std::move(removed.keys), false});
    return true;
  }

  // The promotion that claimed the image keeps it in navy after all.
  // @return false if navy evicted it meanwhile; the caller owns the records
  //         then and runs their destructors.
  bool unclaim(uint64_t root, Image image) {
    auto& s = shardOf(root);
    bool readded = false;
    {
      std::lock_guard<std::mutex> l(s.mutex);
      auto it = s.claimed.find(image.key);
      const bool evicted = it == s.claimed.end() || it->second.evicted;
      if (it != s.claimed.end()) {
        s.claimed.erase(it);
      }
      if (!evicted) {
        s.images[root].push_back(std::move(image));
        bucketCount_[bucketOf(root)].fetch_add(1, std::memory_order_seq_cst);
        numImages_.fetch_add(1, std::memory_order_relaxed);
        readded = true;
      }
    }
    s.claimDone.notify_all();
    return readded;
  }

  // The promotion that claimed the image is done with it: its items are in
  // DRAM, or were dropped. Wakes the reads waiting in waitForClaim().
  void release(const std::string& imageKey) {
    auto& s = shardOf(rootOfImageKey(imageKey));
    {
      std::lock_guard<std::mutex> l(s.mutex);
      s.claimed.erase(imageKey);
    }
    s.claimDone.notify_all();
  }

  bool isClaimed(const std::string& imageKey) const {
    const auto& s = shardOf(rootOfImageKey(imageKey));
    std::lock_guard<std::mutex> l(s.mutex);
    return s.claimed.count(imageKey) != 0;
  }

  // Waits until a promotion that claimed the image is done with it.
  // @return true if the image was claimed and its promotion ended within
  //         `timeout`, so its items may be in DRAM now. false if it was not
  //         claimed, or still is.
  bool waitForClaim(const std::string& imageKey,
                    std::chrono::milliseconds timeout) {
    auto& s = shardOf(rootOfImageKey(imageKey));
    std::unique_lock<std::mutex> l(s.mutex);
    if (s.claimed.count(imageKey) == 0) {
      return false;
    }
    return s.claimDone.wait_for(
        l, timeout, [&] { return s.claimed.count(imageKey) == 0; });
  }

  // Removes an indexed image. Returns false if the image is not indexed.
  bool drop(const std::string& imageKey, Image* dropped = nullptr) {
    const auto root = rootOfImageKey(imageKey);
    auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    return removeLocked(s, root, imageKey, dropped);
  }

  // Navy evicted the image.
  // @param wasIndexed  set if the image was indexed
  // @return whether the caller owns the records and runs their destructors:
  //         true unless a promotion claimed the image, which is then told that
  //         navy evicted it.
  bool evict(const std::string& imageKey, bool* wasIndexed = nullptr) {
    const auto root = rootOfImageKey(imageKey);
    auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    const bool indexed = removeLocked(s, root, imageKey, nullptr);
    if (wasIndexed != nullptr) {
      *wasIndexed = indexed;
    }
    if (indexed) {
      return true;
    }
    auto cit = s.claimed.find(imageKey);
    if (cit == s.claimed.end()) {
      return true;
    }
    cit->second.evicted = true;
    return false;
  }

  bool contains(uint64_t root) const {
    const auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    return s.images.count(root) != 0;
  }

  std::vector<uint64_t> roots() const {
    std::vector<uint64_t> roots;
    for (const auto& s : shards_) {
      std::lock_guard<std::mutex> l(s.mutex);
      for (const auto& kv : s.images) {
        roots.push_back(kv.first);
      }
    }
    return roots;
  }

  size_t numImages() const {
    return numImages_.load(std::memory_order_relaxed);
  }

 private:
  static constexpr size_t kBuckets = 4096;
  static_assert(kBuckets % kShards == 0);

  // an image a promotion claimed
  struct Claim {
    uint64_t root{0};
    // for reads that wait on the promotion, see peekForKey()
    SlabImageKeyFilter keys;
    // navy evicted the image meanwhile
    bool evicted{false};
  };

  struct alignas(64) Shard {
    mutable std::mutex mutex;
    std::unordered_map<uint64_t, std::vector<Image>> images;
    std::unordered_map<uint64_t, KeyHashSet> superseded;
    // demotions and promotions in flight, per root
    std::unordered_map<uint64_t, uint32_t> holds;
    // the demotions among them, see waitForDemotions()
    std::unordered_map<uint64_t, uint32_t> demotions;
    std::unordered_map<std::string, Claim> claimed;
    // signalled when a claim or a demotion ends, see waitForClaim() and
    // waitForDemotions()
    std::condition_variable claimDone;
  };

  static size_t bucketOf(uint64_t root) {
    return static_cast<size_t>((root * 0x9E3779B97F4A7C15ULL) >> 52);
  }

  Shard& shardOf(uint64_t root) { return shards_[bucketOf(root) % kShards]; }
  const Shard& shardOf(uint64_t root) const {
    return shards_[bucketOf(root) % kShards];
  }

  // removes an indexed image of the root. Returns false if it is not indexed.
  bool removeLocked(Shard& s,
                    uint64_t root,
                    const std::string& imageKey,
                    Image* removed) {
    auto it = s.images.find(root);
    if (it == s.images.end()) {
      return false;
    }
    auto& images = it->second;
    auto img = std::find_if(images.begin(), images.end(),
                            [&](const Image& i) { return i.key == imageKey; });
    if (img == images.end()) {
      return false;
    }
    if (removed) {
      *removed = std::move(*img);
    }
    images.erase(img);
    if (images.empty()) {
      s.images.erase(it);
    }
    bucketCount_[bucketOf(root)].fetch_sub(1, std::memory_order_seq_cst);
    numImages_.fetch_sub(1, std::memory_order_relaxed);
    forgetIfIdleLocked(s, root);
    return true;
  }

  void beginHold(uint64_t root, Hold::Kind kind) {
    auto& s = shardOf(root);
    std::lock_guard<std::mutex> l(s.mutex);
    ++s.holds[root];
    if (kind == Hold::Kind::kDemotion) {
      ++s.demotions[root];
    }
    // counts like an image for mayHaveImages(), so supersede() takes the lock
    bucketCount_[bucketOf(root)].fetch_add(1, std::memory_order_seq_cst);
  }

  void endHold(uint64_t root, Hold::Kind kind) {
    auto& s = shardOf(root);
    bool demotionDone = false;
    {
      std::lock_guard<std::mutex> l(s.mutex);
      auto it = s.holds.find(root);
      if (it == s.holds.end()) {
        return;
      }
      if (--it->second == 0) {
        s.holds.erase(it);
      }
      if (kind == Hold::Kind::kDemotion) {
        auto dit = s.demotions.find(root);
        if (dit != s.demotions.end() && --dit->second == 0) {
          s.demotions.erase(dit);
          demotionDone = true;
        }
      }
      bucketCount_[bucketOf(root)].fetch_sub(1, std::memory_order_seq_cst);
      forgetIfIdleLocked(s, root);
    }
    if (demotionDone) {
      s.claimDone.notify_all();
    }
  }

  // the stale keys of a root are only needed while it has images or is held.
  static void forgetIfIdleLocked(Shard& s, uint64_t root) {
    if (s.images.count(root) == 0 && s.holds.count(root) == 0) {
      s.superseded.erase(root);
    }
  }

  std::array<Shard, kShards> shards_;
  std::atomic<size_t> numImages_{0};
  // images and holds per bucket of roots, for mayHaveImages()
  std::array<std::atomic<uint32_t>, kBuckets> bucketCount_{};
  // superseded keys per bucket of roots, for supersedeSeq()
  std::array<std::atomic<uint64_t>, kBuckets> supersedeSeq_{};
  std::atomic<uint64_t> seq_{0};
};

} // namespace cachelib
} // namespace facebook
