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
- Matchlib is vendored in `third_party/matchlib_kit` and used by default. To
  build against your own copy of the same kit, pass `-DMATCHLIB_ROOT=<path>`
  (the folder that holds `matchlib-main`, `matchlib_connections-master`,
  `ac_types-master` and so on). Versions that call the port classes
  `master`/`slave` and versions that call them `manager`/`subordinate` both
  work. Your platform and the core must be compiled with the same
  matchlib/Connections settings. The core is built with `CONNECTIONS_ACCURATE_SIM`
  and `HLS_CATAPULT`, which the `cycle6_core` target passes on to everything
  that links it.

## Build

To use an installed SystemC and your own MatchLib instead of the bundled ones:

```sh
SYSTEMC_HOME=/opt/systemc cmake -S . -B build_axiport -DTIMING_MODEL=CYCLE6_AXIPORT \
      -DUSE_LOCAL_SYSTEMC=OFF -DMATCHLIB_ROOT=<path to the kit> -DCMAKE_BUILD_TYPE=Release
```

This was tested with SystemC 2.3.3 in `/opt/systemc` and the MatchLib examples
kit at commit `a1934c9`: the 31 programs in `tests/hex` give the same results as
with the bundled versions.

With the bundled versions:

```sh
cmake -S . -B build_axiport -DTIMING_MODEL=CYCLE6_AXIPORT -DAXIPORT_DATA_WIDTH=128 \
      -DCMAKE_BUILD_TYPE=Release
cmake --build build_axiport --target RISCV_VP_AXIPORT -j
```

The cache line size (in bits) and the cache size (in bytes) are set in your
core config, see `CoreCfg` below. The core library is the same for every size.
The `VP_*CACHE_*` CMake options of the other builds do not apply here.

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
| `--ram-rmw` | the DRAM is a RAM without byte enables: every write that does not cover a whole RAM word is a read-modify-write (RMW) |
| `--ram-merge N` | the same RAM behind a merge buffer of N words in the memory controller (see below) |
| `--ram-keep-reads` | with `--ram-merge`: words read from the RAM stay in the buffer, so a later partial write to them needs no RAM read |
| `--ram-width BITS` | RAM word width, a power of two up to the bus width (default: the bus width) |
| `--ram-timing R,M,W` | RAM cycles to read, modify and write a word (default 2,1,1) |

The example platform is the reference for "does it run": it holds memory,
the HTIF `tohost`, the benchmark result port (0x9000_0018) and a minimal UART
(0x1000_0000).

By default its memory has byte enables: a write changes only its strobed
bytes and costs nothing beyond `--latency`. With `--ram-rmw` or `--ram-merge`
the DRAM is modelled as a RAM that only reads and writes whole words, behind
a controller (`tools/axiport/ram_merge_ctrl.h`, usable on its own):

- A write that covers a whole word is one RAM write. A partial word needs an
  RMW: read the word, put the new bytes in, write it back.
- `--ram-merge N` keeps partial words in a buffer of N entries, one per RAM
  word. Later writes to the same word merge into it. An entry leaves when its
  place is needed (least recently used first) or at the end of the run: as a
  plain write if all its bytes were written, otherwise as one RMW for all the
  writes merged into it. Reads see the buffered bytes, so data is always the
  newest. This is not in CVA6: CVA6's memories all have byte enables.
- The RAM does one operation at a time, not pipelined. Every operation takes
  its `--ram-timing` cycles; an R answer waits for its RAM read, and a B waits
  for the RAM work its write caused (a write that only went into the buffer
  is answered after `--latency`).
- The run prints RAM reads, writes, RMWs, full-word writes, merged writes,
  reads answered from the buffer and the RAM busy cycles.

## Core and system folders

| Folder | What it is |
|---|---|
| `core/include/cycle6/` | the only headers your code includes: `cycle6_cva6.h` (the core), `core_config.h`, `cpu_handle.h`, `axi_port_if.h`, `axi_names.h` |
| `core/model/`, `core/src/` | the pipeline model: private headers and sources |
| `core/CMakeLists.txt` | builds the library `cycle6_core` from `core/` only |
| `inc/`, `src/` | the virtual prototype around the same model (bus, memory, peripherals) and its other CPU models. The core does not use them |
| `tools/axiport/` | example system around the core: clock, reset, memory and test devices |

## Use in your platform

### Getting the core into your CMake project

```cmake
add_subdirectory(path/to/riscv-vp/core cycle6_core)
add_executable(my_soc my_soc.cpp)
target_link_libraries(my_soc PRIVATE cycle6_core)
```

`my_soc` gets `core/include`, MatchLib, SystemC and the three MatchLib defines,
nothing else from this repository. Options, set before `add_subdirectory`:

| Option | Default | |
|---|---|---|
| `MATCHLIB_ROOT` | `third_party/matchlib_kit` | your MatchLib kit |
| `USE_LOCAL_SYSTEMC` | `ON` | `OFF`: use an installed SystemC, found through `SYSTEMC_HOME` |

If your project already defines the targets `SystemC::systemc` or
`spdlog::spdlog`, they are used as they are. SystemC and spdlog come as git
submodules (`git submodule update --init systemc spdlog`).

```cpp
#include "cycle6/cycle6_cva6.h"

// my_axi_config is your matchlib AXI config (an enum with dataWidth, addrWidth
// and the other axi4 fields).

struct my_core_config : cycle6::core_config_default {
  static constexpr uint64_t reset_pc          = 0x80000000;
  static constexpr unsigned icache_size_bytes = 16384, icache_line_bits = 128;
  static constexpr unsigned dcache_size_bytes = 32768, dcache_line_bits = 128;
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
  // bind your interconnect, memory and peripherals to rd and wr
  SC_CTOR(MySoC) {
    core.clk(clk);  core.rst_bar(rst_bar);
    core.timer_irq(mtip);  core.soft_irq(msip);  core.ext_irq(seip);
    core.axi_rd(rd);  core.axi_wr(wr);
  }
};
```

Construct the channels inside an `sc_module`, as matchlib Connections
requires. `core.cpu()` gives the statistics (`printStats()`, `cycles()`,
`instructions()`), the start registers (`set_register`) and an optional hook
that runs when the core waits in WFI (`set_wfi_hook`).

If something else writes a memory area the core reads (an HTIF `tohost`, a
mailbox, a buffer a DMA fills), make that area uncached before the
simulation starts; the core's caches are not coherent with other agents:

```cpp
core.set_uncached_window(0x80001000, 0x1000);
```

### Building without CMake

Compile your own files that include `cycle6/cycle6_cva6.h` with:

```
-std=c++17
-DCONNECTIONS_ACCURATE_SIM=1 -DHLS_CATAPULT=1 -DENABLE_AC_VCD_TRACE=0
```

and these include paths, plus SystemC (`<kit>` is the MatchLib folder):

```
core/include
<kit>/matchlib_examples/include
<kit>/matchlib-main/cmod/include
<kit>/matchlib_connections-master/include
<kit>/ac_types-master/include
<kit>/ac_simutils-master/include
<kit>/ac_math-master/include
<kit>/rapidjson-master/include
<kit>/Boost-Preprocessor-master/include
```

Compile the core's own files separately, with the same flags plus
`-DENABLE_AXI_PORT=1` (it switches on everything else the core needs; the core
sources do not compile without it), and the extra include paths `core/model` and
the spdlog headers. Your own files need neither:

```
core/src/cpu_handle.cpp
core/src/CPU.cpp  core/src/CPU_P64_6_Cycle.cpp  core/src/Instruction.cpp
core/src/MemoryInterface.cpp  core/src/Performance.cpp  core/src/Registers.cpp
```

Then link everything with SystemC and pthread.

### Ports

| Port | Type | Meaning |
|---|---|---|
| `clk` | `sc_in<bool>` | core clock; the pipeline advances one stage step per rising edge |
| `rst_bar` | `sc_in<bool>` | active-low reset of the AXI managers |
| `timer_irq`, `soft_irq`, `ext_irq` | `sc_in<bool>` | MTIP, MSIP and SEIP lines (from your CLINT/PLIC) |
| `axi_rd` | `axi4<AxiCfg>::read::manager<>` (`master<>` in older MatchLib) | AR / R |
| `axi_wr` | `axi4<AxiCfg>::write::manager<>` (`master<>`) | AW / W / B |

### `AxiCfg` requirements

- `dataWidth`: a power of two, 64 or more. A 16-byte cache line takes 2 beats
  at 64 bits, 1 beat at 128 bits and above.
- `useWriteStrobes = 1`: byte and half-word stores are single beats with strobes.
- `useBurst = 1` when a cache line is wider than the bus.
- Any `idWidth`. The core uses ID 0 for every transaction, so it relies on the
  AXI rule that responses with one ID return in order.
- The address must fit `addrWidth` (an out-of-range load or store is reported as
  an error, an out-of-range instruction fetch takes an access fault).
- A single read narrower than the bus sends the real address in AR, so a
  peripheral can tell which register is read, and the data comes back on the
  byte lanes of that address. With `useVariableBeatSize = 1` AR also carries the
  access size. Without it a slave cannot see the size.

### `CoreCfg` fields

| Field | Default | |
|---|---|---|
| `reset_pc` | 0x8000_0000 | first fetch address (the constructor can override it) |
| `reset_sp` | 0x9FFF_FFF8 (top of a 512 MB memory at 0x8000_0000, minus 8) | initial `sp`, as in the Cycle6 VP; crt0 normally sets its own. Set it yourself if your memory is somewhere else |
| `cacheable_regions` | empty, so the one range below is used | a list of `{from, to}` regions that may be cached, `to` is the last address. Everything outside them is uncached (one AXI transfer per access), so put peripherals there. Regions can overlap |
| `cacheable_base`, `cacheable_size` | 0x8000_0000, 1 GB (as in CVA6) | the single cacheable range used when `cacheable_regions` is empty |
| `aux_queue_depth` | 8 | write buffer entries (CVA6's `WtDcacheWbufDepth`) before a store waits |
| `write_buffer` | `WBUF_WT` | `WBUF_WT`: CVA6's `wt_dcache_wbuffer`, 64-bit entries (fits a 64-bit bus). `WBUF_HPD`: HPDcache's `hpdcache_wbuf` with entries one AXI beat wide, for wider buses. See "Write buffer" below |
| `wbuf_threshold` | 2 (as CVA6 configures HPDcache) | `WBUF_HPD` only: cycles an entry stays open after its last store. 0 sends at once |
| `arbiter_outstanding` | 4 | read requests the internal arbiter tracks; also the number of writes in flight without a B response |
| `icache_line_bits`, `icache_size_bytes`, `dcache_line_bits`, `dcache_size_bytes` | 128 bits, 16 KB, 128 bits, 32 KB | the cache geometry in bits and bytes. Lines are 128 to 2048 bits, a power of two; size / (ways x line bytes) must be a power of two. The ways (`icache_ways` 4, `dcache_ways` 8) are fixed. A line wider than the bus is refilled with one burst |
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
for B (up to `arbiter_outstanding` in flight, CVA6's `DCACHE_MAX_TX` = 4).

- **Caches hold data.** A fetch or load that hits reads the cache. A miss
  sends a line refill (INCR burst) and the instruction or load value comes from
  the returned line. The pipeline timing around a miss is the same as in the
  validated model: independent instructions keep going while the refill is out.
- **Stores** are write-through, no write-allocate, as in CVA6's write-through
  D$. A store to a line that is in the D$ also updates the line.
- **Write buffer** (`write_buffer = WBUF_WT`, the default), as CVA6's
  `wt_dcache_wbuffer`: committed stores go into
  `aux_queue_depth` entries of one 64-bit word each. A store to a word that is
  already in the buffer is merged into it; otherwise it takes a free entry, and
  waits if there is none. An entry is sent as soon as a write slot is free
  (round robin), so merging saves writes only while stores queue up. A store
  into a word that is already in flight is sent again after that write's B.
  Each write is one beat of an aligned 1, 2, 4 or 8 bytes with strobes; bytes
  of a word that do not form one such block go out as several writes (CVA6's
  `toSize64`). So no write is wider than 8 bytes on any bus width, as in CVA6.
- **Bus-wide write buffer** (`write_buffer = WBUF_HPD`), for buses wider than
  64 bits, where the default buffer leaves most of each beat unused. It follows
  HPDcache's `hpdcache_wbuf` (the other D$ CVA6 can use), with `wbufWords` set
  so an entry is one AXI beat. An entry is OPEN after its first store and takes
  every store to its beat; it is sent `wbuf_threshold` cycles after its last
  store (the timer restarts on each store), or earlier when a refill or single
  read touches it or an uncached store comes. While it waits for a write slot it
  still takes stores. Once sent it is not changed; a later store to the same
  beat takes a new entry. Each entry goes out as one beat with the strobes of
  the bytes written. At 64 bits this is CVA6's HPDcache write buffer.
- **Device registers are never merged.** Uncached writes, and writes to the
  regions given with `add_nonidempotent_region(from, to)`, are handled as
  CVA6's non-idempotent regions: one at a time and never merged, so every
  value reaches the device. CVA6's config has no such region; set one for any
  device that lies inside a cacheable region (the example platform does this
  for its `tohost`/HALTER page at 0x9000_0000).
- **Ordering.** A refill (I$ or D$) is not sent while a write to the same line
  is queued or waiting for its B response, so it never returns data older than
  a store the core already wrote; this also covers code the program writes.
  Blocking reads wait for all earlier writes.
- **Uncached accesses** (outside all cacheable regions) are single transfers.
  The regions apply to code and data, as in CVA6. Code from outside the
  regions is not cached: each instruction is read over AXI as the 8 bytes around
  it (two reads if a 32-bit instruction crosses an 8-byte boundary), and nothing
  is put in the I$. Such a read is only sent once the fetch is certain, never
  for a wrong path. The pipeline waits for that read; in CVA6 only the fetch side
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
  must be 1, a line wider than the bus needs `useBurst = 1`, and the cache
  geometry in `CoreCfg` must be valid.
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

## Newer timing rules (`VP_CVA6_TIMING=1`)

Set this environment variable to model CVA6's 32-bit fetch, its wait on a reused destination register and a
7-cycle D$ miss. It is off by default, so the results above stay as published. It is closer to the RTL on most
programs but worse on a few; the table is in `docs/BUGS.md` §B18.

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
- The ISA and the cache ways cannot be changed yet.
- Linux boot needs your CLINT, PLIC, UART and a device tree. It booted to a
  shell on 26 Nov 2026 (64-bit AXI, latency 1, IPC 0.602 against 0.615 for the
  TLM build) on a test platform that is not part of this repository.
