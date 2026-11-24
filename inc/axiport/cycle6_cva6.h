// SPDX-License-Identifier: GPL-3.0-or-later
// The Cycle6 (CVA6) core as one SystemC module with a matchlib AXI4 port.
// Only for the CYCLE6_AXIPORT build.
//
//   cycle6::cycle6_cva6<my_core_config, my_axi_config> core("core");
//   core.clk(clk);  core.rst_bar(rst_bar);
//   core.timer_irq(t);  core.soft_irq(s);  core.ext_irq(e);
//   core.axi_rd(read_chan);   // axi::axi4<my_axi_config>::read::chan<>
//   core.axi_wr(write_chan);  // axi::axi4<my_axi_config>::write::chan<>
//
// Memory and peripherals are outside, behind the AXI port. The core has no
// TLM path to memory. The TLM sockets it inherits are bound to a trap that
// reports an error if anything uses them.
//
// Inside there are three AXI requesters: I$ refills, D$ refills and a helper
// (AUX) for writes and single reads. The reads of all three go through
// matchlib's AxiArbiter to the core's read port. AUX is the only writer, so
// it drives the write port directly. Every transaction uses ID 0.
//
// The pipeline timing is the RTL validated one. The memory side depends on
// your interconnect and memory and has not been checked against the RTL.
#pragma once
#ifndef SC_INCLUDE_DYNAMIC_PROCESSES
#define SC_INCLUDE_DYNAMIC_PROCESSES
#endif
#include <systemc.h>
#include <nvhls_assert.h>
#include <axi/axi4.h>
#include <axi/AxiArbiter.h>
#include "tlm_utils/simple_initiator_socket.h"
#include "tlm_utils/simple_target_socket.h"
#include "spdlog/spdlog.h"
#include "spdlog/sinks/stdout_sinks.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <deque>

#include "CPU_P64_6_Cycle.h"
#include "axi/AxiPortIf.h"

namespace cycle6 {

// An address range, `to` is the last address in it.
struct region {
  uint64_t from, to;
};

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
  // Cache geometry is set when building the core, with the CMake options
  // VP_ICACHE_LINE_BITS, VP_ICACHE_SIZE_BYTES, VP_DCACHE_LINE_BITS and
  // VP_DCACHE_SIZE_BYTES. The default is CVA6: I$ 16 KB 4 ways, D$ 32 KB
  // 8 ways, 128 bit lines. These fields must say the same as the build,
  // otherwise it does not compile. The ways are fixed.
  static constexpr unsigned icache_line_bits = VP_ICACHE_LINE_BYTES * 8;
  static constexpr unsigned icache_size_bytes = VP_ICACHE_SETS * 4 * VP_ICACHE_LINE_BYTES;
  static constexpr unsigned icache_ways = 4;
  static constexpr unsigned dcache_line_bits = VP_DCACHE_LINE_BYTES * 8;
  static constexpr unsigned dcache_size_bytes = VP_DCACHE_SETS * 8 * VP_DCACHE_LINE_BYTES;
  static constexpr unsigned dcache_ways = 8;
  // The ISA is fixed: RV64IMAFDC, M/S/U, Sv39.
  // How many writes and reads can wait in the AUX queue.
  static constexpr unsigned aux_queue_depth = 8;
  // Reads the arbiter keeps track of, and writes in flight without a B
  // response.
  static constexpr int arbiter_outstanding = 4;
  static constexpr bool debug = false;
};

template <typename CoreCfg, typename AxiCfg>
class cycle6_cva6 : public sc_core::sc_module, public riscv_axi::AxiPortIf {
  typedef axi::axi4<AxiCfg> axi_;
  typedef typename axi_::AddrPayload AddrPayload;
  typedef typename axi_::ReadPayload ReadPayload;
  typedef typename axi_::WritePayload WritePayload;
  typedef typename axi_::WRespPayload WRespPayload;
  typedef riscv_tlm::CPURV64P6_Cycle Core;

  static constexpr unsigned BUS_BYTES = AxiCfg::dataWidth / 8;
  static constexpr unsigned ILB = Core::ICACHE_LINE_BYTES;
  static constexpr unsigned DLB = Core::DCACHE_LINE_BYTES;

  static_assert(CoreCfg::icache_ways == Core::ICACHE_WAYS &&
                    CoreCfg::icache_line_bits == Core::ICACHE_LINE_BYTES * 8 &&
                    CoreCfg::icache_size_bytes == Core::ICACHE_SETS * Core::ICACHE_WAYS * Core::ICACHE_LINE_BYTES,
                "I$ config does not match the build (VP_ICACHE_LINE_BITS, VP_ICACHE_SIZE_BYTES, 4 ways)");
  static_assert(CoreCfg::dcache_ways == Core::DCACHE_WAYS &&
                    CoreCfg::dcache_line_bits == Core::DCACHE_LINE_BYTES * 8 &&
                    CoreCfg::dcache_size_bytes == Core::DCACHE_SETS * Core::DCACHE_WAYS * Core::DCACHE_LINE_BYTES,
                "D$ config does not match the build (VP_DCACHE_LINE_BITS, VP_DCACHE_SIZE_BYTES, 8 ways)");
  static_assert(AxiCfg::dataWidth >= 64 && (AxiCfg::dataWidth & (AxiCfg::dataWidth - 1)) == 0,
                "AXI data width must be a power of two, at least 64 bits");
  static_assert(AxiCfg::useWriteStrobes != 0, "byte and half-word stores need write strobes");
  static_assert(AxiCfg::useWriteResponses != 0,
                "the core retires writes on their B response; useWriteResponses must be 1 (otherwise it would hang)");
  static_assert(AxiCfg::useLast != 0, "matchlib's AxiArbiter needs the R/W last flag; useLast must be 1");
  static_assert(AxiCfg::useBurst != 0 || (ILB <= BUS_BYTES && DLB <= BUS_BYTES),
                "a cache line wider than the bus needs bursts (useBurst = 1)");
  static_assert(DLB <= riscv_axi::AxiPortIf::MAX_LINE_BYTES && ILB <= riscv_axi::AxiPortIf::MAX_LINE_BYTES,
                "line too large");

 public:
  sc_in<bool> clk;
  sc_in<bool> rst_bar;   // active low, resets the AXI side only
  sc_in<bool> timer_irq; // MTIP
  sc_in<bool> soft_irq;  // MSIP
  sc_in<bool> ext_irq;   // SEIP, from a PLIC

 private:
  AxiArbiter<AxiCfg, NUM_MASTERS, CoreCfg::arbiter_outstanding> arbiter_;
  // Only AUX writes, so writes need no arbiter. AUX drives the write port.
  typename axi_::write::template manager<> aux_wr_;

 public:
  // The AXI port. Bind it to an axi4<AxiCfg> read and write channel.
  typename axi_::read::template manager<> &axi_rd;
  typename axi_::write::template manager<> &axi_wr;

  SC_HAS_PROCESS(cycle6_cva6);

  explicit cycle6_cva6(sc_module_name nm, uint64_t reset_pc = CoreCfg::reset_pc)
      : sc_module(nm), clk("clk"), rst_bar("rst_bar"), timer_irq("timer_irq"),
        soft_irq("soft_irq"), ext_irq("ext_irq"), arbiter_("arbiter"), aux_wr_("aux_wr"),
        axi_rd(arbiter_.axi_rd_s), axi_wr(aux_wr_), trap_("tlm_trap"),
        idle_wch_("idle_wch"), idle_wsub_("idle_wsub") {
    if (!spdlog::get("my_logger")) { // the CPU code logs with this name
      auto lg = spdlog::stderr_logger_mt("my_logger");
      lg->set_level(spdlog::level::warn);
      lg->set_pattern("[cycle6] %v");
    }
    cpu_ = new Core("cpu", reset_pc, CoreCfg::debug);
    cpu_->register_bank->setValue(riscv_tlm::Registers<uint64_t>::sp, CoreCfg::reset_sp);
    cpu_->attach_axi_port(this, &clk, sc_time(10, SC_NS));
    if (CoreCfg::cacheable_regions.size() == 0)
      cpu_->add_cacheable_region(CoreCfg::cacheable_base, CoreCfg::cacheable_base + CoreCfg::cacheable_size - 1);
    else
      for (const region &r : CoreCfg::cacheable_regions) cpu_->add_cacheable_region(r.from, r.to);
    cpu_->timer_irq_in(timer_irq);
    cpu_->msip_irq_in(soft_irq);
    cpu_->ext_irq_in(ext_irq);
    cpu_->instr_bus.bind(trap_.instr_t);
    cpu_->mem_intf->data_bus.bind(trap_.data_t);
    trap_.irq_i.bind(cpu_->irq_line_socket);

    arbiter_.clk(clk);
    arbiter_.reset_bar(rst_bar);
    for (int i = 0; i < NUM_MASTERS; i++) {
      rch_[i] = new typename axi_::read::template chan<>(sc_gen_unique_name("rch"));
      wch_[i] = new typename axi_::write::template chan<>(sc_gen_unique_name("wch"));
      mrd_[i] = new typename axi_::read::template manager<>(sc_gen_unique_name("mrd"));
      mwr_[i] = new typename axi_::write::template manager<>(sc_gen_unique_name("mwr"));
      (*mrd_[i])(*rch_[i]);
      (*mwr_[i])(*wch_[i]);
      arbiter_.axi_rd_m_ar[i](rch_[i]->ar);
      arbiter_.axi_rd_m_r[i](rch_[i]->r);
      arbiter_.axi_wr_m_aw[i](wch_[i]->aw);
      arbiter_.axi_wr_m_w[i](wch_[i]->w);
      arbiter_.axi_wr_m_b[i](wch_[i]->b);
    }
    // The arbiter's write side is not used, so end it here.
    arbiter_.axi_wr_s(idle_wch_);
    idle_wsub_(idle_wch_);
    lines_[ICACHE].lb = ILB;
    lines_[DCACHE].lb = DLB;

    SC_THREAD(icache_thread);
    sensitive << clk.pos();
    async_reset_signal_is(rst_bar, false);
    SC_THREAD(dcache_thread);
    sensitive << clk.pos();
    async_reset_signal_is(rst_bar, false);
    SC_THREAD(aux_thread);
    sensitive << clk.pos();
    async_reset_signal_is(rst_bar, false);
    SC_THREAD(idle_thread);
    sensitive << clk.pos();
    async_reset_signal_is(rst_bar, false);
  }

  // The pipeline model, for example cpu().printStats().
  Core &cpu() { return *cpu_; }
  // Change the cacheable regions before the simulation starts, for example
  // if your platform builds its memory map at run time. The config regions
  // stay, call clear_cacheable_regions() first to replace them.
  void add_cacheable_region(uint64_t from, uint64_t to) { cpu_->add_cacheable_region(from, to); }
  void clear_cacheable_regions() { cpu_->clear_cacheable_regions(); }
  // Make [base, base+size) uncached inside the cacheable regions, for a
  // mailbox that something else writes. The caches are not coherent.
  void set_uncached_window(uint64_t base, uint64_t size) { cpu_->set_uncached_window(base, size); }
  // Cycles a refill waited for an earlier write to the same line.
  uint64_t refill_wait_cycles() const { return refill_wait_cycles_; }

  // AxiPortIf: line refills
  void request(int m, uint64_t addr, bool, uint64_t) override {
    auto &l = lines_[m];
    l.seq++;
    l.addr = addr & ~static_cast<uint64_t>(l.lb - 1);
    l.req = true;
    l.resp = false;
  }
  bool done(int m) const override {
    const auto &l = lines_[m];
    return l.req && l.resp && l.resp_seq == l.seq;
  }
  const uint8_t *line(int m) const override { return lines_[m].data; }
  bool error(int m) const override { return lines_[m].err; }
  uint64_t line_addr(int m) const override { return lines_[m].addr; }
  void ack(int m) override {
    lines_[m].req = false;
    lines_[m].resp = false;
  }
  bool busy(int m) const override { return lines_[m].req; }
  unsigned line_bytes(int m) const override { return lines_[m].lb; }

  // AxiPortIf: AUX queue
  bool post_write(uint64_t addr, uint64_t value, int size) override {
    if (aux_q_.size() >= CoreCfg::aux_queue_depth) return false;
    aux_q_.push_back({AuxOp::WRITE, addr, value, size});
    return true;
  }
  bool post_read(uint64_t addr, int size) override {
    if (rd_pending_ || aux_q_.size() >= CoreCfg::aux_queue_depth) return false;
    aux_q_.push_back({size < 0 ? AuxOp::READ_LINE : AuxOp::READ, addr, 0, size});
    rd_pending_ = true;
    rd_done_ = false;
    return true;
  }
  bool read_done() const override { return rd_done_; }
  uint64_t read_value() const override { return rd_value_; }
  const uint8_t *read_line() const override { return rd_line_; }
  bool read_error() const override { return rd_err_; }
  void read_ack() override {
    rd_pending_ = false;
    rd_done_ = false;
  }
  bool aux_idle() const override { return aux_q_.empty() && !aux_busy_ && writes_out_ == 0; }

 private:
  // The CPU has TLM sockets that must be bound to something. Any access
  // through them is a bug here and gets reported.
  struct TlmTrap : sc_module {
    tlm_utils::simple_target_socket<TlmTrap> instr_t, data_t;
    tlm_utils::simple_initiator_socket<TlmTrap> irq_i;
    explicit TlmTrap(sc_module_name n) : sc_module(n), instr_t("instr_t"), data_t("data_t"), irq_i("irq_i") {
      instr_t.register_b_transport(this, &TlmTrap::bt);
      data_t.register_b_transport(this, &TlmTrap::bt);
    }
    void bt(tlm::tlm_generic_payload &t, sc_time &) {
      SC_REPORT_ERROR("cycle6_cva6", ("unexpected TLM access at 0x" + std::to_string(t.get_address()) +
                                      ": in the AXI-port build all traffic must use AXI").c_str());
      t.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
    }
  };

  struct LineState {
    bool req = false, resp = false, err = false;
    uint32_t seq = 0, resp_seq = 0;
    uint64_t addr = 0;
    unsigned lb = 16;
    uint8_t data[MAX_LINE_BYTES] = {};
  };
  struct AuxOp {
    enum Kind { WRITE, READ, READ_LINE } kind;
    uint64_t addr;
    uint64_t value;
    int size;
  };

  Core *cpu_ = nullptr;
  TlmTrap trap_;
  typename axi_::write::template chan<> idle_wch_;
  typename axi_::write::template subordinate<> idle_wsub_;
  typename axi_::read::template chan<> *rch_[NUM_MASTERS];
  typename axi_::write::template chan<> *wch_[NUM_MASTERS];
  typename axi_::read::template manager<> *mrd_[NUM_MASTERS];
  typename axi_::write::template manager<> *mwr_[NUM_MASTERS];
  LineState lines_[2];
  std::deque<AuxOp> aux_q_;
  bool aux_busy_ = false;
  unsigned writes_out_ = 0; // writes still waiting for B
  std::deque<uint64_t> sent_addr_; // their addresses, oldest first
  std::deque<AddrPayload> aw_q_;    // AW and W not taken by the port yet
  std::deque<WritePayload> w_q_;

  bool write_pending_to(uint64_t line, unsigned lb) const {
    const uint64_t mask = ~static_cast<uint64_t>(lb - 1);
    for (uint64_t a : sent_addr_)
      if ((a & mask) == line) return true;
    for (const auto &op : aux_q_)
      if (op.kind == AuxOp::WRITE && (op.addr & mask) == line) return true;
    return false;
  }
  uint64_t refill_wait_cycles_ = 0;
  bool rd_pending_ = false, rd_done_ = false, rd_err_ = false;
  uint64_t rd_value_ = 0;
  uint8_t rd_line_[MAX_LINE_BYTES] = {};

  static unsigned log2u(unsigned v) {
    unsigned r = 0;
    while ((1u << r) < v) r++;
    return r;
  }

  void check_addr(uint64_t a) {
    if (AxiCfg::addrWidth < 64 && (a >> AxiCfg::addrWidth) != 0)
      SC_REPORT_ERROR("cycle6_cva6", "address does not fit the AXI address width");
  }

  // Read nbytes at addr into buf. A block wider than the bus is one burst.
  // A smaller one is one beat and the bytes are taken from their lanes.
  bool read_block(int m, uint64_t addr, unsigned nbytes, uint8_t *buf) {
    check_addr(addr);
    const unsigned beats = nbytes >= BUS_BYTES ? nbytes / BUS_BYTES : 1;
    const uint64_t base = nbytes >= BUS_BYTES ? addr : (addr & ~static_cast<uint64_t>(BUS_BYTES - 1));
    const unsigned lane0 = static_cast<unsigned>(addr - base);
    AddrPayload ar;
    ar.id = 0;
    ar.addr = base;
    if (axi_::ALEN_WIDTH > 0) ar.len = beats - 1;
    if (axi_::ASIZE_WIDTH > 0) ar.size = log2u(BUS_BYTES);
    if (axi_::BURST_WIDTH > 0) ar.burst = axi::AXI4_Encoding::AXBURST::INCR;
    mrd_[m]->ar.Push(ar);
    bool err = false;
    for (unsigned b = 0; b < beats; b++) {
      ReadPayload r = mrd_[m]->r.Pop();
      if (r.resp != axi::AXI4_Encoding::XRESP::OKAY) err = true;
      for (unsigned i = 0; i < BUS_BYTES; i++) {
        uint8_t byte = static_cast<uint8_t>(r.data.template slc<8>(8 * i).to_uint());
        if (nbytes >= BUS_BYTES)
          buf[b * BUS_BYTES + i] = byte;
        else if (i >= lane0 && i < lane0 + nbytes)
          buf[i - lane0] = byte;
      }
    }
    return err;
  }

  // Prepare one single beat write (AW and W with strobes). aux_thread() sends
  // AW and W without waiting for B, so writes stream. collect_b() takes the
  // B responses.
  void send_write(int m, uint64_t addr, uint64_t value, int size) {
    (void)m;
    check_addr(addr);
    writes_out_++;
    sent_addr_.push_back(addr);
    const uint64_t base = addr & ~static_cast<uint64_t>(BUS_BYTES - 1);
    const unsigned lane = static_cast<unsigned>(addr - base);
    AddrPayload aw;
    aw.id = 0;
    aw.addr = base;
    if (axi_::ALEN_WIDTH > 0) aw.len = 0;
    if (axi_::ASIZE_WIDTH > 0) aw.size = log2u(BUS_BYTES);
    if (axi_::BURST_WIDTH > 0) aw.burst = axi::AXI4_Encoding::AXBURST::INCR;
    WritePayload w;
    w.data = 0;
    w.wstrb = 0;
    for (int i = 0; i < size; i++) {
      w.data.set_slc(8 * (lane + i), NVUINTW(8)(static_cast<unsigned>((value >> (8 * i)) & 0xFF)));
      w.wstrb[lane + i] = 1;
    }
    if (axi_::LAST_WIDTH > 0) w.last = 1;
    aw_q_.push_back(aw);
    w_q_.push_back(w);
  }

  void push_writes(int m) {
    (void)m;
    if (!aw_q_.empty() && aux_wr_.aw.PushNB(aw_q_.front())) aw_q_.pop_front();
    if (!w_q_.empty() && aux_wr_.w.PushNB(w_q_.front())) w_q_.pop_front();
  }

  void collect_b(int m) {
    WRespPayload b;
    (void)m;
    while (writes_out_ > 0 && aux_wr_.b.PopNB(b)) {
      writes_out_--;
      sent_addr_.pop_front();
      if (b.resp != axi::AXI4_Encoding::XRESP::OKAY)
        SC_REPORT_WARNING("cycle6_cva6", "AXI write got an error response");
    }
  }

  void line_loop(int m) {
    mrd_[m]->reset();
    mwr_[m]->reset();
    auto &l = lines_[m];
    uint32_t served = 0;
    wait();
    while (true) {
      wait();
      if (!l.req || l.seq == served) continue;
      // Wait while a write to the same line is in flight. AXI does not order
      // reads against writes. This also covers code the program wrote.
      if (write_pending_to(l.addr, l.lb)) {
        refill_wait_cycles_++;
        continue;
      }
      const uint32_t seq = l.seq;
      const uint64_t a = l.addr;
      served = seq;
      uint8_t buf[MAX_LINE_BYTES];
      bool err = read_block(m, a, l.lb, buf);
      if (l.req && l.seq == seq) { // not cancelled in the meantime
        std::memcpy(l.data, buf, l.lb);
        l.err = err;
        l.resp_seq = seq;
        l.resp = true;
      }
    }
  }
  void icache_thread() { line_loop(ICACHE); }
  void dcache_thread() { line_loop(DCACHE); }

  // AUX: writes go out back to back, up to arbiter_outstanding without a B
  // response. A read waits until all earlier writes are answered, so it sees
  // them.
  void idle_thread() {
    idle_wsub_.reset();
    while (true) wait();
  }

  void aux_thread() {
    mrd_[AUX]->reset();
    mwr_[AUX]->reset();
    aux_wr_.reset();
    wait();
    while (true) {
      wait();
      collect_b(AUX);
      if (!aux_q_.empty() && aux_q_.front().kind == AuxOp::WRITE &&
          writes_out_ < static_cast<unsigned>(CoreCfg::arbiter_outstanding)) {
        const AuxOp op = aux_q_.front();
        aux_q_.pop_front();
        send_write(AUX, op.addr, op.value, op.size);
      }
      push_writes(AUX); // one AW and one W per cycle at most
      if (aux_q_.empty() || aux_q_.front().kind == AuxOp::WRITE) continue;
      const AuxOp op = aux_q_.front();
      if (writes_out_ > 0) continue; // the read has to see the earlier writes
      aux_q_.pop_front();
      aux_busy_ = true;
      if (op.kind == AuxOp::READ) {
        uint8_t b[8] = {};
        rd_err_ = read_block(AUX, op.addr, static_cast<unsigned>(op.size), b);
        uint64_t v = 0;
        for (int i = 0; i < op.size; i++) v |= static_cast<uint64_t>(b[i]) << (8 * i);
        rd_value_ = v;
      } else {
        rd_err_ = read_block(AUX, op.addr, DLB, rd_line_);
      }
      rd_done_ = true;
      aux_busy_ = false;
    }
  }
};

} // namespace cycle6
