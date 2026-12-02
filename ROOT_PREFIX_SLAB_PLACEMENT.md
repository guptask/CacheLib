# Root-prefix slab placement

Keys that share a root prefix hash are written to slabs that hold only that root. A root may own any number of slabs, but a slab never holds items of two roots.

Status: implemented but not compiled or run. No folly or fbthrift is installed on the dev machine, so the changes were reviewed by hand only.

## Decisions

| Question | Choice |
|---|---|
| Where the root hash comes from | A root extractor in the config (`setRootExtractor()`), or passed explicitly to the `...WithRoot()` calls |
| Eviction when the pool is full | Strict: only items of the same root are recycled. A root with nothing of its own to evict takes a slab from another root (see Eviction) |
| Chained items | Placed in the parent's root; they are not hashed independently |

Hash `0` (`kNoRootHash`) means "no root". Such allocations behave as before and only use slabs that no root owns.

## API

```cpp
WriteHandle CacheAllocator::allocateWithRoot(PoolId id, uint64_t rootHash, Key key,
                                             uint32_t size, uint32_t ttlSecs = 0,
                                             uint32_t creationTime = 0);

// derives the root of every key; see below
config.setRootExtractor([](folly::StringPiece key) -> uint64_t { ... });
```

With a root extractor, the plain `allocate()`, `find()`, `findToWrite()` and `remove()` take the root of the key from it, and so do fills from Navy (`allocateInternal()` asks the extractor when no root is passed). The `...WithRoot()` variants still work and are no longer needed. The extractor must be cheap and always return the same root for a key; `0` places the key in unowned slabs. Without an extractor, `insert()`, `insertOrReplace()` and `remove(handle)` still find the root of an item from its slab header.

Lower layers gained an optional trailing `rootHash` argument (default `kNoRootHash`), so existing callers compile unchanged:

- `MemoryAllocator::allocate(pid, size, rootHash)`
- `MemoryPool::allocate(size, rootHash)`
- `AllocationClass::allocate(rootHash)` and `addSlabAndAllocate(slab, rootHash)`
- `MemoryAllocator::getRootHash(memory)` returns the owner of the slab that holds `memory`.

## How it works

### Slab ownership (`Slab.h`)

`SlabHeader` has three new fields, kept for root-owned slabs only:

- `uint64_t rootHash`, with `getRootHash()` and `setRootHash()`;
- `uint32_t rootActiveAllocs`, the slab's live allocations;
- `uint32_t rootSlot`, the root's dense number in the allocation class, which picks the MM container shard of the root's items.

They are reset by `initialize()`, `resetAllocInfo()` and `clearClassAndUnmark()`, so a released slab is unowned again, and `setRootHash()` resets the count and the slot. The header grows from 7 to 23 bytes. The count and the slot live in the header, not in a DRAM map, so allocate, free and the shard lookup of an item need no extra lookup, and both survive a warm restart with the slab.

### Per-root allocation state (`AllocationClass`)

The class keeps its existing state for the no-root case. For roots it adds:

```cpp
struct RootState {
  Slab* currSlab;       // slab this root is carving from
  uint32_t currOffset;
  FreeList freed;       // freed allocations of slabs owned by this root
  uint32_t numSlabs;        // owned slabs, including those being released
  std::vector<Slab*> slabs; // owned slabs that are not being released
  uint64_t activeAllocs;    // handed out and not freed yet
  bool hasSpace;
};
std::unordered_map<uint64_t, RootState> roots_;
size_t rootsWithSpace_;
```

- **Allocate.** A root takes from its own freed list, then from its current slab, and otherwise takes a free slab of the class, assigns it to itself and makes it current. A root with no slab can only start from a free slab.
- **Free.** `free()` reads the slab header's root and puts the allocation on that root's list, so only the owner can reuse it.
- **Idle roots give their slabs back.** `activeAllocs` counts the root's allocations that are handed out, including those freed during a slab release, which go to the release map. When it reaches 0 and no slab of the root is being released, all the root's slabs go back to the class's free slabs and its state is erased (`reclaimIdleRootLocked`). Its freed allocations live in those slabs and go with them, so no free list is scanned. This is also checked when a release completes or aborts. A restore recomputes the count from the slabs, the free list and the uncarved space. A live root keeps slabs that are partly empty.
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
- An atomic flag `rootedAllocsUsed_` is set by the first allocation with a non-zero root. Until then, eviction behaves as before and pays no extra cost.
- **A root with nothing to evict gets a slab from the background root slab worker** (`requestSlabForRoot`, `grantSlabToRoot`). The allocating thread never releases a slab. A slab release waits for every item of the slab to be let go, and the holders of those items may be waiting for the allocating thread: on a parent handle of a chained allocation, on items a promotion allocated so far, on an item a release marked as moving, or on a lock of the application. Each of these deadlocked in the cachebench configs when releases ran inline.
  - **The allocating thread only evicts.** As without roots, it evicts items of its root that nobody holds, which never waits.
  - **If that finds nothing, it posts a slab request.** Typically the root owns no slab of the class, or all its items are in use. The request is for (pool, class, root), and requests for the same triple are merged. The thread wakes the worker and waits up to `slabRequestWaitMs` (default 20) for the request to be served, then allocates again. The wait is bounded, so if the worker is waiting for an item this thread holds, the thread fails its allocation and lets go of the item.
  - **Some threads never wait.** The worker itself does not wait (it would wait for itself), and neither does a thread that is releasing a slab (it moves items out of it).
  - **The worker grants slabs like the pool rebalancer moves them between classes.** A free slab of the pool goes to the root at once. Otherwise the worker frees one first:
    1. With the tier, it demotes the coldest root of the pool that is colder than the requester, from the class or else from any class of the pool (`demoteColdestRootSlab`, `coldestRootOfPool`).
    2. Without the tier, it reclaims a slab of another root (`reclaimRootSlab`). The victim is the coldest root colder than the requester when hotness is tracked. Otherwise it is the root with the most slabs of the class, if it has more than the requester, so slabs drift from the largest roots to the smallest. A root keeps its last slab of the class unless the requester has none. The victim's items are evicted, to Navy the usual way if it is configured.
    3. As a last resort, it releases the root's own emptiest slab, for a root whose items are all in use or sit deep in a shared MM container shard.
  - **Hold time.** A root that took a slab of a class keeps its slabs of that class for `slabHoldMs` (default 1000). For that long they are not a victim for another root's request and are not demoted. Without it, two roots that each need a slab take one from each other in turn, and every move evicts a whole slab. The root may still give up its own emptiest slab.
  - **One pass serves the whole queue.** The worker serves every queued request on each wake-up, and skips a request whose root has found room since it asked.
  - **A reserve, freed ahead of demand.** On every wake-up the worker also frees slabs until each pool has `minFreeSlabsPerPool` (default 1) free, up to `maxSlabsPerIteration` per pass. With the tier it demotes the coldest root; without it, it reclaims from the root with the most slabs of any class, if that root has at least two there (`refillSlabReserve`, `reclaimLargestRootSlab`). Roots holding a new slab are spared. Most allocations then find a free slab in the pool and need no request.
  - **Promotions do not wait for slabs.** The allocations of a whole-image promotion never wait for a grant: a promotion that waited per record held its image claimed long enough for reads of its keys to time out. Without memory, the image stays in Navy and the root backs off. A read serving its own key may still wait, since that is one item.
  - **The freed slab goes straight to the root.** It becomes the root's current slab (`MemoryPool::addSlabToRoot`, `AllocationClass::addSlabForRoot`), so no other root or unrooted allocation takes it first. If the root found room meanwhile, the slab stays a free slab of the class.
  - **The worker starts on the first request**, so a cache without roots runs no extra thread. With a tier `workerInterval` it runs from the start, and it also does the tier's periodic work every `workerInterval`.
  - **Stats.** `slabsGranted`, `slabRequestsFailed`, `slabsReclaimed` and `ownSlabsReleased`.
- After it is set, `getNextCandidate` skips any candidate whose slab root differs from the requesting root.
- If `evictionSearchTries == 0` and the root has nothing to evict, the search gives up after 3 empty passes instead of looping forever.
- The search for a root has its own limit, `rootEvictionSearchTries` (default 1024, `setRootEvictionSearchLimit()`); the larger of it and `evictionSearchTries` is used. The search skips other roots' items while holding the MM container lock, so a limit of 50 would fail most evictions once a class has more than about 50 roots.
- With `mmContainerShards > 1` the items of a root all go to one shard. The shard is the root's slot in the class (`AllocationClass::getRootSlot()`, also in the slab header) modulo the shard count. Slots are dense: a root takes the smallest free one when it gets its first slab of the class and gives it back when it owns none. The roots therefore spread evenly, and with at least as many shards as roots per class each root has a shard to itself, so an eviction for a root skips nothing (at most 64 shards; with more roots, a shard holds ⌈roots/shards⌉ of them). An eviction for a root searches only its shard and does not update the shard's tail-age hint. Items without a root keep the offset-based shard. This changes the shard of rooted items, so `kCacheRamFormatVersion` was bumped.
- **No search without a slab.** A root that owns no slab of the class has nothing to evict, and `findEviction()` returns at once instead of walking the queue.
- Chained items use the parent's root. Items moved during slab rebalancing keep the old item's root.

### Persistence

- `objects.thrift` has a new `AllocationClassRootObject` (root hash, current slab index and offset, freed list) and `AllocationClassObject.roots` (field 13).
- Restore rebuilds each root's `numSlabs` and `slabs` from the slab headers of the allocated slabs and re-poisons uncarved space for ASAN.
- `kCachelibVersion` is 23 and `kCacheRamFormatVersion` is 9. The slab header layout changed (root hash, per-slab live count, root slot), and rooted items now pick their MM container shard by the root's slot. Existing shared-memory caches, including ones from earlier builds of this branch, will be dropped on upgrade.

## Root slab tier: demote and promote whole slabs through Navy

Status: implemented but not compiled. The std-only parts (`RootHotness`, `RootSlabImage.h`) are unit-tested and pass locally. Everything that needs folly, thrift or Navy (`CacheAllocator`, `NvmCache`, `NvmCacheTests.cpp`) was reviewed by hand only.

Enable with `config.enableRootSlabTier(RootSlabTierConfig{...})`. It needs a Navy cache; without one the tier stays inactive.

### Hotness

`RootHotness` keeps, per root, an access score that halves every `hotnessHalfLifeSecs` (default 600), plus the time of the last access. The score is the primary order; the last access time breaks ties. It is bumped by:

- `allocateWithRoot()` (one per allocation)
- `findWithRoot()` and `findToWriteWithRoot()` (one per call, hit or miss)

With a root extractor, the plain `allocate()`, `find()` and `findToWrite()` go through these and are counted. Without one, plain `find()` does not know the root and is not counted.

Recording is lock free. A root maps to a slot of a fixed table of 4096 slots, and each slot has four cache-line-sized stripes that threads pick by thread, so the access of a hot root is one compare-and-swap on a stripe and threads do not serialize. Roots that map to the same slot share a score, which is fine for ordering by hotness. A score is a saturating fixed-point number with 4 fractional bits, and decay rounds up, so a root that was ever accessed keeps a small positive score.

### Demotion (DRAM to Navy)

Triggers:

- **On allocation failure.** A rooted allocation (or chained item) that finds nothing to evict asks the root slab worker for a slab (see Eviction). The worker demotes the coldest root strictly colder than the requester, so a hot root never loses a slab to a colder one. It reads one slab per root (`getRootSlabs()` walks the roots, not the slabs), so a full cache does not scan its slabs on every failed set.
- **Background.** Every `workerInterval` (0 turns this off; the worker still grants slabs on request), the root slab worker promotes queued rests and demotes the coldest roots while a pool has fewer than `minFreeSlabsPerPool` free slabs, up to `maxSlabsPerIteration` slabs per pool.

How a slab is demoted:

1. The coldest eligible root is picked among the roots that own slabs of the class (`AllocationClass::getRootSlabs()`, one entry per root). Then `getRootSlabForRelease(root)` picks the slab of that root with the fewest live allocations (`rootActiveAllocs` in the header), so the release evicts the fewest items and writes the smallest image. The slab the root is carving from holds its newest items and is only picked when the root owns no other. It walks the slabs of the chosen root only. `reclaimRootSlab()` picks its slab the same way.
2. The existing slab release runs (`SlabReleaseMode::kRebalance`, no receiver), so the slab goes back to the pool's free slabs and any root or class can take it. Item locking, moving and waiter handling are unchanged.
3. For this release the move callback is skipped and every item is evicted. Each regular item, with its chained items, is serialized into one slab image instead of being put to Navy one by one. Expired items follow the normal path. So do items that already have a current copy in Navy (`isNvmClean() && !isNvmEvicted()`, such as items filled from Navy): they keep that copy, take no room in the image, and a read finds them in Navy like any evicted item.
4. The slab is written to Navy as images of about `imageChunkBytes` each (default 256 KB; 0 writes one image per slab). Each image is one object under the key `\x01\x02slab-image:<root>/<seq>` with its own index entry and key filter, so a read miss reads and promotes one chunk instead of the whole slab. Claiming, promotion and destructor ownership all work per image. Each image is wrapped in an `NvmItem`, because Navy inspects every value as one. The writer keeps room for the `NvmItem` header in front of its records (`NvmCache::slabImageHeadroom()`), so the wrapper is written in place and the image is not copied. Each item is serialized once: `NvmCache::buildNvmItem()` builds its `NvmItem` directly in a record reserved in the image (`SlabImageWriter::addInPlace()`), not in a separate buffer that is then copied in. Promotion reads the records as a view into Navy's buffer. `RootNvmIndex` records root, image key, item count, bytes, pool and key filter.
5. The demotion holds its root as a demotion (`RootNvmIndex::Hold::Kind::kDemotion`) from before the first item is unlinked until its images are indexed. A read that misses waits for that hold (up to `missWaitMs`) and then finds the key's image. Without the wait, a key read during the release was reported missing and then came back with its old value once promoted, which cachebench's consistency check flags as inconsistent.

### Promotion (Navy to DRAM)

Triggers:

- **On read miss.** `findWithRoot()` that misses DRAM promotes only the images of the root that may hold the key, usually one, and then looks again. Each image has a Bloom filter of its keys, kept in DRAM with its index entry (`SlabImageKeyFilter`: 10 bits and 4 probes per key, about 1% false positives, about 250 bytes for a slab of 200 items). The root's other images stay in Navy for the background worker or for misses on their own keys.
  - **Serve first.** The miss inserts its own key alone (`serveKeyFromJob`) and queues the rest of the image, so a read costs one item, not a chunk of inserts. This holds with or without the background worker. It also holds while whole-image promotions of the root back off for lack of DRAM: returning a miss for a key that sits in an image would let it come back later, which cachebench's consistency check flags. At most 4 rests are queued (about 1 MB with 256 KB chunks); if the queue is full the rest is promoted inline. A queued rest keeps its image claimed, its data in DRAM and its root held, and skips the records of its served keys. If there is no DRAM for the rest, the image is written to Navy again without those records.
  - **Merged misses.** A miss on a key of a queued rest takes the job, serves its own key from the data already read, and puts the job back. A miss on an image whose promotion is running waits for it, up to `missWaitMs`. A promotion keeps its claim until its items are inserted, so the waiting read finds them.
  - Queued rests are promoted whole by the worker's next pass, by `promoteRoot()` of their root, by `dropSlabImages()` and at shutdown.
  - A lock-free per-root hint says whether a root may have images. When it says no, the handle is returned as it is, so a lookup that is still waiting for Navy stays asynchronous. Only a root with images waits for the lookup before it decides to promote.
- **Background.** The worker promotes one image at a time of the hottest root in Navy, when its pool has a free slab or holds a colder root that can give way.

`promoteRoot()` works image by image:

1. **Read, then claim.** The image is read from Navy, then claimed: it leaves the index, and the claimer owns its records. If Navy evicted it in between, the claim fails and Navy's eviction ran the destructors. An indexed image that Navy no longer has is dropped from the index, so later misses do not look it up again.
2. **Allocate everything first.** Every record gets its DRAM memory (item and chained items, in slabs of the root) before the image leaves Navy (`NvmCache::allocateForSlabImage`). The handles stay nascent, so nothing is copied and no callback runs yet. If any allocation fails, the handles are dropped without destructors, the image goes back to the index (`unclaim`) and stays in Navy, and promotions of the root back off for `promoteRetryIntervalMs`. If Navy evicted the image while it was claimed, the promoter runs the destructors from the copy it read. A shortage of memory therefore keeps an image instead of dropping its items. If memory is short, the allocation path demotes a colder root first.
3. **Commit.** The image is removed from Navy, each handle is filled (`fillFromSlabImage`: copy or `makeObjCb`, `decodeCb`) and inserted. It is inserted through `insertImpl(..., fromSlabImage)`, which accepts an item that is not nvm clean; before this fix, every promoted item hit the "Can't use insert API with nvmCache enabled" check.

If a key already exists in DRAM, the DRAM copy is newer and wins, and the promoted copy is destroyed. A key that was written or removed since its slab went to Navy is skipped, and its destructor runs.

**Stale keys.** `insert()`, `insertOrReplace()` and every `remove()` record the key of a rooted item as superseded while its root has images, and also while a demotion or promotion of the root is in flight (`RootNvmIndex::Hold`):

- A demotion takes the hold before its slab release starts, so a write that lands after the first item is collected, but before the image is indexed, is not missed. Writers record after the write is visible: either the write came first and the old item is not collected, or the record sees the hold.
- A promotion holds the root while its images are out of the index. A remove records both before and after it runs. The promotion checks before it inserts, and checks again after the insert, removing its own item if the key went stale meanwhile. Either the promotion's check sees the remove's record, or the remove sees the promoted item.
- Checks are cheap: a lock-free per-bucket sequence number (`supersedeSeq`) tells the promotion when its snapshot of the stale set is out of date.
- Stale keys are kept as 64-bit hashes, not strings. A collision only makes a promotion drop a copy it could have kept.

**Index.** `RootNvmIndex` is split into 64 shards by root, each with its own lock and condition variable. Every call is about one root, or about one image, whose key names its root, except `roots()`. Writes, removes, claims and peeks of roots in different shards do not contend.

### Item destructors

Items go into an image marked as having a copy in Navy, so their destructor is skipped in DRAM. It runs later, exactly once, by whoever owns the records:

- Navy's eviction of an indexed image (`NvmCache::evictCB` runs the destructor for every record when the drop callback says so). An image the index does not know, left over from before a restart, is also destroyed there.
- A promoter whose claimed image Navy evicted.
- A failed image write, or a record that cannot be filled, is stale, or expired.
- `dropSlabImages()`.

Items recreated from an image are normal DRAM items: they are not nascent once filled, so they get their destructor when they are evicted, replaced, or dropped because a newer DRAM copy won. Before this fix, a promoted copy that lost to a DRAM copy was freed while still nascent and never got its destructor.

### Stats and config

`getRootSlabTierStats()` returns slabs and items demoted and promoted (`slabsPromoted` counts promoted images, which are chunks of slabs unless `imageChunkBytes` is 0), image write failures, images Navy dropped, items lost on promotion, stale copies skipped, images in Navy, slabs reclaimed from another root without the tier (`slabsReclaimed`) and own slabs a root gave up to allocate (`ownSlabsReleased`). `getRootHotness(root)` returns a root's current score.

`RootSlabTierConfig`:

| Field | Default | Meaning |
|---|---|---|
| `hotnessHalfLifeSecs` | 600 | decay of a root's score |
| `workerInterval` | 0 | period of the tier's background demotions and promotions; 0 turns them off, slabs are still granted on request |
| `slabRequestWaitMs` | 20 | how long a rooted allocation that found nothing to evict waits for the root slab worker to grant it a slab; 0 does not wait |
| `slabHoldMs` | 1000 | a root keeps the slabs of a class it took one of for at least this long; they are not taken for another root or demoted meanwhile |
| `minFreeSlabsPerPool` | 1 | free slabs the root slab worker keeps per pool, with or without the tier, freeing them ahead of demand |
| `maxSlabsPerIteration` | 2 | slabs the worker demotes or promotes per pass |
| `promoteRetryIntervalMs` | 100 | after a promotion found no DRAM for an image, further promotions of the root wait this long |
| `missWaitMs` | 1000 | a read miss waits this long for a demotion of its root, or for another thread promoting its image; 0 returns the miss |
| `imageChunkBytes` | 262144 | a demoted slab is written as images of about this size, each read and promoted on its own; 0 writes one image per slab |

### Limits of the tier

- **Region size.** An image is about `imageChunkBytes` (whole-slab images up to 4 MB) plus per-record overhead. Navy rejects one that does not fit a block cache region. A rejected image drops its items and counts as an image write failure.
- **Removes of keys not in DRAM need the root.** Inserts and removes of an item in DRAM know its root from the slab header. A `remove(key)` of a key that is only in an image needs the root, from the extractor or `removeWithRoot()`. Without either, the copy stays in the image and comes back on promotion. The stale-key set is kept in DRAM while the root has images or is held.
- **Not persisted.** The index lives in DRAM. After a restart the images stay in Navy until Navy evicts them, and nothing promotes them; their destructors run on that eviction.
- **Reads need the root.** Only `findWithRoot()` (or `find()` with an extractor) promotes. Without an extractor, a plain `find()` of a demoted key misses.
- **Transient miss.** A read that finds its root being demoted, or its image being promoted by another thread, waits up to `missWaitMs` and misses if that is not enough. A read for which not even one item can be allocated also misses. Only reads that know the root (`findWithRoot()`, or any find with a root extractor) wait.
- **Promotion allocates a whole image at once.** Holding the nascent handles of an image needs up to a slab of memory for the root before anything is inserted.
- **A read miss reads one chunk.** That is about `imageChunkBytes` (256 KB) instead of a slab, of which it inserts one item. A smaller chunk lowers the read but adds index entries and Navy objects. A false positive of the key filter can add another chunk. Without the worker, a queued rest waits for misses on its keys, `promoteRoot()` or shutdown, holding its chunk in DRAM.
- **Eviction cost.** With more roots per class than MM container shards (at most 64), strict same-root eviction still walks past the items of the roots that share the shard while it holds the MM container lock. If it finds nothing within the limit, the root gives up its own emptiest slab, which evicts more items than one allocation needs.
- **Hotness is approximate.** Roots that share a slot of the hotness table share a score.
- **Granting a slab takes the worker.** A root that needs a slab waits for the worker (up to `slabRequestWaitMs`) instead of freeing one itself. If the worker is waiting for an item that the allocating thread holds, the allocation fails after the wait.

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
- `RootSlabForReleaseHasTheFewestLiveItems`: the per-slab live count follows allocations and frees, the slab with the fewest live items is picked, the current slab is not while the root owns another, and a slab being released is not offered.
- `RootsGetDenseSlotsInTheirSlabHeaders`: roots get the smallest free slot, written to every slab they own, and give it back with their last slab.
- `RootSlotsSurviveRestore`: slots come back from the slab headers, and the gaps are reused.
- `IdleRootGivesBackItsSlabs`: a root keeps its slabs while one allocation is active and gives them all back to the class on the last free.
- `IdleRootIsReclaimedAfterRestore`: the active count recomputed on restore is exact.

## Limitations

- **Starvation with the tier but no colder root.** Without the tier, a root with nothing to evict takes a slab from another root. With the tier, it only takes one from a colder root, so the coldest root can still fail to allocate.
- **Slab churn with more roots than slabs.** Without hotness, a root without a slab takes one from the largest root even if that root owns a single slab, which can then take one back. Each move evicts a whole slab. Keep the number of roots per class below the number of slabs.
- **Partly empty slabs stay with their root.** Only a root with no active allocations gives its slabs back; a live root keeps slabs that are mostly free until another root reclaims one.
- **Eviction cost.** Skipping other roots' items walks the eviction queue. Dense root slots on `mmContainerShards` shards remove the skipping while there are no more roots per class than shards; beyond that, it grows with the roots per shard.
- **Unrooted paths.** Without a root extractor, allocations through the plain `allocate()`, such as NVM fills, get no root.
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
| `rootImageChunkKB` | 256 | `imageChunkBytes` in KB; 0 writes one image per slab (`tier_image_failure` uses that, so its 4 MB region rejects them) |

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

The config and `rootOf` unit tests are in `util/tests/CacheConfigRootTest.cpp`. Allocator-level coverage of the same paths is in `nvmcache/tests/NvmCacheTests.cpp` (`RootSlabDemoteAndPromote`, `RootSlabStaleCopiesAreNotPromoted`, `RootSlabImagesDropWithTheirDestructors`, `RootSlabReadMissServesItsKeyAndDefersTheRest`, `RootExtractorRoutesThePlainApis`, `RootWithNothingToEvictTakesASlabWithoutTheTier`) and `tests/RootSlabTierTest.cpp`.

Files: `cachebench/cache/Cache.h`, `cache/CacheStats.h`, `util/CacheConfig.{h,cpp}`, `runner/CacheStressor.h`, `runner/AsyncCacheStressor.h`, `CMakeLists.txt`, `CacheAllocator::getItemRootHash`, `removeWithRoot` and `dropSlabImages`.
