# Root-prefix slab placement

Keys that share a root prefix hash are written to slabs that hold only that root. A root may own any number of slabs, but a slab never holds items of two roots.

Status: implemented but not compiled or run. No folly or fbthrift is installed on the dev machine, so the changes were reviewed by hand only.

## Decisions

| Question | Choice |
|---|---|
| Where the root hash comes from | Passed explicitly to `allocateWithRoot()` |
| Eviction when the pool is full | Strict: only items of the same root are recycled; the allocation fails if the root has none |
| Chained items | Placed in the parent's root; they are not hashed independently |

Hash `0` (`kNoRootHash`) means "no root". Such allocations behave as before and only use slabs that no root owns.

## API

```cpp
WriteHandle CacheAllocator::allocateWithRoot(PoolId id, uint64_t rootHash, Key key,
                                             uint32_t size, uint32_t ttlSecs = 0,
                                             uint32_t creationTime = 0);
```

Lower layers gained an optional trailing `rootHash` argument (default `kNoRootHash`), so existing callers compile unchanged:

- `MemoryAllocator::allocate(pid, size, rootHash)`
- `MemoryPool::allocate(size, rootHash)`
- `AllocationClass::allocate(rootHash)` and `addSlabAndAllocate(slab, rootHash)`
- `MemoryAllocator::getRootHash(memory)` returns the owner of the slab that holds `memory`.

## How it works

### Slab ownership (`Slab.h`)

`SlabHeader` has a new `uint64_t rootHash` field with `getRootHash()` and `setRootHash()`. It is reset by `initialize()`, `resetAllocInfo()` and `clearClassAndUnmark()`, so a released slab is unowned again. The header grows from 7 to 15 bytes.

### Per-root allocation state (`AllocationClass`)

The class keeps its existing state for the no-root case. For roots it adds:

```cpp
struct RootState {
  Slab* currSlab;       // slab this root is carving from
  uint32_t currOffset;
  FreeList freed;       // freed allocations of slabs owned by this root
  uint32_t numSlabs;        // owned slabs, including those being released
  std::vector<Slab*> slabs; // owned slabs that are not being released
  bool hasSpace;
};
std::unordered_map<uint64_t, RootState> roots_;
size_t rootsWithSpace_;
```

- **Allocate.** A root takes from its own freed list, then from its current slab, and otherwise takes a free slab of the class, assigns it to itself and makes it current. A root with no slab can only start from a free slab.
- **Free.** `free()` reads the slab header's root and puts the allocation on that root's list, so only the owner can reuse it.
- **`canAllocate_`.** This fast-path flag is now recomputed from free slabs, the no-root state and `rootsWithSpace_`. Without that, one root running out of room would make the class report it was full to every other root.
- **Slab release.**
  - A slab being released leaves its root's `slabs` list at once and is put back if the release aborts, so `getRootSlabs()` never offers it for demotion.
  - `startSlabRelease` resets the owning root's current slab, not just the class-wide one.
  - Pruning, and restoring freed allocations after an abort, operate on the owner root's free list.
  - When a root's last slab is released its `RootState` is erased.
- **Stats.** `getStats()` sums freed allocations and uncarved space over all roots.

### Pool (`MemoryPool`)

`allocate(size, rootHash)` passes the root to the allocation class, including when a new slab is added to the class.

### Eviction (`CacheAllocator.h`)

- `allocateInternal`, `findEviction` and `getNextCandidate` take the root.
- An atomic flag `rootedAllocsUsed_` is set by the first `allocateWithRoot()` with a non-zero root. Until then, eviction behaves as before and pays no extra cost.
- After it is set, `getNextCandidate` skips any candidate whose slab root differs from the requesting root.
- If `evictionSearchTries == 0` and the root has nothing to evict, the search gives up after 3 empty passes instead of looping forever.
- The search for a root has its own limit, `rootEvictionSearchTries` (default 1024, `setRootEvictionSearchLimit()`); the larger of it and `evictionSearchTries` is used. The search skips other roots' items while holding the MM container lock, so a limit of 50 would fail most evictions once a class has more than about 50 roots.
- With `mmContainerShards > 1` the items of a root all go to one shard, chosen by the root in the slab header (`getMMShardOfRoot`). An eviction for a root searches only that shard, so the search skips about `roots / shards` roots' items instead of all of them, and does not update the shard's tail-age hint. Items without a root keep the offset-based shard. This changes the shard of rooted items, so `kCacheRamFormatVersion` is 7.
- Chained items use the parent's root. Items moved during slab rebalancing keep the old item's root.

### Persistence

- `objects.thrift` has a new `AllocationClassRootObject` (root hash, current slab index and offset, freed list) and `AllocationClassObject.roots` (field 13).
- Restore rebuilds each root's `numSlabs` and `slabs` from the slab headers of the allocated slabs and re-poisons uncarved space for ASAN.
- `kCachelibVersion` is 21 and `kCacheRamFormatVersion` is 7. The slab header layout changed, and rooted items now pick their MM container shard by root. Existing shared-memory caches will be dropped on upgrade.

## Root slab tier: demote and promote whole slabs through Navy

Status: implemented but not compiled. The std-only parts (`RootHotness`, `RootSlabImage.h`) are unit-tested and pass locally. Everything that needs folly, thrift or Navy (`CacheAllocator`, `NvmCache`, `NvmCacheTests.cpp`) was reviewed by hand only.

Enable with `config.enableRootSlabTier(RootSlabTierConfig{...})`. It needs a Navy cache; without one the tier stays inactive.

### Hotness

`RootHotness` keeps, per root, an access score that halves every `hotnessHalfLifeSecs` (default 600), plus the time of the last access. The score is the primary order; the last access time breaks ties. It is bumped by:

- `allocateWithRoot()` (one per allocation)
- `findWithRoot()` and `findToWriteWithRoot()` (one per call, hit or miss)

Plain `find()` does not know the root and is not counted.

Recording is lock free. A root maps to a slot of a fixed table of 4096 slots, and each slot has four cache-line-sized stripes that threads pick by thread, so the access of a hot root is one compare-and-swap on a stripe and threads do not serialize. Roots that map to the same slot share a score, which is fine for ordering by hotness. A score is a saturating fixed-point number with 4 fractional bits, and decay rounds up, so a root that was ever accessed keeps a small positive score.

### Demotion (DRAM to Navy)

Triggers:

- **On allocation failure.** A rooted allocation (or chained item) that finds no memory calls `demoteColdestRootSlab(pid, cid, root)` before it falls back to evicting its own items. It only demotes a root strictly colder than the requester, so a hot root never loses a slab to a colder one. This also relieves the starvation case listed above. A try is gated per (pool, class): one thread at a time, and after a try that demotes nothing the others skip it for `inlineDemoteIntervalMs` (default 20) and go straight to eviction. The try reads one slab per root (`getRootSlabs()` walks the roots, not the slabs), so a full cache does not scan its slabs on every failed set.
- **Background.** `RootSlabMover` runs every `workerInterval` (0 disables it). It demotes the coldest roots while a pool has fewer than `minFreeSlabsPerPool` free slabs, up to `maxSlabsPerIteration` slabs per pool.

How a slab is demoted:

1. The coldest eligible root is picked among the roots that own slabs of the class (`AllocationClass::getRootSlabs()`, one slab per root that is not being released).
2. The existing slab release runs (`SlabReleaseMode::kRebalance`, no receiver), so the slab goes back to the pool's free slabs and any root or class can take it. Item locking, moving and waiter handling are unchanged.
3. For this release the move callback is skipped and every item is evicted. Each regular item, with its chained items, is serialized into one slab image instead of being put to Navy one by one. Expired items follow the normal path.
4. The image is written to Navy as one object under the key `\x01\x02slab-image:<root>/<seq>`, wrapped in an `NvmItem` because Navy inspects every value as one. `RootNvmIndex` records root, image key, item count and pool.

### Promotion (Navy to DRAM)

Triggers:

- **On read miss.** `findWithRoot()` that misses DRAM while the root has images promotes all of them, then looks again. A lock-free per-root hint says whether a root may have images; when it says no, the handle is returned as it is, so a lookup that is still waiting for Navy stays asynchronous. Only a root with images waits for the lookup before it decides to promote.
- **Background.** The worker promotes one image at a time of the hottest root in Navy, when its pool has a free slab or holds a colder root that can give way.

`promoteRoot()` reads each image, removes it from Navy, and recreates every item in a slab of the root. If a key already exists in DRAM, the DRAM copy is newer and wins. A key that was written or removed through `allocateWithRoot()` or `removeWithRoot()` since its slab went to Navy is skipped, and its destructor runs. If memory is short, the allocation path demotes a colder root first.

### Item destructors

Items go into an image marked as having a copy in Navy, so their destructor is skipped in DRAM. It runs later, either when Navy evicts the image (`NvmCache::evictCB` runs the destructor for every record) or when the image cannot be written or an item cannot be promoted. Items recreated from an image are normal DRAM items and get their destructor on their own eviction.

### Stats and config

`getRootSlabTierStats()` returns slabs and items demoted and promoted, image write failures, images Navy dropped, items lost on promotion, stale copies skipped and images in Navy. `getRootHotness(root)` returns a root's current score.

`RootSlabTierConfig`:

| Field | Default | Meaning |
|---|---|---|
| `hotnessHalfLifeSecs` | 600 | decay of a root's score |
| `workerInterval` | 0 | background worker period; 0 disables it |
| `inlineDemoteIntervalMs` | 20 | minimum time between inline demotion tries per (pool, class) |
| `minFreeSlabsPerPool` | 1 | free slabs the worker keeps per pool |
| `maxSlabsPerIteration` | 2 | slabs the worker demotes or promotes per pass |

### Limits of the tier

- **Region size.** An image is up to one slab (4 MB) plus per-record overhead. Navy rejects it if it does not fit a block cache region, so set the region size above that (the default 16 MB does). A rejected image drops its items and counts as an image write failure.
- **Writes and removes need the root.** A key written or removed while its slab is in Navy must go through `allocateWithRoot()` or `removeWithRoot()`. They record the key as stale, and promotion skips the stale copy and runs its destructor. A plain `remove()` of such a key leaves the copy in the image, and it comes back on promotion. The stale-key set is kept in DRAM while the root has images.
- **Not persisted.** The index lives in DRAM. After a restart the images stay in Navy until Navy evicts them, and nothing promotes them.
- **Reads need the root.** Only `findWithRoot()` promotes. A plain `find()` of a demoted key misses.
- **Transient miss.** Between a slab release and the image becoming visible, and while another thread promotes a root, a read can miss.
- **Eviction cost.** Strict same-root eviction still walks the queue past other roots' items while it holds the MM container lock. Sharding by root and `rootEvictionSearchTries` bound it but do not remove it.
- **Hotness is approximate.** Roots that share a slot of the hotness table share a score.
- **Inline demotion is rate limited.** Allocations that fail while the gate of their class is closed evict their own items even if a colder root exists.

## Files changed (placement)

- `cachelib/allocator/memory/Slab.h`
- `cachelib/allocator/memory/AllocationClass.{h,cpp}`
- `cachelib/allocator/memory/MemoryPool.{h,cpp}`
- `cachelib/allocator/memory/MemoryAllocator.{h,cpp}`
- `cachelib/allocator/memory/serialize/objects.thrift`
- `cachelib/allocator/CacheAllocator.h`
- `cachelib/allocator/CacheVersion.h`
- `cachelib/allocator/memory/tests/AllocationClassTest.cpp`

## Tests added (`AllocationClassTest`)

- `RootSlabsListsOneSlabPerRootThatIsNotBeingReleased`: `getRootSlabs()` lists one slab per root, drops a slab while it is released and lists it again when the release aborts.
- `RootsDoNotShareSlabs`: two interleaved roots get disjoint slabs; freed memory is reused only by its root; no-root allocations avoid root slabs.
- `RootsRunOutOfSlabs`: once the only slab belongs to a root, other roots and no-root allocations fail.
- `RootSlabSerializationAndRelease`: root state survives save and restore, and releasing a root's slab drops its ownership.

## Limitations

- **Starvation.** When a pool is full and every slab belongs to other roots, a new root cannot allocate. Slabs only move between allocation classes through rebalancing, never between roots, and an emptied slab is not returned to the class's free slabs.
- **Eviction cost.** Skipping other roots' items walks the eviction queue, so it gets slower as more roots share a class.
- **Unrooted paths.** Allocations that go through the plain `allocate()`, such as NVM fills, get no root.
- **Format break.** The bumped format version drops existing shared-memory caches on upgrade.

## Related

`cama/src/amt-kv/docs/ROOT_COLOCATION_PLAN_2026-10-07.md` describes the equivalent design for amt-kv, which solves the same problem outside CacheLib.

## Files changed (root slab tier)

- `cachelib/allocator/RootHotness.h` (new)
- `cachelib/allocator/RootSlabImage.h` (new): image codec, `RootNvmIndex`, `RootSlabTierConfig`, `RootSlabTierStats`
- `cachelib/allocator/RootSlabMover.h` (new)
- `cachelib/allocator/CacheAllocator.h`, `CacheAllocatorConfig.h`
- `cachelib/allocator/nvmcache/NvmCache.h`, `CacheApiWrapper.h`
- `cachelib/allocator/memory/AllocationClass.{h,cpp}`: `getRootSlabs()`, per-root `slabs`
- `cachelib/allocator/memory/MemoryAllocator.h`: `getRootHashOrNone()`
- `cachelib/allocator/CacheAllocatorConfig.h`: `rootEvictionSearchTries`
- `cachelib/allocator/tests/RootSlabTierTest.cpp` (new), `nvmcache/tests/NvmCacheTests.cpp`, `nvmcache/tests/NvmTestBase.h`

## cachebench

Options in `cache_config` (`util/CacheConfig.h`):

| Option | Default | Meaning |
|---|---|---|
| `rootPrefixLen` | 0 | leading key bytes that identify the root; 0 turns root placement off |
| `rootCount` | 0 | fold the prefix hash into this many roots; each root owns at least one slab per class it uses, so keep it small for a small cache |
| `enableRootSlabTier` | false | demote and promote slabs through Navy; needs `rootPrefixLen` and `nvmCacheSizeMB` |
| `rootHotnessHalfLifeSecs` | 600 | decay of a root's score |
| `rootSlabWorkerIntervalMs` | 0 | background worker period; 0 disables it |
| `rootMinFreeSlabsPerPool` | 1 | free slabs the worker keeps per pool |
| `rootMaxSlabsPerIteration` | 2 | slabs the worker demotes or promotes per pass |
| `mmContainerShards` | 1 | MM container shards per allocation class; the items of a root share one |
| `rootEvictionSearchLimit` | 0 | search limit of an eviction for a root; 0 keeps the allocator default |
| `rootTierExpectImageFailures` | false | the run must see Navy reject slab images, see `tier_image_failure` |

With `rootPrefixLen` set, `Cache::allocate` calls `allocateWithRoot` and `find`, `asyncFind` and `findToWrite` call the `...WithRoot` variants. The root is the FNV-1a 64-bit hash of the first `rootPrefixLen` key bytes. The online generator writes the key index into the first key bytes, so keys spread over the roots.

When a run ends, before the cache is cleared:

- `Cache::checkRootPlacement()` sweeps the items in RAM and fails the run if an item is in a slab owned by another root, or a chained item is in a slab of another root than its parent's. Items in an unowned slab are allowed.
- `Cache::checkRootSlabTier()` fails the run if the tier is on and no slab was demoted, no slab was promoted, or Navy rejected an image. With `rootTierExpectImageFailures` it instead requires demotions and at least one rejected image.
- `Cache::clearCache()` drops the slab images first, so the destructor check sees the items that only sat in an image.

The tier counters print under "Root Tier" in the stats.

Configs, in `test_configs/feature_stress/root_slab/`. Each one is a ctest named `cachebench-root-slab-<name>` with the label `root_slab`, so `ctest -L root_slab` runs the set. In a Debug build the allocator's XDCHECKs are on for all of them.

| Config | What it exercises |
|---|---|
| `placement` | RAM only, 16 roots, sets, gets and deletes; no slab holds two roots |
| `placement_chained` | chained items stay in the slabs of their parent's root |
| `placement_slab_release` | the random rebalancer and move-on-release with chained items and two pools; per-root current slab, free lists and ownership while slabs leave a class |
| `placement_sharded` | 64 roots on 16 MM container shards; evictions for a root search one shard |
| `placement_consistency` | value consistency in RAM with rebalancing, moving and deletes |
| `tier` | 64 roots on 128 MB, in-memory Navy, lookaside gets, background worker; slabs go to Navy and come back |
| `tier_inline_only` | no worker: demotion only when a hotter root fails to allocate, promotion only on a read miss |
| `tier_background` | worker keeps four free slabs per pool and promotes four slabs per pass |
| `tier_sharded` | the tier with MM container shards and a rooted search limit of 256 |
| `tier_multi_pool` | two pools; images remember their pool and promotion allocates from it |
| `tier_consistency` | no stale value after a slab returns from Navy, with sets and deletes |
| `tier_item_destructor` | each item is destructed once across demotion, promotion, deletes and chained items |
| `tier_image_failure` | a 4 MB Navy region rejects slab images; dropped items still get their destructor and the run reports the failures |

The config and `rootOf` unit tests are in `util/tests/CacheConfigRootTest.cpp`. Allocator-level coverage of the same paths is in `nvmcache/tests/NvmCacheTests.cpp` (`RootSlabDemoteAndPromote`, `RootSlabStaleCopiesAreNotPromoted`, `RootSlabImagesDropWithTheirDestructors`) and `tests/RootSlabTierTest.cpp`.

Files: `cachebench/cache/Cache.h`, `cache/CacheStats.h`, `util/CacheConfig.{h,cpp}`, `runner/CacheStressor.h`, `runner/AsyncCacheStressor.h`, `CMakeLists.txt`, `CacheAllocator::getItemRootHash`, `removeWithRoot` and `dropSlabImages`.
