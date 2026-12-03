// SPDX-License-Identifier: GPL-3.0-or-later
// What the wrapper and a platform can do with the pipeline model, without
// seeing its internal headers. Implemented in core/src/cpu_handle.cpp.
#pragma once
#include <cstdint>
#include <functional>
#include <systemc>

#include "cycle6/axi_port_if.h"

namespace cycle6 {

class CpuHandle {
public:
  // Creates the CPU. Call it in the constructor of the module that owns it.
  static CpuHandle *create(const char *name, uint64_t reset_pc, bool debug);
  virtual ~CpuHandle() = default;

  // Setup, before the simulation starts. Cache sizes and lines are in bytes.
  virtual void set_cache_geometry(unsigned isize, unsigned iline, unsigned dsize, unsigned dline) = 0;
  virtual void set_register(unsigned reg, uint64_t value) = 0; // reg is 0 to 31
  virtual void attach_axi_port(riscv_axi::AxiPortIf *port, sc_core::sc_in<bool> *clk,
                               const sc_core::sc_time &period) = 0;
  virtual void connect_irqs(sc_core::sc_in<bool> &timer, sc_core::sc_in<bool> &soft,
                            sc_core::sc_in<bool> &ext) = 0;
  // Cacheable regions, `to` is the last address.
  virtual void add_cacheable_region(uint64_t from, uint64_t to) = 0;
  virtual void clear_cacheable_regions() = 0;
  virtual void set_uncached_window(uint64_t base, uint64_t size) = 0;
  // Non-idempotent regions (devices), `to` is the last address. Writes there
  // are never merged in the write buffer.
  virtual void add_nonidempotent_region(uint64_t from, uint64_t to) = 0;
  // Called when the core waits in WFI, before it sleeps. A timer model can use
  // it to jump to its next interrupt. Optional.
  virtual void set_wfi_hook(std::function<void()> hook) = 0;

  // Results.
  virtual uint64_t cycles() const = 0;
  virtual uint64_t instructions() const = 0;
  virtual void printStats() const = 0;
  virtual void print_recent_stores(unsigned count) const = 0;
};

} // namespace cycle6
