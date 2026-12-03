// SPDX-License-Identifier: GPL-3.0-or-later
// CpuHandle on top of the pipeline model.
#ifndef ENABLE_AXI_PORT
#error "Compile the core sources (core/src/*.cpp) with -DENABLE_AXI_PORT=1"
#endif
#include "cycle6/cpu_handle.h"

#include <cstdio>
#include <string>

#include "CPU_P64_6_Cycle.h"
#include "Performance.h"
#include "spdlog/spdlog.h"
#include "spdlog/sinks/stdout_sinks.h"
#include "tlm_utils/simple_initiator_socket.h"
#include "tlm_utils/simple_target_socket.h"

namespace cycle6 {
namespace {

// The CPU has TLM sockets that must be bound to something. Any access through
// them is a bug here and gets reported.
struct TlmTrap : sc_core::sc_module {
  tlm_utils::simple_target_socket<TlmTrap> instr_t, data_t;
  tlm_utils::simple_initiator_socket<TlmTrap> irq_i;
  explicit TlmTrap(sc_core::sc_module_name n) : sc_module(n), instr_t("instr_t"), data_t("data_t"), irq_i("irq_i") {
    instr_t.register_b_transport(this, &TlmTrap::bt);
    data_t.register_b_transport(this, &TlmTrap::bt);
  }
  void bt(tlm::tlm_generic_payload &t, sc_core::sc_time &) {
    SC_REPORT_ERROR("cycle6_cva6", ("unexpected TLM access at 0x" + std::to_string(t.get_address()) +
                                    ": in the AXI-port build all traffic must use AXI").c_str());
    t.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
  }
};

class CpuImpl : public CpuHandle {
public:
  CpuImpl(const char *name, uint64_t reset_pc, bool debug) : cpu_(name, reset_pc, debug), trap_("tlm_trap") {
    cpu_.instr_bus.bind(trap_.instr_t);
    cpu_.mem_intf->data_bus.bind(trap_.data_t);
    trap_.irq_i.bind(cpu_.irq_line_socket);
  }
  void set_cache_geometry(unsigned isize, unsigned iline, unsigned dsize, unsigned dline) override {
    cpu_.set_cache_geometry(isize, iline, dsize, dline);
  }
  void set_register(unsigned reg, uint64_t value) override { cpu_.register_bank->setValue(reg, value); }
  void attach_axi_port(riscv_axi::AxiPortIf *port, sc_core::sc_in<bool> *clk, const sc_core::sc_time &period) override {
    cpu_.attach_axi_port(port, clk, period);
  }
  void connect_irqs(sc_core::sc_in<bool> &timer, sc_core::sc_in<bool> &soft, sc_core::sc_in<bool> &ext) override {
    cpu_.timer_irq_in(timer);
    cpu_.msip_irq_in(soft);
    cpu_.ext_irq_in(ext);
  }
  void add_cacheable_region(uint64_t from, uint64_t to) override { cpu_.add_cacheable_region(from, to); }
  void clear_cacheable_regions() override { cpu_.clear_cacheable_regions(); }
  void set_uncached_window(uint64_t base, uint64_t size) override { cpu_.set_uncached_window(base, size); }
  void add_nonidempotent_region(uint64_t from, uint64_t to) override { cpu_.add_nonidempotent_region(from, to); }
  void set_wfi_hook(std::function<void()> hook) override { cpu_.wfi_hook = std::move(hook); }
  uint64_t cycles() const override { return cpu_.getStats().cycles; }
  uint64_t instructions() const override { return Performance::getInstance()->getInstructions(); }
  void printStats() const override { cpu_.printStats(); }
  void print_recent_stores(unsigned count) const override {
    const size_t n = riscv_tlm::CPURV64P6_Cycle::RECENT_STORE_LOG_SIZE;
    const size_t have = cpu_.recent_store_idx;
    size_t k = count < have ? count : have;
    if (k > n) k = n;
    for (size_t i = have - k; i < have; i++) {
      const auto &r = cpu_.recent_stores[i % n];
      std::printf("  store pa=0x%llx data=0x%llx size=%d pc=0x%llx cycle=%llu\n", (unsigned long long)r.pa,
                  (unsigned long long)r.data, r.size, (unsigned long long)r.pc, (unsigned long long)r.cycle);
    }
  }

private:
  riscv_tlm::CPURV64P6_Cycle cpu_;
  TlmTrap trap_;
};

} // namespace

CpuHandle *CpuHandle::create(const char *name, uint64_t reset_pc, bool debug) {
  if (!spdlog::get("my_logger")) { // the CPU code logs with this name
    auto lg = spdlog::stderr_logger_mt("my_logger");
    lg->set_level(spdlog::level::warn);
    lg->set_pattern("[cycle6] %v");
  }
  return new CpuImpl(name, reset_pc, debug);
}

} // namespace cycle6
