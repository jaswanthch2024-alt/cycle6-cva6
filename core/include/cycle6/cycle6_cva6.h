// SPDX-License-Identifier: GPL-3.0-or-later
// The Cycle6 (CVA6) core as one SystemC module with a matchlib AXI4 port.
//
//   cycle6::cycle6_cva6<my_core_config, my_axi_config> core("core");
//   core.clk(clk);  core.rst_bar(rst_bar);
//   core.timer_irq(t);  core.soft_irq(s);  core.ext_irq(e);
//   core.axi_rd(read_chan);   // axi::axi4<my_axi_config>::read::chan<>
//   core.axi_wr(write_chan);  // axi::axi4<my_axi_config>::write::chan<>
//
// Memory and peripherals are outside, behind the AXI port. The core has no
// TLM path to memory.
//
// This header only needs SystemC, matchlib and the other cycle6/ headers. The
// pipeline model is compiled into the cycle6_core library.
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

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>

#include "cycle6/axi_names.h"
#include "cycle6/axi_port_if.h"
#include "cycle6/core_config.h"
#include "cycle6/cpu_handle.h"

namespace cycle6 {

template <typename CoreCfg, typename AxiCfg>
class cycle6_cva6 : public sc_core::sc_module, public riscv_axi::AxiPortIf {
  typedef axi::axi4<AxiCfg> axi_;
  typedef typename axi_::AddrPayload AddrPayload;
  typedef typename axi_::ReadPayload ReadPayload;
  typedef typename axi_::WritePayload WritePayload;
  typedef typename axi_::WRespPayload WRespPayload;

  static constexpr unsigned BUS_BYTES = AxiCfg::dataWidth / 8;
  static constexpr unsigned ILB = CoreCfg::icache_line_bits / 8;
  static constexpr unsigned DLB = CoreCfg::dcache_line_bits / 8;

  static constexpr bool pow2(unsigned v) { return v != 0 && (v & (v - 1)) == 0; }
  static constexpr bool good_cache(unsigned size, unsigned line_bits, unsigned ways) {
    return line_bits >= 128 && line_bits <= 2048 && pow2(line_bits) && size % (ways * (line_bits / 8)) == 0 &&
           pow2(size / (ways * (line_bits / 8)));
  }
  static_assert(CoreCfg::icache_ways == ICACHE_WAYS && CoreCfg::dcache_ways == DCACHE_WAYS,
                "the ways are fixed: I$ 4, D$ 8");
  static_assert(good_cache(CoreCfg::icache_size_bytes, CoreCfg::icache_line_bits, ICACHE_WAYS),
                "bad I$ config: line 128 to 2048 bits, line and number of sets powers of two");
  static_assert(good_cache(CoreCfg::dcache_size_bytes, CoreCfg::dcache_line_bits, DCACHE_WAYS),
                "bad D$ config: line 128 to 2048 bits, line and number of sets powers of two");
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
  typename axi_names<typename axi_::write>::manager aux_wr_;

 public:
  // The AXI port. Bind it to an axi4<AxiCfg> read and write channel.
  typename axi_names<typename axi_::read>::manager &axi_rd;
  typename axi_names<typename axi_::write>::manager &axi_wr;

  SC_HAS_PROCESS(cycle6_cva6);

  explicit cycle6_cva6(sc_module_name nm, uint64_t reset_pc = CoreCfg::reset_pc)
      : sc_module(nm), clk("clk"), rst_bar("rst_bar"), timer_irq("timer_irq"),
        soft_irq("soft_irq"), ext_irq("ext_irq"), arbiter_("arbiter"), aux_wr_("aux_wr"),
        axi_rd(arbiter_.axi_rd_s), axi_wr(aux_wr_),
        idle_wch_("idle_wch"), idle_wsub_("idle_wsub") {
    cpu_ = CpuHandle::create("cpu", reset_pc, CoreCfg::debug);
    cpu_->set_cache_geometry(CoreCfg::icache_size_bytes, ILB, CoreCfg::dcache_size_bytes, DLB);
    cpu_->set_register(2, CoreCfg::reset_sp); // x2 is sp
    cpu_->attach_axi_port(this, &clk, sc_time(10, SC_NS));
    // if constexpr: a config that lists regions needs no base and size.
    if constexpr (CoreCfg::cacheable_regions.size() == 0)
      cpu_->add_cacheable_region(CoreCfg::cacheable_base, CoreCfg::cacheable_base + CoreCfg::cacheable_size - 1);
    else
      for (const region &r : CoreCfg::cacheable_regions) cpu_->add_cacheable_region(r.from, r.to);
    cpu_->connect_irqs(timer_irq, soft_irq, ext_irq);

    arbiter_.clk(clk);
    arbiter_.reset_bar(rst_bar);
    for (int i = 0; i < NUM_MASTERS; i++) {
      rch_[i] = new typename axi_::read::template chan<>(sc_gen_unique_name("rch"));
      wch_[i] = new typename axi_::write::template chan<>(sc_gen_unique_name("wch"));
      mrd_[i] = new typename axi_names<typename axi_::read>::manager(sc_gen_unique_name("mrd"));
      mwr_[i] = new typename axi_names<typename axi_::write>::manager(sc_gen_unique_name("mwr"));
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
  CpuHandle &cpu() { return *cpu_; }
  // Change the cacheable regions before the simulation starts, for example
  // if your platform builds its memory map at run time. The config regions
  // stay, call clear_cacheable_regions() first to replace them.
  void add_cacheable_region(uint64_t from, uint64_t to) { cpu_->add_cacheable_region(from, to); }
  void clear_cacheable_regions() { cpu_->clear_cacheable_regions(); }
  // Make [base, base+size) uncached inside the cacheable regions, for a
  // mailbox that something else writes. The caches are not coherent.
  void set_uncached_window(uint64_t base, uint64_t size) { cpu_->set_uncached_window(base, size); }
  // Mark [from, to] non-idempotent (device registers): writes there are never
  // merged in the write buffer, as CVA6's NonIdempotent regions. Uncached
  // addresses are always treated so. None by default, as in CVA6's config.
  void add_nonidempotent_region(uint64_t from, uint64_t to) { cpu_->add_nonidempotent_region(from, to); }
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

  bool addr_fits(uint64_t a) const override { return AxiCfg::addrWidth >= 64 || (a >> AxiCfg::addrWidth) == 0; }

  // Stores that were merged into a write buffer entry already holding their
  // 64-bit word.
  uint64_t write_merges() const { return write_merges_; }

  // AxiPortIf: AUX writes go into the write buffer (as CVA6's
  // wt_dcache_wbuffer). A store to a 64-bit word that is already in the
  // buffer is merged into that entry, also while the word is in flight
  // (the new bytes are sent again after its B). Otherwise it takes a free
  // entry. False when no entry is free.
  // Uncached writes are handled like CVA6's non-idempotent region: one at a
  // time and never merged, so a device register gets every value.
  bool post_write(uint64_t addr, uint64_t value, int size, bool uncached) override {
    if (HPD) return hpd_post_write(addr, value, size, uncached);
    const uint64_t word = addr >> 3;
    const unsigned off = static_cast<unsigned>(addr & 7);
    int hit = -1, free_e = -1;
    bool ni_pending = false;
    for (unsigned i = 0; i < WBUF_DEPTH; i++) {
      if (wbuf_[i].valid) {
        if (wbuf_[i].ni) ni_pending = true;
        if (wbuf_[i].word == word && !wbuf_[i].ni) hit = static_cast<int>(i);
      } else if (free_e < 0) {
        free_e = static_cast<int>(i);
      }
    }
    if (uncached && ni_pending) return false;
    const int e = (hit >= 0 && !uncached) ? hit : free_e;
    if (e < 0) return false;
    WbufEntry &x = wbuf_[e];
    if (e == hit) {
      write_merges_++;
    } else {
      x.word = word;
      x.ni = uncached;
    }
    for (int i = 0; i < size; i++) {
      const unsigned b = off + static_cast<unsigned>(i);
      x.data[b] = static_cast<uint8_t>(value >> (8 * i));
      x.valid |= static_cast<uint8_t>(1u << b);
      x.dirty |= static_cast<uint8_t>(1u << b);
    }
    return true;
  }
  bool post_read(uint64_t addr, int size) override {
    if (rd_pending_ || aux_q_.size() >= CoreCfg::aux_queue_depth) return false;
    aux_q_.push_back({size < 0 ? AuxOp::READ_LINE : AuxOp::READ, addr, size});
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
  bool aux_idle() const override { return aux_q_.empty() && !aux_busy_ && wbuf_empty(); }

 private:
  struct LineState {
    bool req = false, resp = false, err = false;
    uint32_t seq = 0, resp_seq = 0;
    uint64_t addr = 0;
    unsigned lb = 16;
    uint8_t data[MAX_LINE_BYTES] = {};
  };
  struct AuxOp {
    enum Kind { READ, READ_LINE } kind;
    uint64_t addr;
    int size;
  };
  // One write buffer entry: a 64-bit word and three bits per byte, as in
  // wt_dcache_wbuffer: valid, dirty (not sent yet) and txblock (in flight).
  struct WbufEntry {
    uint64_t word = 0; // address >> 3
    uint8_t data[8] = {};
    uint8_t valid = 0, dirty = 0, txblock = 0;
    bool ni = false; // uncached: not merged, see post_write
  };
  // A write sent and waiting for its B. ID 0, so B comes back in order.
  struct WbufTx {
    unsigned entry;
    uint8_t be;
  };
  static constexpr unsigned WBUF_DEPTH = CoreCfg::aux_queue_depth;
  static constexpr bool HPD = CoreCfg::write_buffer == WBUF_HPD;
  // WBUF_HPD: one entry is one AXI beat, as hpdcache_wbuf with wbufWords =
  // bus width / 64. OPEN takes stores and counts down, PEND waits for a
  // write slot (still takes stores), SENT waits for B.
  struct HpdEntry {
    enum State { FREE, OPEN, PEND, SENT } st = FREE;
    uint64_t tag = 0; // address / BUS_BYTES
    bool uc = false;  // uncached: never merged
    unsigned cnt = 0;
    uint8_t data[BUS_BYTES] = {};
    bool be[BUS_BYTES] = {};
  };

  CpuHandle *cpu_ = nullptr;
  typename axi_::write::template chan<> idle_wch_;
  typename axi_names<typename axi_::write>::subordinate idle_wsub_;
  typename axi_::read::template chan<> *rch_[NUM_MASTERS];
  typename axi_::write::template chan<> *wch_[NUM_MASTERS];
  typename axi_names<typename axi_::read>::manager *mrd_[NUM_MASTERS];
  typename axi_names<typename axi_::write>::manager *mwr_[NUM_MASTERS];
  LineState lines_[2];
  std::deque<AuxOp> aux_q_; // single reads
  bool aux_busy_ = false;
  std::array<WbufEntry, WBUF_DEPTH> wbuf_;
  std::deque<WbufTx> wbuf_tx_;    // writes waiting for B, oldest first
  unsigned wbuf_rr_ = 0;          // round robin start for the next write
  uint64_t write_merges_ = 0;
  std::array<HpdEntry, WBUF_DEPTH> hpd_;
  std::deque<unsigned> hpd_pend_; // entries to send, in order
  std::deque<unsigned> hpd_sent_; // entries waiting for B, oldest first
  std::deque<AddrPayload> aw_q_;  // AW and W not taken by the port yet
  std::deque<WritePayload> w_q_;

  bool wbuf_empty() const {
    if (HPD) {
      for (const auto &x : hpd_)
        if (x.st != HpdEntry::FREE) return false;
      return true;
    }
    for (const auto &x : wbuf_)
      if (x.valid) return false;
    return true;
  }
  // [a, a + n) and [b, b + m) overlap.
  static bool overlap(uint64_t a, unsigned n, uint64_t b, unsigned m) { return a < b + m && b < a + n; }
  // Bytes of this line are in the write buffer (queued or in flight).
  bool write_pending_to(uint64_t line, unsigned lb) const {
    if (HPD) {
      for (const auto &x : hpd_)
        if (x.st != HpdEntry::FREE && overlap(x.tag * BUS_BYTES, BUS_BYTES, line, lb)) return true;
      return false;
    }
    for (const auto &x : wbuf_)
      if (x.valid && overlap(x.word << 3, 8, line, lb)) return true;
    return false;
  }

  // WBUF_HPD. A store merges into an OPEN or PEND entry of its beat (and
  // restarts the OPEN timer), otherwise takes a free entry. An entry already
  // SENT is not touched: the store takes a new entry. An uncached store is
  // never merged, only one is in the buffer at a time, and it sends every
  // OPEN entry first so it stays behind the earlier stores.
  bool hpd_post_write(uint64_t addr, uint64_t value, int size, bool uncached) {
    const uint64_t tag = addr / BUS_BYTES;
    const unsigned off = static_cast<unsigned>(addr % BUS_BYTES);
    int hit = -1, free_e = -1;
    for (unsigned i = 0; i < WBUF_DEPTH; i++) {
      const HpdEntry &x = hpd_[i];
      if (x.st == HpdEntry::FREE) {
        if (free_e < 0) free_e = static_cast<int>(i);
      } else if (uncached && x.uc) {
        return false;
      } else if (!uncached && !x.uc && x.tag == tag && (x.st == HpdEntry::OPEN || x.st == HpdEntry::PEND)) {
        hit = static_cast<int>(i);
      }
    }
    const int e = hit >= 0 ? hit : free_e;
    if (e < 0) return false;
    HpdEntry &x = hpd_[e];
    if (e == hit) {
      write_merges_++;
      x.cnt = 0;
    } else {
      x.tag = tag;
      x.uc = uncached;
      x.cnt = 0;
      std::fill(std::begin(x.be), std::end(x.be), false);
      if (uncached) hpd_close(0, ~0u);
      if (uncached || CoreCfg::wbuf_threshold == 0) {
        x.st = HpdEntry::PEND;
        hpd_pend_.push_back(static_cast<unsigned>(e));
      } else {
        x.st = HpdEntry::OPEN;
      }
    }
    for (int i = 0; i < size; i++) {
      x.data[off + i] = static_cast<uint8_t>(value >> (8 * i));
      x.be[off + i] = true;
    }
    return true;
  }
  // Send the OPEN entries that touch [a, a + n) (a read hit, or all of them).
  void hpd_close(uint64_t a, unsigned n) {
    for (unsigned i = 0; i < WBUF_DEPTH; i++) {
      HpdEntry &x = hpd_[i];
      if (x.st == HpdEntry::OPEN && (n == ~0u || overlap(x.tag * BUS_BYTES, BUS_BYTES, a, n))) {
        x.st = HpdEntry::PEND;
        hpd_pend_.push_back(i);
      }
    }
  }
  // One cycle of the OPEN timers: an entry with no store for wbuf_threshold
  // cycles is sent (cnt == threshold - 1, as hpdcache_wbuf).
  void hpd_tick() {
    for (unsigned i = 0; i < WBUF_DEPTH; i++) {
      HpdEntry &x = hpd_[i];
      if (x.st != HpdEntry::OPEN) continue;
      if (x.cnt + 1 >= CoreCfg::wbuf_threshold) {
        x.st = HpdEntry::PEND;
        hpd_pend_.push_back(i);
      } else {
        x.cnt++;
      }
    }
  }
  // Send the oldest PEND entry as one beat, if a write slot is free.
  void hpd_send() {
    if (hpd_pend_.empty() || hpd_sent_.size() >= static_cast<unsigned>(CoreCfg::arbiter_outstanding)) return;
    const unsigned i = hpd_pend_.front();
    hpd_pend_.pop_front();
    HpdEntry &x = hpd_[i];
    x.st = HpdEntry::SENT;
    hpd_sent_.push_back(i);
    send_beat(x.tag * BUS_BYTES, x.data, x.be);
  }
  void hpd_collect_b() {
    WRespPayload b;
    while (!hpd_sent_.empty() && aux_wr_.b.PopNB(b)) {
      hpd_[hpd_sent_.front()].st = HpdEntry::FREE;
      hpd_sent_.pop_front();
      if (b.resp != axi::AXI4_Encoding::XRESP::OKAY)
        SC_REPORT_WARNING("cycle6_cva6", "AXI write got an error response");
    }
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
    if (!addr_fits(a))
      SC_REPORT_ERROR("cycle6_cva6", "address does not fit the AXI address width");
  }

  // Read nbytes at addr into buf. A block wider than the bus is one burst.
  // A smaller one is one beat and the bytes are taken from their lanes. Its
  // AR carries the real address, so a peripheral sees which register is read,
  // and also the real size when the config has useVariableBeatSize.
  bool read_block(int m, uint64_t addr, unsigned nbytes, uint8_t *buf) {
    check_addr(addr);
    const unsigned beats = nbytes >= BUS_BYTES ? nbytes / BUS_BYTES : 1;
    const uint64_t base = nbytes >= BUS_BYTES ? addr : (addr & ~static_cast<uint64_t>(BUS_BYTES - 1));
    const unsigned lane0 = static_cast<unsigned>(addr - base);
    AddrPayload ar;
    ar.id = 0;
    ar.addr = nbytes < BUS_BYTES ? addr : base;
    if (axi_::ALEN_WIDTH > 0) ar.len = beats - 1;
    if (axi_::ASIZE_WIDTH > 0) ar.size = log2u(nbytes < BUS_BYTES ? nbytes : BUS_BYTES);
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
  void send_write(uint64_t addr, uint64_t value, int size) {
    check_addr(addr);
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

  // Prepare one full-width beat at base with the given byte enables
  // (WBUF_HPD).
  void send_beat(uint64_t base, const uint8_t *data, const bool *be) {
    check_addr(base);
    AddrPayload aw;
    aw.id = 0;
    aw.addr = base;
    if (axi_::ALEN_WIDTH > 0) aw.len = 0;
    if (axi_::ASIZE_WIDTH > 0) aw.size = log2u(BUS_BYTES);
    if (axi_::BURST_WIDTH > 0) aw.burst = axi::AXI4_Encoding::AXBURST::INCR;
    WritePayload w;
    w.data = 0;
    w.wstrb = 0;
    for (unsigned i = 0; i < BUS_BYTES; i++) {
      if (!be[i]) continue;
      w.data.set_slc(8 * i, NVUINTW(8)(data[i]));
      w.wstrb[i] = 1;
    }
    if (axi_::LAST_WIDTH > 0) w.last = 1;
    aw_q_.push_back(aw);
    w_q_.push_back(w);
  }

  void push_writes() {
    if (!aw_q_.empty() && aux_wr_.aw.PushNB(aw_q_.front())) aw_q_.pop_front();
    if (!w_q_.empty() && aux_wr_.w.PushNB(w_q_.front())) w_q_.pop_front();
  }

  // The write a set of byte enables gives, as CVA6's toSize64: all 8 bytes,
  // an aligned 4 or 2 byte half, otherwise the lowest single byte. Bytes that
  // are not one such block go out in several writes.
  static void tx_block(uint8_t bd, unsigned &off, int &size) {
    off = 0;
    while (!(bd & (1u << off))) off++;
    if (bd == 0xFF)
      size = 8;
    else if (bd == 0x0F || bd == 0xF0)
      size = 4;
    else if (bd == 0x03 || bd == 0x0C || bd == 0x30 || bd == 0xC0)
      size = 2;
    else
      size = 1;
  }

  // Send the next write buffer word, round robin, if a TX slot is free. An
  // entry with bytes in flight sends nothing more until their B is back, so
  // two writes of one word never overtake each other.
  void send_from_wbuf() {
    if (wbuf_tx_.size() >= static_cast<unsigned>(CoreCfg::arbiter_outstanding)) return;
    for (unsigned k = 0; k < WBUF_DEPTH; k++) {
      const unsigned i = (wbuf_rr_ + k) % WBUF_DEPTH;
      WbufEntry &x = wbuf_[i];
      const uint8_t bd = x.txblock ? 0 : static_cast<uint8_t>(x.dirty & x.valid);
      if (!bd) continue;
      unsigned off;
      int size;
      tx_block(bd, off, size);
      const uint8_t be = static_cast<uint8_t>(((1u << size) - 1) << off);
      uint64_t value = 0;
      for (int b = 0; b < size; b++) value |= static_cast<uint64_t>(x.data[off + b]) << (8 * b);
      x.dirty &= static_cast<uint8_t>(~be);
      x.txblock |= be;
      wbuf_tx_.push_back({i, be});
      send_write((x.word << 3) + off, value, size);
      wbuf_rr_ = (i + 1) % WBUF_DEPTH;
      return;
    }
  }

  // A B response ends the oldest write. Its bytes leave the buffer unless a
  // store wrote them again meanwhile; those are sent again.
  void collect_b() {
    WRespPayload b;
    while (!wbuf_tx_.empty() && aux_wr_.b.PopNB(b)) {
      const WbufTx t = wbuf_tx_.front();
      wbuf_tx_.pop_front();
      WbufEntry &x = wbuf_[t.entry];
      x.txblock &= static_cast<uint8_t>(~t.be);
      x.valid &= static_cast<uint8_t>(~(t.be & ~x.dirty));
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
        if (HPD) hpd_close(l.addr, l.lb); // a read hit sends the entry now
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

  // AUX: the write buffer sends one write per cycle, up to
  // arbiter_outstanding without a B response. A read waits until the write
  // buffer is empty, so it sees every earlier store.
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
      if (HPD) {
        hpd_collect_b();
        hpd_tick();
        if (!aux_q_.empty()) hpd_close(0, ~0u); // the read waits for an empty buffer
        hpd_send();
      } else {
        collect_b();
        send_from_wbuf();
      }
      push_writes(); // one AW and one W per cycle at most
      if (aux_q_.empty()) continue;
      const AuxOp op = aux_q_.front();
      if (!wbuf_empty()) continue; // the read has to see the earlier writes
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
