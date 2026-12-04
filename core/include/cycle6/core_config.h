// SPDX-License-Identifier: GPL-3.0-or-later
// Settings of the Cycle6 core. Derive your config from core_config_default.
#pragma once
#include <array>
#include <cstdint>

namespace cycle6 {

// An address range, `to` is the last address in it.
struct region {
  uint64_t from, to;
};

// The ways of the two caches, fixed in this model.
static constexpr unsigned ICACHE_WAYS = 4, DCACHE_WAYS = 8;

// Write buffer models, see core_config_default::write_buffer.
enum wbuf_kind { WBUF_WT, WBUF_HPD };

// Core settings. Derive from this and change what you need.
struct core_config_default {
  // First fetch address. The constructor argument overrides it.
  static constexpr uint64_t reset_pc = 0x80000000ULL;
  // Cacheable regions, normally the DRAM. Anything outside them is uncached
  // and goes out as single AXI transfers, so put peripherals there. Give a
  // list like this in your own config (to is the last address):
  //   static constexpr std::array<cycle6::region, 2> cacheable_regions = {{
  //       {0x80000000, 0x8FFFFFFF}, {0xA0000000, 0xA0FFFFFF}}};
  // The list is empty by default, then the one range below is used.
  static constexpr std::array<region, 0> cacheable_regions{};
  static constexpr uint64_t cacheable_base = 0x80000000ULL;
  static constexpr uint64_t cacheable_size = 0x40000000ULL; // 1 GB, as in CVA6
  // Start value of sp. Real CVA6 leaves it to crt0. The Cycle6 VP puts it at
  // the top of its RAM and this does the same. 0 leaves sp at 0.
  static constexpr uint64_t reset_sp = 0x9FFFFFF8ULL; // top of a 512 MB memory, minus 8
  // Cache sizes. Change them in your own config, no rebuild of the core
  // library is needed. The default is CVA6: I$ 16 KB, D$ 32 KB, 128 bit
  // lines. Lines are 128 to 2048 bits, a power of two. The ways are fixed, and
  // size / (ways x line bytes), the number of sets, must be a power of two.
  static constexpr unsigned icache_line_bits = 128;
  static constexpr unsigned icache_size_bytes = 16384;
  static constexpr unsigned icache_ways = ICACHE_WAYS;
  static constexpr unsigned dcache_line_bits = 128;
  static constexpr unsigned dcache_size_bytes = 32768;
  static constexpr unsigned dcache_ways = DCACHE_WAYS;
  // The ISA is fixed: RV64IMAFDC, M/S/U, Sv39.
  // Write buffer entries (as CVA6's WtDcacheWbufDepth), and single reads
  // that can wait in the AUX queue.
  static constexpr unsigned aux_queue_depth = 8;
  // Write buffer model.
  //   WBUF_WT:  CVA6's wt_dcache_wbuffer. Entries are 64-bit words, sent as
  //             soon as a write slot is free. Fits a 64-bit AXI bus.
  //   WBUF_HPD: HPDcache's hpdcache_wbuf with entries one AXI beat wide.
  //             An entry stays open for wbuf_threshold cycles after its last
  //             store, so stores to the same beat merge and go out as one
  //             write. A read of its line, or an uncached store, sends it
  //             earlier.
  static constexpr wbuf_kind write_buffer = WBUF_WT;
  // WBUF_HPD only: cycles an entry stays open after its last store. CVA6
  // configures its HPDcache with 2. 0 sends at once.
  static constexpr unsigned wbuf_threshold = 2;
  // Reads the arbiter keeps track of, and writes in flight without a B
  // response.
  static constexpr int arbiter_outstanding = 4;
  static constexpr bool debug = false;
};

} // namespace cycle6
