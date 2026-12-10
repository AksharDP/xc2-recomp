# CPU cost of differential write-back

For ranges with a usable before image, the shadow and mirror completion paths compare it with GPU data and copy
back only bytes the GPU changed: the destination can already contain newer CPU data. `memory_copy_changed` compares 16 bytes
with SSE2, skips an unchanged vector, stores a fully changed vector, and writes individual changed bytes in a
partly changed vector. It neither allocates nor adds an instruction-set requirement beyond baseline x86-64.
For those ranges, the mirror path still thaws guest memory only when its first changed byte is found, before writing it.
Existing fallback paths without a usable before image copy the whole range; mirror gaps are also thawed and copied
whole. Those fallbacks can overwrite newer CPU data in bytes the GPU did not change. This optimization does not
change or fix that fallback behavior.

This reduces comparison/copy work; it does not reduce GPU work or the size of live snapshots. Direct-import mode
does not use differential write-back. No overall FPS gain is established by the synthetic results below.

## Validation on December 8, 2026

On a Core i5-1240P laptop, both Windows and Ubuntu WSL passed 49,536 byte-oracle cases and 260 protected-page
cases at each of baseline x86-64, v2 and v3 compiler targets. Cases vary source/destination alignment, unchanged
CPU bytes, changed vectors, alternating bytes and tails. Protected pages catch overreads/overwrites, and an
unchanged read-only destination catches unwanted stores. GCC AddressSanitizer and UndefinedBehaviorSanitizer
also passed on Linux. The production `wb_done` fixture checks changed and unchanged before/after images,
piece sorting, preservation of CPU bytes, thaw-before-write ordering, counters and allocation retirement.

`tests/memory_diff_bench.c` compares the previous loop against the production helper, using synthetic 4 MiB
buffers, 100 passes and four alternating baseline/candidate rounds. Built with Clang `-O2 -march=x86-64-v3`,
median baseline time divided by median candidate time was:

| Changed bytes | Ubuntu WSL | Windows |
| --- | ---: | ---: |
| None | 1.33x | 1.08x |
| One per 4096 | 1.22x | 1.23x |
| Ten per 64 | 2.26x | 2.29x |
| Alternating | 5.88x | 5.85x |
| All | 4.05x | 6.02x |

These are warm synthetic loop measurements on this host, not an i3 benchmark, game-derived traffic distribution,
GPU completion timing or gameplay FPS. The benchmark excludes the mirror path's preliminary `memcmp` and thaw
operation. System load and clock variation affect the timings; compare paired results within an OS, not absolute
times across systems. A prior 64-byte `memcmp` approach regressed mixed data and was rejected.

To reproduce on a v3-capable Linux host:

```sh
mkdir -p build/memory-diff
clang -O2 -march=x86-64-v3 -I runtime tests/memory_diff_bench.c -o build/memory-diff/bench
build/memory-diff/bench
XC2_TEST_CPU_LEVEL=3 XC2_TEST_REQUIRE_DEPS=1 python3 tests/memory_diff_test.py
```

The output is `pattern round baseline_ms candidate_ms`; patterns follow the table order starting at zero.
Omit `XC2_TEST_CPU_LEVEL` on an unknown CPU: the test executes the baseline build and only compiles v2/v3.
Native scene comparisons remain necessary before claiming a game performance improvement.
