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

#include <gtest/gtest.h>

#include <thread>
#include <unordered_set>
#include <vector>

#include "cachelib/allocator/RootHotness.h"
#include "cachelib/allocator/RootSlabImage.h"

namespace facebook::cachelib::tests {

namespace {
RootNvmIndex::KeyHashSet hashesOf(std::initializer_list<const char*> keys) {
  RootNvmIndex::KeyHashSet out;
  for (const auto* k : keys) {
    out.insert(SlabImageKeyFilter::hashKey(k));
  }
  return out;
}
} // namespace

TEST(RootHotness, ScoreDecaysAndOrdersRoots) {
  RootHotness h(/* halfLifeSecs */ 10);
  h.recordAccess(1, 100);
  h.recordAccess(1, 100);
  h.recordAccess(2, 100);

  EXPECT_DOUBLE_EQ(2.0, h.score(1, 100));
  EXPECT_NEAR(1.0, h.score(1, 110), 1e-9);
  EXPECT_EQ(0.0, h.score(3, 100));
  EXPECT_TRUE(h.colder(2, 1, 100));
  EXPECT_FALSE(h.colder(1, 2, 100));
}

TEST(RootHotness, PicksColdestAndHottestExcludingOne) {
  RootHotness h(600);
  h.recordAccess(1, 0, 5);
  h.recordAccess(2, 0, 1);
  h.recordAccess(3, 0, 3);

  uint64_t out = 0;
  ASSERT_TRUE(h.coldest({1, 2, 3}, 0, 0, out));
  EXPECT_EQ(2u, out);
  ASSERT_TRUE(h.coldest({1, 2, 3}, 2, 0, out));
  EXPECT_EQ(3u, out);
  ASSERT_TRUE(h.hottest({1, 2, 3}, 0, 0, out));
  EXPECT_EQ(1u, out);
  EXPECT_FALSE(h.coldest({2}, 2, 0, out));
  EXPECT_FALSE(h.coldest({}, 0, 0, out));
}

TEST(RootHotness, ForgetClearsTheRoot) {
  RootHotness h(1);
  h.recordAccess(1, 0);
  h.recordAccess(2, 100);
  EXPECT_EQ(2u, h.size());
  h.forget(2);
  EXPECT_EQ(1u, h.size());
  EXPECT_EQ(0.0, h.score(2, 100));
  EXPECT_EQ(0u, h.lastAccess(2));
}

TEST(RootHotness, DecayKeepsAnAccessedRootAboveANewOne) {
  RootHotness h(1);
  h.recordAccess(1, 0);
  // long after the last access: nearly zero, but still positive
  EXPECT_GT(h.score(1, 10000), 0.0);
  EXPECT_LT(h.score(1, 10000), 0.1);
  EXPECT_TRUE(h.colder(2, 1, 10000));
  EXPECT_EQ(0u, h.lastAccess(2));
}

TEST(RootHotness, ConcurrentRecordsAreAllCounted) {
  RootHotness h(600);
  constexpr int kThreads = 8;
  constexpr int kPerThread = 20000;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; t++) {
    threads.emplace_back([&h]() {
      for (int i = 0; i < kPerThread; i++) {
        h.recordAccess(7, 1000);
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  EXPECT_DOUBLE_EQ(static_cast<double>(kThreads * kPerThread),
                   h.score(7, 1000));
}

TEST(RootHotness, ScoreSaturatesInsteadOfWrapping) {
  RootHotness h(600);
  h.recordAccess(9, 5, 1e9);
  h.recordAccess(9, 5, 1e9);
  h.recordAccess(9, 5, 1e9);
  h.recordAccess(9, 5, 1e9);
  h.recordAccess(9, 5, 1e9);
  const double hot = h.score(9, 5);
  EXPECT_GT(hot, 1e8);
  h.recordAccess(9, 5);
  EXPECT_GE(h.score(9, 5), hot);
}

TEST(SlabImage, RoundTrip) {
  SlabImageWriter w;
  w.add("k1", "value-one");
  w.add("key-two", "");
  w.add("k3", std::string(1000, 'x'));
  EXPECT_EQ(3u, w.numRecords());

  SlabImageReader r(w.data());
  std::string_view k, v;
  ASSERT_TRUE(r.next(k, v));
  EXPECT_EQ("k1", k);
  EXPECT_EQ("value-one", v);
  ASSERT_TRUE(r.next(k, v));
  EXPECT_EQ("key-two", k);
  EXPECT_TRUE(v.empty());
  ASSERT_TRUE(r.next(k, v));
  EXPECT_EQ("k3", k);
  EXPECT_EQ(1000u, v.size());
  EXPECT_FALSE(r.next(k, v));
}

TEST(SlabImage, TruncatedDataIsRejected) {
  SlabImageWriter w;
  w.add("key", "payload");
  std::string data(w.data());
  data.resize(data.size() - 1);
  SlabImageReader r(data);
  std::string_view k, v;
  EXPECT_FALSE(r.next(k, v));
}

TEST(RootNvmIndex, AddTakeAndDrop) {
  RootNvmIndex idx;
  auto k1 = idx.makeKey(7);
  auto k2 = idx.makeKey(7);
  EXPECT_NE(k1, k2);
  EXPECT_TRUE(isSlabImageKey(k1));
  EXPECT_FALSE(isSlabImageKey("plain-key"));

  idx.add(7, {k1, 10, 100});
  idx.add(7, {k2, 20, 200});
  idx.add(9, {idx.makeKey(9), 1, 1});
  EXPECT_TRUE(idx.contains(7));
  EXPECT_EQ(3u, idx.numImages());

  RootNvmIndex::Image dropped;
  EXPECT_TRUE(idx.drop(k1, &dropped));
  EXPECT_EQ(10u, dropped.numItems);
  EXPECT_FALSE(idx.drop(k1));

  auto taken = idx.take(7);
  ASSERT_EQ(1u, taken.size());
  EXPECT_EQ(k2, taken[0].key);
  EXPECT_FALSE(idx.contains(7));
  EXPECT_TRUE(idx.take(7).empty());
  EXPECT_EQ(1u, idx.numImages());
  EXPECT_EQ(std::vector<uint64_t>{9}, idx.roots());
}

TEST(RootNvmIndex, BoundedTakeKeepsTheRest) {
  RootNvmIndex idx;
  for (int i = 0; i < 3; i++) {
    idx.add(4, {idx.makeKey(4), 1, 1, 5});
  }
  int8_t pid = 0;
  ASSERT_TRUE(idx.poolOf(4, pid));
  EXPECT_EQ(5, pid);
  EXPECT_FALSE(idx.poolOf(8, pid));

  EXPECT_EQ(2u, idx.take(4, 2).size());
  EXPECT_TRUE(idx.contains(4));
  EXPECT_EQ(1u, idx.numImages());
  EXPECT_EQ(1u, idx.take(4, 2).size());
  EXPECT_FALSE(idx.contains(4));
  EXPECT_EQ(0u, idx.numImages());
}

TEST(RootNvmIndex, SupersededKeysFollowTheImages) {
  RootNvmIndex idx;
  // no images: nothing to supersede
  idx.supersede(4, "k");
  idx.add(4, {idx.makeKey(4), 1, 1, 0});
  idx.add(4, {idx.makeKey(4), 1, 1, 0});
  idx.supersede(4, "k1");
  idx.supersede(5, "other");

  RootNvmIndex::KeyHashSet stale;
  EXPECT_EQ(1u, idx.take(4, 1, &stale).size());
  EXPECT_EQ(hashesOf({"k1"}), stale);

  // the rest of the root's images still see it, and it goes with the last one.
  idx.supersede(4, "k2");
  stale.clear();
  EXPECT_EQ(1u, idx.take(4, 1, &stale).size());
  EXPECT_EQ(hashesOf({"k1", "k2"}), stale);

  stale.clear();
  idx.add(4, {idx.makeKey(4), 1, 1, 0});
  EXPECT_EQ(1u, idx.take(4, 1, &stale).size());
  EXPECT_TRUE(stale.empty());
}

TEST(RootNvmIndex, DroppedLastImageForgetsSupersededKeys) {
  RootNvmIndex idx;
  const auto key = idx.makeKey(6);
  idx.add(6, {key, 1, 1, 0});
  idx.supersede(6, "k");
  EXPECT_TRUE(idx.drop(key));

  idx.add(6, {idx.makeKey(6), 1, 1, 0});
  RootNvmIndex::KeyHashSet stale;
  idx.take(6, 1, &stale);
  EXPECT_TRUE(stale.empty());
}

TEST(RootNvmIndex, HoldRecordsSupersededKeysWithoutImages) {
  RootNvmIndex idx;
  {
    // a demotion holds the root before its image is indexed
    RootNvmIndex::Hold hold(idx, 3);
    EXPECT_TRUE(idx.mayHaveImages(3));
    idx.supersede(3, "early");
    EXPECT_TRUE(idx.isSuperseded(3, "early"));
    idx.add(3, {idx.makeKey(3), 1, 1, 0});
  }
  // the image keeps the key recorded after the hold ends
  EXPECT_TRUE(idx.isSuperseded(3, "early"));
  RootNvmIndex::KeyHashSet stale;
  EXPECT_EQ(1u, idx.take(3, 1, &stale).size());
  EXPECT_EQ(hashesOf({"early"}), stale);
  EXPECT_FALSE(idx.mayHaveImages(3));
  EXPECT_FALSE(idx.isSuperseded(3, "early"));
}

TEST(RootNvmIndex, HoldOutlivesTheLastImage) {
  RootNvmIndex idx;
  idx.add(5, {idx.makeKey(5), 1, 1, 0});
  RootNvmIndex::Hold hold(idx, 5);
  EXPECT_EQ(1u, idx.take(5).size());
  // a promotion still inserting its items sees removes of the root's keys
  idx.supersede(5, "k");
  EXPECT_TRUE(idx.isSuperseded(5, "k"));
  hold.reset();
  EXPECT_FALSE(idx.mayHaveImages(5));
  EXPECT_FALSE(idx.isSuperseded(5, "k"));
  // nothing is recorded for a root that is neither held nor has images
  idx.supersede(5, "k");
  EXPECT_FALSE(idx.isSuperseded(5, "k"));
}

TEST(RootNvmIndex, HoldsNest) {
  RootNvmIndex idx;
  RootNvmIndex::Hold a(idx, 8);
  {
    RootNvmIndex::Hold b(idx, 8);
    RootNvmIndex::Hold moved(std::move(b));
    idx.supersede(8, "k");
  }
  EXPECT_TRUE(idx.mayHaveImages(8));
  EXPECT_TRUE(idx.isSuperseded(8, "k"));
  a.reset();
  EXPECT_FALSE(idx.mayHaveImages(8));
}

TEST(RootNvmIndex, SupersedeSeqTellsWhenASnapshotIsOld) {
  RootNvmIndex idx;
  RootNvmIndex::Hold hold(idx, 2);
  RootNvmIndex::KeyHashSet stale;
  const auto seq = idx.snapshotSuperseded(2, stale);
  EXPECT_TRUE(stale.empty());
  EXPECT_EQ(seq, idx.supersedeSeq(2));
  idx.supersede(2, "k");
  EXPECT_NE(seq, idx.supersedeSeq(2));
  EXPECT_EQ(idx.supersedeSeq(2), idx.snapshotSuperseded(2, stale));
  EXPECT_EQ(hashesOf({"k"}), stale);
}

TEST(RootNvmIndex, ClaimDecidesWhoOwnsTheRecords) {
  RootNvmIndex idx;
  const auto k1 = idx.makeKey(1);
  const auto k2 = idx.makeKey(1);
  idx.add(1, {k1, 4, 1, 0});
  idx.add(1, {k2, 4, 1, 0});
  ASSERT_EQ(2u, idx.peek(1).size());
  EXPECT_EQ(k2, idx.peek(1, 1).front().key);

  // navy evicts an indexed image: its records are destroyed there
  bool wasIndexed = false;
  EXPECT_TRUE(idx.evict(k1, &wasIndexed));
  EXPECT_TRUE(wasIndexed);
  EXPECT_FALSE(idx.claim(k1));

  // a claimed image is left to the promotion
  ASSERT_TRUE(idx.claim(k2));
  EXPECT_FALSE(idx.contains(1));
  EXPECT_FALSE(idx.claim(k2));
  EXPECT_FALSE(idx.evict(k2, &wasIndexed));
  EXPECT_FALSE(wasIndexed);
  // and the promotion learns of the eviction when it gives the image back
  EXPECT_FALSE(idx.unclaim(1, {k2, 4, 1, 0}));
  EXPECT_FALSE(idx.contains(1));

  // an image unknown to the index, from before a restart, is destroyed by navy
  EXPECT_TRUE(idx.evict("left-over", &wasIndexed));
  EXPECT_FALSE(wasIndexed);
}

TEST(RootNvmIndex, UnclaimPutsTheImageBack) {
  RootNvmIndex idx;
  const auto key = idx.makeKey(6);
  idx.add(6, {key, 2, 1, 0});
  ASSERT_TRUE(idx.claim(key));
  EXPECT_EQ(0u, idx.numImages());
  EXPECT_TRUE(idx.unclaim(6, {key, 2, 1, 0}));
  EXPECT_EQ(1u, idx.numImages());
  EXPECT_TRUE(idx.mayHaveImages(6));

  // a claim that completes leaves nothing behind
  ASSERT_TRUE(idx.claim(key));
  idx.release(key);
  EXPECT_TRUE(idx.evict(key));
  EXPECT_FALSE(idx.mayHaveImages(6));
}

TEST(SlabImageKeyFilter, HasNoFalseNegativesAndFewFalsePositives) {
  std::vector<uint64_t> hashes;
  for (int i = 0; i < 2000; i++) {
    hashes.push_back(SlabImageKeyFilter::hashKey("in" + std::to_string(i)));
  }
  const SlabImageKeyFilter filter(hashes);
  EXPECT_FALSE(filter.empty());
  EXPECT_LE(filter.sizeBytes(), 2000u * SlabImageKeyFilter::kBitsPerKey / 8 + 8);
  for (const auto h : hashes) {
    EXPECT_TRUE(filter.mayContain(h));
  }
  int falsePositives = 0;
  for (int i = 0; i < 20000; i++) {
    falsePositives +=
        filter.mayContain(SlabImageKeyFilter::hashKey("out" + std::to_string(i)));
  }
  // about 1% expected
  EXPECT_LT(falsePositives, 20000 * 3 / 100);

  // an empty filter may hold anything, as for images indexed without keys
  EXPECT_TRUE(SlabImageKeyFilter{}.mayContain(SlabImageKeyFilter::hashKey("x")));
}

TEST(RootNvmIndex, PeekForKeyOnlyReturnsImagesThatMayHoldTheKey) {
  RootNvmIndex idx;
  auto filterOf = [](std::initializer_list<const char*> keys) {
    std::vector<uint64_t> hashes;
    for (const auto* k : keys) {
      hashes.push_back(SlabImageKeyFilter::hashKey(k));
    }
    return SlabImageKeyFilter{hashes};
  };
  const auto k1 = idx.makeKey(4);
  const auto k2 = idx.makeKey(4);
  idx.add(4, {k1, 2, 1, 0, filterOf({"a1", "a2"})});
  idx.add(4, {k2, 2, 1, 0, filterOf({"a3", "a4"})});

  auto images = idx.peekForKey(4, SlabImageKeyFilter::hashKey("a3"));
  ASSERT_EQ(1u, images.size());
  EXPECT_EQ(k2, images[0].key);
  EXPECT_TRUE(idx.peekForKey(4, SlabImageKeyFilter::hashKey("zz")).empty());
  EXPECT_TRUE(idx.peekForKey(5, SlabImageKeyFilter::hashKey("a3")).empty());

  // a claimed image is reported for its keys, so a read can wait for it
  ASSERT_TRUE(idx.claim(k2));
  std::vector<std::string> claimed;
  EXPECT_TRUE(
      idx.peekForKey(4, SlabImageKeyFilter::hashKey("a3"), &claimed).empty());
  EXPECT_EQ(std::vector<std::string>{k2}, claimed);
  claimed.clear();
  idx.peekForKey(4, SlabImageKeyFilter::hashKey("a1"), &claimed);
  EXPECT_TRUE(claimed.empty());
}

TEST(RootNvmIndex, WaitForClaimEndsWithThePromotion) {
  RootNvmIndex idx;
  const auto key = idx.makeKey(9);
  idx.add(9, {key, 1, 1, 0});
  // nothing to wait for
  EXPECT_FALSE(idx.waitForClaim(key, std::chrono::milliseconds(1)));

  ASSERT_TRUE(idx.claim(key));
  EXPECT_FALSE(idx.waitForClaim(key, std::chrono::milliseconds(1)));

  std::thread promoter([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    idx.release(key);
  });
  EXPECT_TRUE(idx.waitForClaim(key, std::chrono::seconds(10)));
  promoter.join();

  // a promotion that gives the image back also ends the wait
  EXPECT_FALSE(idx.contains(9));
  idx.add(9, {key, 1, 1, 0});
  ASSERT_TRUE(idx.claim(key));
  std::thread aborter([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    idx.unclaim(9, {key, 1, 1, 0});
  });
  EXPECT_TRUE(idx.waitForClaim(key, std::chrono::seconds(10)));
  aborter.join();
  EXPECT_TRUE(idx.contains(9));
}

TEST(SlabImage, WriterKeepsHeadroomInFrontOfTheRecords) {
  SlabImageWriter writer(/* headroom */ 16, /* reserve */ 1024);
  EXPECT_EQ(16u, writer.headroom());
  EXPECT_TRUE(writer.data().empty());
  writer.add("k", "payload");
  EXPECT_EQ(16u + writer.data().size(), writer.bufferSize());
  EXPECT_EQ(writer.buffer() + 16, writer.data().data());

  SlabImageReader reader(writer.data());
  std::string_view key;
  std::string_view payload;
  ASSERT_TRUE(reader.next(key, payload));
  EXPECT_EQ("k", key);
  EXPECT_EQ("payload", payload);
  EXPECT_FALSE(reader.next(key, payload));
}

TEST(RootNvmIndex, ImageKeysNameTheirRoot) {
  RootNvmIndex idx;
  for (const uint64_t root : {1ULL, 42ULL, ~0ULL}) {
    EXPECT_EQ(root, RootNvmIndex::rootOfImageKey(idx.makeKey(root)));
  }
  EXPECT_EQ(0u, RootNvmIndex::rootOfImageKey("left-over"));
  EXPECT_EQ(0u, RootNvmIndex::rootOfImageKey(
                    std::string(kSlabImageKeyPrefix) + "12x/3"));
}

TEST(RootNvmIndex, RootsInManyShardsKeepTheirOwnImages) {
  RootNvmIndex idx;
  std::vector<std::string> keys;
  for (uint64_t root = 1; root <= 500; root++) {
    keys.push_back(idx.makeKey(root));
    idx.add(root, {keys.back(), 1, 1, 0});
    idx.supersede(root, "k" + std::to_string(root));
  }
  EXPECT_EQ(500u, idx.numImages());
  EXPECT_EQ(500u, idx.roots().size());
  for (uint64_t root = 1; root <= 500; root++) {
    EXPECT_TRUE(idx.isSuperseded(root, "k" + std::to_string(root)));
    EXPECT_FALSE(idx.isSuperseded(root, "k" + std::to_string(root + 1)));
  }
  for (const auto& key : keys) {
    EXPECT_TRUE(idx.claim(key));
    idx.release(key);
  }
  EXPECT_EQ(0u, idx.numImages());
  EXPECT_TRUE(idx.roots().empty());
}

TEST(RootNvmIndex, ConcurrentRootsDoNotLoseUpdates) {
  RootNvmIndex idx;
  constexpr int kThreads = 8;
  constexpr int kPerThread = 200;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; t++) {
    threads.emplace_back([&idx, t] {
      for (int i = 0; i < kPerThread; i++) {
        const uint64_t root = static_cast<uint64_t>(t * kPerThread + i + 1);
        RootNvmIndex::Hold hold(idx, root);
        idx.supersede(root, "k");
        const auto key = idx.makeKey(root);
        idx.add(root, {key, 1, 1, 0});
        if (i % 2 == 0) {
          EXPECT_TRUE(idx.claim(key));
          idx.release(key);
        }
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  EXPECT_EQ(static_cast<size_t>(kThreads * kPerThread / 2), idx.numImages());
}

TEST(RootNvmIndex, ReadsWaitForDemotionsOnly) {
  RootNvmIndex idx;
  // nothing in flight
  EXPECT_FALSE(idx.waitForDemotions(4, std::chrono::milliseconds(1)));
  {
    // a promotion does not hold reads up
    RootNvmIndex::Hold promotion(idx, 4);
    EXPECT_FALSE(idx.waitForDemotions(4, std::chrono::milliseconds(1)));
  }

  auto demotion = std::make_unique<RootNvmIndex::Hold>(
      idx, 4, RootNvmIndex::Hold::Kind::kDemotion);
  // another root is not held up
  EXPECT_FALSE(idx.waitForDemotions(5, std::chrono::milliseconds(1)));
  // a timed out wait still says a demotion was in flight
  EXPECT_TRUE(idx.waitForDemotions(4, std::chrono::milliseconds(1)));

  std::thread demoter([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    idx.add(4, {idx.makeKey(4), 1, 1, 0});
    demotion.reset();
  });
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(idx.waitForDemotions(4, std::chrono::seconds(10)));
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
  demoter.join();
  // the image is there once the wait ends
  EXPECT_TRUE(idx.contains(4));
  EXPECT_FALSE(idx.waitForDemotions(4, std::chrono::milliseconds(1)));
}

TEST(RootNvmIndex, MayHaveImagesTracksAddTakeAndDrop) {
  RootNvmIndex idx;
  EXPECT_FALSE(idx.mayHaveImages(11));

  const auto k1 = idx.makeKey(11);
  idx.add(11, {k1, 1, 1, 0});
  idx.add(11, {idx.makeKey(11), 1, 1, 0});
  EXPECT_TRUE(idx.mayHaveImages(11));

  EXPECT_TRUE(idx.drop(k1));
  EXPECT_TRUE(idx.mayHaveImages(11));
  EXPECT_EQ(1u, idx.take(11).size());
  EXPECT_FALSE(idx.mayHaveImages(11));
}

} // namespace facebook::cachelib::tests
