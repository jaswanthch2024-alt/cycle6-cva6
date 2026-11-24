# Cycle6 as a standalone core with a matchlib AXI4 port (`CYCLE6_AXIPORT`)

This build packages the Cycle6 CVA6 pipeline as a SystemC module,
`cycle6::cycle6_cva6<CoreCfg, AxiCfg>`, that you instantiate in your own
platform. The core's only connection to memory and peripherals is an AXI4
manager port built from matchlib's `axi::axi4<AxiCfg>` types
(`matchlib-main/cmod/include/axi/axi4.h`). Memory, interconnect and
peripherals are yours.

Every instruction fetch, load, store, atomic and page-table access travels
over that port with its real data. The core has no TLM path to memory.

The validated TLM build (`CYCLE6_AXI`, the default) is unchanged and still
gives the published results; this is a separate build.

## Requirements

- A C++17 compiler (tested: GCC 13) and CMake 3.10 or newer.
- SystemC 3.0.2 and spdlog come as git submodules: clone with
  `git clone --recursive`, or run `git submodule update --init systemc spdlog`.
  The build uses the vendored SystemC by default (`USE_LOCAL_SYSTEMC=ON`).
  Matchlib's Connections library needs SystemC's internal kernel headers, which
  distribution packages often do not ship; if you build against your own
  SystemC, it must provide them (SystemC 3.0.x built from source does).
- Matchlib is vendored in `third_party/matchlib_kit`, the same `axi/axi4.h` as
  matchlib-main. Your platform and the core must be compiled with the same
  matchlib/Connections settings. The core is built with `CONNECTIONS_ACCURATE_SIM`
  and `HLS_CATAPULT`, which the `riscv_vp_core` target passes on to everything
  that links it.

## Build

```sh
cmake -S . -B build_axiport -DTIMING_MODEL=CYCLE6_AXIPORT -DAXIPORT_DATA_WIDTH=128 \
      -DCMAKE_BUILD_TYPE=Release
cmake --build build_axiport --target RISCV_VP_AXIPORT -j
```

The cache line size (in bits) and the cache size (in bytes) are build options.
Both must be powers of two. Leave them out for the CVA6 default (128 bit lines,
I$ 16 KB, D$ 32 KB):

```sh
cmake -S . -B build_l512 -DTIMING_MODEL=CYCLE6_AXIPORT -DAXIPORT_DATA_WIDTH=128 \
      -DVP_ICACHE_LINE_BITS=512 -DVP_ICACHE_SIZE_BYTES=16384 \
      -DVP_DCACHE_LINE_BITS=512 -DVP_DCACHE_SIZE_BYTES=262144   # 64 byte lines, D$ 256 KB
```

The line can be 128 to 2048 bits. The I$ has 4 ways and the D$ has 8, so the
sets are size / (ways x line size). A line wider than the bus is refilled with
one burst of line / bus width beats. The older options also work: line size in
bytes (`VP_DCACHE_LINE_BYTES`) and the number of sets (`VP_DCACHE_SETS`), the
same for the I$. Do not give two values that disagree, the build stops with a
message.

`AXIPORT_DATA_WIDTH` only sets the width used by the example platform (64, 128,
256, 1024 and 2048 were tested); in your own platform the width comes from your
`AxiCfg`.

Run the example platform on a bare-metal program (Intel HEX, linked at
0x8000_0000):

```sh
build_axiport/RISCV_VP_AXIPORT -f tests/hex/int_alu_bench.hex --latency 2
```

| Option | Meaning |
|---|---|
| `--latency N` | each memory response leaves N cycles after its request was accepted (minimum 1); requests are pipelined and answered in order |
| `--splitter` | route through matchlib's `AxiSplitter` (DRAM on one port, devices on the other) instead of connecting the memory directly |
| `--tohost ADDR` | address of the riscv-tests `tohost` symbol (default 0x8000_1000); HTIF console output is printed |
| `--max-cycles N` | stop after N cycles |

The example platform is the reference for "does it run": it holds memory,
the HTIF `tohost`, the benchmark result port (0x9000_0018) and a minimal UART
(0x1000_0000).

## Use in your platform

### Getting the core into your CMake project

```cmake
set(TIMING_MODEL CYCLE6_AXIPORT CACHE STRING "")   # before add_subdirectory
set(BUILD_ROBUST_HEX OFF CACHE BOOL "")
add_subdirectory(path/to/riscv-vp)                 # builds SystemC, spdlog, riscv_vp_core

add_executable(my_soc my_soc.cpp)
target_link_libraries(my_soc PRIVATE riscv_vp_core)  # include paths, matchlib, definitions
set_target_properties(my_soc PROPERTIES CXX_STANDARD 17)
```

The cache options above are set the same way, before `add_subdirectory`:
`set(VP_DCACHE_LINE_BITS 512 CACHE STRING "")`.
This was tested from an outside project that uses the `axi4` configuration
from the integration request (128-bit data, 32-bit address, 4-bit ID, bursts
up to 256) with matchlib's own testbench `Subordinate` (`axi/testbench/Subordinate.h`)
as the memory. Eight programs ran with identical instruction counts and result
signatures to the example platform; cycle counts differ because that memory has
its own latency.

```cpp
#include "axiport/cycle6_cva6.h"

struct my_axi_config { enum { dataWidth = 128, addrWidth = 32, idWidth = 4, /* ... */ }; };

struct my_core_config : cycle6::core_config_default {
  static constexpr uint64_t reset_pc       = 0x80000000;
  // regions that may be cached, `to` is the last address of a region
  static constexpr std::array<cycle6::region, 2> cacheable_regions = {{
      {0x80000000, 0x8FFFFFFF}, {0xA0000000, 0xA0FFFFFF}}};
};

SC_MODULE(MySoC) {
  sc_in<bool> clk;
  sc_signal<bool> rst_bar, mtip, msip, seip;
  axi::axi4<my_axi_config>::read::chan<>  rd{"rd"};
  axi::axi4<my_axi_config>::write::chan<> wr{"wr"};
  cycle6::cycle6_cva6<my_core_config, my_axi_config> core{"core"};
  // ... your interconnect / memory / peripherals bound to rd, wr ...
  SC_CTOR(MySoC) {
    core.clk(clk);  core.rst_bar(rst_bar);
    core.timer_irq(mtip);  core.soft_irq(msip);  core.ext_irq(seip);
    core.axi_rd(rd);  core.axi_wr(wr);
  }
};
```

Construct the channels inside an `sc_module`, as matchlib Connections
requires. `core.cpu().printStats()` prints the pipeline statistics.

If something else writes a memory area the core reads (an HTIF `tohost`, a
mailbox, a buffer a DMA fills), make that area uncached before the
simulation starts; the core's caches are not coherent with other agents:

```cpp
core.set_uncached_window(0x80001000, 0x1000);
```

### Ports

| Port | Type | Meaning |
|---|---|---|
| `clk` | `sc_in<bool>` | core clock; the pipeline advances one stage step per rising edge |
| `rst_bar` | `sc_in<bool>` | active-low reset of the AXI managers |
| `timer_irq`, `soft_irq`, `ext_irq` | `sc_in<bool>` | MTIP, MSIP and SEIP lines (from your CLINT/PLIC) |
| `axi_rd` | `axi4<AxiCfg>::read::manager<>` | AR / R |
| `axi_wr` | `axi4<AxiCfg>::write::manager<>` | AW / W / B |

### `AxiCfg` requirements

- `dataWidth`: a power of two, 64 or more. A 16-byte cache line takes 2 beats
  at 64 bits, 1 beat at 128 bits and above.
- `useWriteStrobes = 1`: byte and half-word stores are single beats with strobes.
- `useBurst = 1` when a cache line is wider than the bus.
- Any `idWidth`. The core uses ID 0 for every transaction, so it relies on the
  AXI rule that responses with one ID return in order.
- The address must fit `addrWidth` (an out-of-range address is reported as an error).

### `CoreCfg` fields

| Field | Default | |
|---|---|---|
| `reset_pc` | 0x8000_0000 | first fetch address (the constructor can override it) |
| `reset_sp` | 0x9FFF_FFF8 (top of a 512 MB memory at 0x8000_0000, minus 8) | initial `sp`, as in the Cycle6 VP; crt0 normally sets its own. Set it yourself if your memory is somewhere else |
| `cacheable_regions` | empty, so the one range below is used | a list of `{from, to}` regions that may be cached, `to` is the last address. Everything outside them is uncached (one AXI transfer per access), so put peripherals there. Regions can overlap |
| `cacheable_base`, `cacheable_size` | 0x8000_0000, 1 GB (as in CVA6) | the single cacheable range used when `cacheable_regions` is empty |
| `aux_queue_depth` | 8 | queued writes before the pipeline waits |
| `arbiter_outstanding` | 4 | read requests the internal arbiter tracks; also the number of writes in flight without a B response |
| `icache_line_bits`, `icache_size_bytes`, `dcache_line_bits`, `dcache_size_bytes` | 128 bits, 16 KB, 128 bits, 32 KB | the cache geometry in bits and bytes. It is set when the core is built (see Build); these fields have to say the same, otherwise it does not compile. The ways (`icache_ways` 4, `dcache_ways` 8) are fixed |
| ISA | RV64IMAFDC, M/S/U, Sv39 | fixed in this version |

## How it works

The I$ and the D$ share one AXI port, like in CVA6. Inside, I$ refills, D$
refills and the AUX helper each send reads, matchlib's `AxiArbiter` merges them
onto `axi_rd`, and AUX (the only writer) drives `axi_wr`. All transactions use
ID 0, so the interconnect has to return answers in order.

Inside the core:

```
 Cycle6 pipeline ─► I$ (data) ─► I$ refill reads ──┐
                ─► D$ (data) ─► D$ refill reads ──┼─► matchlib AxiArbiter ─► axi_rd (AR, R)
                ─► AUX ─────────► blocking reads ──┘
                         └──────► writes ────────────────────────────────► axi_wr (AW, W, B)
```

AUX is the only writer, so writes go straight to `axi_wr` without arbitration:
AW and W are handed over independently, one write per cycle, without waiting
for B (up to `arbiter_outstanding` in flight).

- **Caches hold data.** A fetch or load that hits reads the cache. A miss
  sends a line refill (INCR burst) and the instruction or load value comes from
  the returned line. The pipeline timing around a miss is the same as in the
  validated model: independent instructions keep going while the refill is out.
- **Stores** are write-through, no write-allocate, as in CVA6's write-through
  D$. Each committed store becomes one AXI write with strobes. A store to a
  line that is in the D$ also updates the line.
- **Ordering.** A refill (I$ or D$) is not sent while a write to the same line
  is queued or waiting for its B response, so it never returns data older than
  a store the core already wrote; this also covers code the program writes.
  Blocking reads wait for all earlier writes.
- **Uncached accesses** (outside all cacheable regions) are single transfers.
  The regions apply to code and data, as in CVA6. Code from outside the
  regions is not cached: each instruction is read over AXI as the 8 bytes around
  it (two reads if a 32-bit instruction crosses an 8-byte boundary), and nothing
  is put in the I$. The pipeline waits for that read; in CVA6 only the fetch side
  waits, so the timing of uncached code is approximate. You can also change the
  regions from your platform code before the simulation starts:
  `core.add_cacheable_region(from, to)` and `core.clear_cacheable_regions()` (the
  config regions stay unless you clear them first). The example platform takes
  `--cacheable FROM:TO`, repeated for several regions, which replaces the config
  regions.
- **Same regions as CVA6.** CVA6 describes a region as base and length, with
  the end not included (`CachedRegionAddrBase`, `CachedRegionLength`). Here a
  region is `{from, to}` with `to` included, so a CVA6 region is
  `{base, base + length - 1}`. CVA6's default for `cv64a6_imafdc_sv39` is one
  region of 1 GB at 0x8000_0000, which is also the default here.
- **Atomics, page-table walks, FP loads that miss, misaligned accesses:** these
  use a blocking access through the AUX manager; the pipeline waits for the
  response.
- **FENCE.I, SFENCE.VMA and SATP writes** flush the I$, which is
  virtually tagged as in the validated model.
- **Interrupts** are sampled on every rising clock edge, so the core works with
  any clock period.
- **Reset.** `rst_bar` resets the AXI side (managers and arbiter). The pipeline
  itself starts at time 0 and simply waits for its first fetch while `rst_bar`
  is low, so assert reset at the start of the simulation, before the first
  clock edge, and release it once. A reset in the middle of a run is not
  supported.
- **Compile-time checks.** The core refuses configurations that would hang or
  misbehave: `useWriteResponses` and `useLast` must be 1, `useWriteStrobes`
  must be 1, a line wider than the bus needs `useBurst = 1`, and the geometry in
  `CoreCfg` must match the build.
- **Not coherent.** If another agent writes memory the core reads, put that
  range in an uncached window (`set_uncached_window`).

## Results (23 Nov 2026)

All runs use the example platform. "Frozen" is the validated TLM build
(`CYCLE6_AXI`), whose numbers are the published, RTL-compared ones; the TLM
build was rebuilt from this source and still reproduces all 109 reference
results exactly.

**Data correctness.** On all 109 workloads of the paper audit (benchmarks
and probes), at 64, 128 and 256 bits and through matchlib's `AxiSplitter`,
every program's result signature is identical to the TLM build. On the 244
riscv-tests (rv64ui/um/ua/uf/ud/uc, -p and -v, rv64si, rv64mi), every test that
passes on the TLM build also passes here (193 pass vs 191; the two extra are
`rv64uc-p-rvc` and `rv64ui-p-ld_st`, which the TLM platform cannot report
because it watches only `tohost` = 0x8000_1000). No AXI error responses.

**Timing.** With the example memory at `--latency 1` (the memory latency of the
validated model), the AXI-port core reproduces the validated TLM model at the
same configuration. Sweep of AXI width × cache line size × D$ size
(I$ 16 KB, same line size in both caches), 20 workloads per point: the 18
paper benchmarks plus two D$-miss probes. Columns give the median / worst
cycle difference to the TLM build with the same geometry and width:

| Cache line, D$ size | 64-bit AXI | 128-bit AXI | 256-bit AXI |
|---|---|---|---|
| 128 bits (16 B), 32 KB (CVA6) | 0.000% / +1.32% | 0.000% / +1.35% | 0.000% / +1.35% |
| 128 bits (16 B), 256 KB | 0.000% / +1.32% | 0.000% / +1.35% | 0.000% / +1.35% |
| 512 bits (64 B), 32 KB | 0.000% / +0.47% | 0.000% / +0.48% | 0.000% / +0.49% |
| 512 bits (64 B), 256 KB | 0.000% / +0.47% | 0.000% / +0.48% | 0.000% / +0.49% |
| 1024 bits (128 B), 32 KB | 0.000% / +0.25% | 0.000% / +0.25% | 0.000% / +0.26% |
| 1024 bits (128 B), 256 KB | 0.000% / +0.24% | 0.000% / +0.25% | 0.000% / +0.26% |

The worst case is always SpMV (double): FP loads that miss make the pipeline
wait for the refill here, while the TLM model lets independent instructions
continue. All 360 runs were functionally identical to the TLM build.

**Largest configuration.** 1024-bit AXI with 2048-bit (256 B) cache lines,
32 KB and 256 KB D$, 11 programs against the TLM build with the same geometry:
identical result signatures and instruction counts, cycles within 0.00% except
SpMV (double) at +0.13%. At 2048-bit AXI (example platform; the TLM build has
no variant above 1024 bits to compare against) the same 11 programs give
identical instruction counts and signatures, and slightly fewer cycles than at
1024 bits because a 256 B line is one beat instead of two.

At 64 bits and the CVA6 geometry this is also the published, RTL-compared
configuration; over all 109 audit workloads the median difference is 0.001%.

Higher `--latency` values model a slower memory or interconnect; every extra
cycle adds directly to each miss. Through `AxiSplitter` the memory-bound
programs are slower again (up to +18% on mem_contention), because that
splitter allows only one outstanding transaction.

## Limitations of this version

- **Timing in your interconnect is not validated against the CVA6 RTL.** The
  pipeline rules are the RTL-validated Cycle6 defaults; the memory side now
  depends on your interconnect and memory, and has not been compared with the
  RTL in such a system.
- Every transaction uses ID 0, so responses come back in request order. I$ and
  D$ refills can both be outstanding, but one cannot overtake the other; CVA6
  uses different IDs and can return them out of order.
- One D$ miss at a time (CVA6's write-through D$ has one MSHR as well).
- Atomics are executed as a read and a write by the core, not as AXI atomic
  or exclusive transactions; that is correct with a single core only.
- AXI error responses are reported as warnings; they do not raise access
  faults.
- FENCE.I does not wait for buffered stores to drain first.
- No ISA or cache-geometry options yet (see `CoreCfg`).
- Linux boot needs your CLINT, PLIC, UART and a device tree; it has not been
  run in this build.
