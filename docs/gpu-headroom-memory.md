# Physical memory guard for speculative GPU blocks

`runtime/vk_headroom.c` allocates spare VMA blocks on a background thread to reduce render-thread allocation stalls.
The Vulkan heap budget alone can permit these extra allocations while system RAM is scarce, especially on integrated
graphics. The worker now also checks `plat_mem_info` once per background pass. It requires the larger of 1 GiB and
20% of physical RAM, plus two candidate blocks, to remain available. Unknown or inconsistent readings refuse
speculative allocation. A new block is charged against the pass's reading before checking another memory type.

A refused top-up releases that type's existing anchor. This does not evict active game resources or guarantee VMA
immediately returns a whole block to the OS. Normal allocations continue on demand; allocation stalls may return
under pressure. `XC2_VRAM_HEADROOM=0` still disables the worker, while `1` enables it subject to both memory guards.
The existing discrete-GPU host-visible exclusion and GPU-budget test remain in effect.

On Iris Xe, a prior four-run title experiment with the setting 1,0,0,1 found about 833 MiB less late working set
with the worker disabled in warm runs. That experiment motivated the policy; it did not test this new guard,
heavy gameplay or a physical 4 GB system. The thresholds are conservative initial policy values, not a measured
optimum. This change alone does not establish 4 GB support or 30 FPS.

The policy fixture tests 4 GB pressure and boundary decisions, larger machines, unknown/invalid/nonfinite readings,
large requested blocks, charging successive types and recovery after pressure. The production allocator translation
unit compiles with warnings treated as errors on Windows and Ubuntu Linux. A fixture including the actual
`runtime/vk_headroom.c` implementation also verifies anchor release without allocation under RAM pressure,
successful allocation, reuse, allocation failure, unknown RAM readings and exhausted GPU budgets on both OSes.
Native gameplay validation remains pending before publication.
