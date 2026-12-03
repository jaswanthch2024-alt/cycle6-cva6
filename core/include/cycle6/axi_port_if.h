// SPDX-License-Identifier: GPL-3.0-or-later
// What the pipeline needs from its AXI port (AXI port build only). The real
// implementation is in cycle6/cycle6_cva6.h.
//
// All instruction and data traffic goes over AXI, there is no TLM path to
// memory. The pipeline asks, polls and acknowledges like in the CYCLE6_AXI
// build, but the answers now carry data.
//
//   ICACHE, DCACHE  line refills. line() gives the bytes once done().
//   AUX             writes (stores, FP stores, atomics, page table updates)
//                   and the single reads (uncached, atomics, page table walk).
//
// Ordering: a refill waits while a write to the same line is still in flight,
// so it can never return older data than a store already sent. AUX reads wait
// for all earlier writes. Everything uses AXI ID 0, so the interconnect has
// to keep requests in order.
//
// This is a plain class, not a template, so the pipeline code does not depend
// on the AXI config.
#pragma once
#include <cstdint>

namespace riscv_axi {

class AxiPortIf {
public:
  enum Master { ICACHE = 0, DCACHE = 1, AUX = 2, NUM_MASTERS = 3 };
  // Old name, so the pipeline code is the same in both AXI builds.
  static constexpr int STORE = AUX;

  // Largest cache line: 256 bytes = 2048 bits.
  static constexpr int MAX_LINE_BYTES = 256;

  virtual ~AxiPortIf() = default;

  // Line refills (ICACHE and DCACHE).
  // addr can be anywhere in the line, it is aligned here. A new request
  // replaces one that was not acknowledged. is_write and wdata are only there
  // to match the timing build and are ignored.
  virtual void request(int m, uint64_t addr, bool is_write = false, uint64_t wdata = 0) = 0;
  virtual void set_pending_wdata(int /*m*/, uint64_t /*wdata*/) {}
  virtual bool done(int m) const = 0;
  virtual const uint8_t *line(int m) const = 0;   // only valid after done(m)
  virtual bool error(int m) const = 0;            // a beat came back with an error
  virtual uint64_t line_addr(int m) const = 0;    // line aligned address
  virtual void ack(int m) = 0;                    // finish or cancel the request
  virtual bool busy(int m) const = 0;             // requested, not acknowledged yet
  virtual unsigned line_bytes(int m) const = 0;
  // Only for the timing build, always 0 here.
  virtual uint64_t data(int /*m*/) const { return 0; }

  // True if addr fits the AXI address width.
  virtual bool addr_fits(uint64_t addr) const = 0;

  // AUX queue.
  // Put a write of 1, 2, 4 or 8 aligned bytes into the write buffer (stores
  // to the same 64-bit word are merged, as in CVA6). An uncached write is
  // never merged and waits until the previous uncached write is done (CVA6's
  // non-idempotent handling), so device registers see every write. Returns
  // false when it cannot be taken yet, then try again next cycle.
  virtual bool post_write(uint64_t addr, uint64_t value, int size, bool uncached) = 0;
  // Queue a read of 1, 2, 4 or 8 aligned bytes, or of a whole D$ line when
  // size is -1 (addr must be line aligned). It runs after earlier writes.
  // Returns false when the queue is full.
  virtual bool post_read(uint64_t addr, int size) = 0;
  virtual bool read_done() const = 0;
  virtual uint64_t read_value() const = 0;         // for sizes 1 to 8, zero extended
  virtual const uint8_t *read_line() const = 0;    // for size -1
  virtual bool read_error() const = 0;
  virtual void read_ack() = 0;
  // Nothing queued or running in AUX.
  virtual bool aux_idle() const = 0;
};

} // namespace riscv_axi
