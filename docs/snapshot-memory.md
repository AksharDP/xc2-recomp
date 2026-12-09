# Bounded shadow snapshot reuse

The copy-based GPU memory path records CPU snapshots until GPU writes finish. These snapshots already use
power-of-two malloc buffers to avoid allocating and faulting fresh pages for every submission. Previously,
released buffers stayed in the free lists indefinitely, retaining the sum of every size class's high-water mark.

`runtime/vk_memory.c` `snap_release` now keeps at most 32 idle buffers and 16 MiB of their rounded allocations,
including the 16-byte headers. Overflow goes back to the C allocator. This does not limit active snapshots, discard
pending GPU writes or change their contents. `snap_alloc` subtracts checked-out buffers from the idle accounting;
`vk_mem_shutdown` drains the cache after releasing pending snapshots. The existing mutex protects this accounting.

This applies the bounded-reuse approach in TotK Recomp's `runtime/vk_memory.c` `chunk_new` / `snap_free`, commit
[`33d3645`](https://github.com/valentderah/totk-pc-recomp/commit/33d3645d9054e5df5c51b908b35b2a804df44512).
TotK's buffers use Vulkan staging allocations; these XC2 buffers use malloc. This is an independent implementation
of the policy, and its limits are an initial bounded default rather than a measured optimum for XC2 gameplay.

The policy has no GPU-vendor, Vulkan-extension, CPU instruction-set or operating-system dependency. Tests include
the complete production implementation with counted real malloc/free calls and synthetic snapshot contents; they
require Vulkan/VMA headers to compile but create no device. All eleven scenarios pass locally on Windows and Ubuntu
WSL; the Linux CI workflow includes them with required dependencies. Passing these checks does not establish that every Windows PC can run XC2: its existing native CPU, OS,
graphics and game-memory requirements still apply.

In a local CPU fixture that allocates then releases 24 one-MiB snapshots, requested malloc storage retained by the
cache falls from 25,166,208 to 15,728,880 bytes. A released oversized block leaves no cached storage. One warm buffer
is reused for 100 more cycles without another malloc. The same fixture covers mixed classes, the block-count cap,
active snapshots above the cache limit and full shutdown with a pending snapshot.

These are allocator-retention measurements, not process working-set or gameplay results. A C allocator may retain
freed pages internally. Workloads needing more than the cache budget can allocate again on later submissions;
native scene tests must measure frame times and process commit before claiming an overall performance gain.

This cache is used by shadow write-back, not the direct host-import path. It therefore does not by itself reduce
memory use for the low-memory integrated-GPU configuration that selects direct import. A 4 GiB machine still needs
room for the OS, game data, renderer and shared GPU allocations; neither a 4 GiB total footprint nor 30 FPS has been
validated by these tests.
