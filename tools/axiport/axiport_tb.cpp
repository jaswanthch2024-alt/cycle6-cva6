// SPDX-License-Identifier: GPL-3.0-or-later
// Example platform for the standalone Cycle6 core (CYCLE6_AXIPORT build).
//
// Everything outside the core is here, like a user would build it: clock,
// reset, interrupt lines and one AXI4 slave that holds the memory (loaded
// from an Intel HEX file) and the few devices the benchmarks use:
//
//   0x8000_0000, 512 MB   memory (a write to the tohost address stops the run)
//   0x9000_0000           tohost, a write stops the simulation
//   0x9000_0018           HALTER, the benchmark result port, values are printed
//   0x1000_0000           UART, byte writes are printed, reads return 0x60
//
// With --splitter the core reaches memory through matchlib's AxiSplitter
// (DRAM on one port, the rest on the other) instead of directly.
//
// The slave answers after a fixed number of cycles (--latency) and returns
// read data in request order.
//
// The memory has byte enables by default: a write changes only its strobed
// bytes and costs nothing extra. --ram-rmw or --ram-merge model a RAM
// without byte enables behind a controller (ram_merge_ctrl.h): every RAM
// read, write and read-modify-write takes RAM cycles, and the RAM does one
// operation at a time, which delays the R and B answers.
//
// Usage: RISCV_VP_AXIPORT -f program.hex [--latency N] [--max-cycles N] [--tohost ADDR] [--splitter]
//                         [--cacheable FROM:TO] [--ram-rmw | --ram-merge N [--ram-keep-reads]]
//                         [--ram-width BITS] [--ram-timing R,M,W]
//   --cacheable  a cacheable region, TO is the last address. Can be given
//                several times and replaces the regions from the config.
//   --tohost  address of the riscv-tests tohost symbol (default 0x8000_1000)
//   --ram-rmw         RAM without byte enables: one RMW per partially written word
//   --ram-merge N     the same RAM behind a merge buffer of N words
//   --ram-keep-reads  words read from the RAM stay in the merge buffer
//   --ram-width BITS  RAM word width, at most the bus width (default: bus width)
//   --ram-timing R,M,W  RAM cycles to read, modify, write (default 2,1,1)
#define SC_INCLUDE_DYNAMIC_PROCESSES
#include <systemc.h>
#include "cycle6/cycle6_cva6.h"
#include <axi/AxiSplitter.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_map>
#include <deque>
#include <vector>
#include <array>
#include <functional>
#include "ram_merge_ctrl.h"

#ifndef AXIPORT_DATA_WIDTH
#define AXIPORT_DATA_WIDTH 128
#endif

// AXI config from the integration request. The data width (in bits) comes
// from -DAXIPORT_DATA_WIDTH.
struct matchlib_axi_config {
  enum {
    dataWidth = AXIPORT_DATA_WIDTH,
    addrWidth = 32,
    idWidth = 4,

    useVariableBeatSize = 0,
    useMisalignedAddresses = 0,
    useLast = 1,
    useWriteStrobes = 1,

    useBurst = 1,
    useFixedBurst = 0,
    useWrapBurst = 0,
    maxBurstSize = 256,

    useQoS = 0,
    useLock = 0,
    useProt = 0,
    useCache = 0,
    useRegion = 0,

    aUserWidth = 0,
    wUserWidth = 0,
    bUserWidth = 0,
    rUserWidth = 0,

    useWriteResponses = 1
  };
};

struct core_config : cycle6::core_config_default {};

// Sparse memory and the Intel HEX loader
class SparseMem {
public:
  uint8_t read(uint64_t a) const {
    auto it = pages_.find(a >> 12);
    return it == pages_.end() ? 0 : (*it->second)[a & 0xFFF];
  }
  void write(uint64_t a, uint8_t v) {
    auto &p = pages_[a >> 12];
    if (!p) {
      p.reset(new std::array<uint8_t, 4096>());
      p->fill(0);
    }
    (*p)[a & 0xFFF] = v;
  }

private:
  std::unordered_map<uint64_t, std::unique_ptr<std::array<uint8_t, 4096>>> pages_;
};

static bool load_ihex(const std::string &path, SparseMem &mem, uint64_t &entry) {
  std::ifstream f(path);
  if (!f) return false;
  std::string line;
  uint64_t base = 0;
  bool have_entry = false;
  auto hx = [](const std::string &s, size_t pos, size_t n) {
    return static_cast<uint32_t>(std::stoul(s.substr(pos, n), nullptr, 16));
  };
  while (std::getline(f, line)) {
    if (line.empty() || line[0] != ':') continue;
    uint32_t len = hx(line, 1, 2), off = hx(line, 3, 4), type = hx(line, 7, 2);
    if (type == 0) {
      for (uint32_t i = 0; i < len; i++) mem.write(base + off + i, static_cast<uint8_t>(hx(line, 9 + 2 * i, 2)));
    } else if (type == 2) {
      base = static_cast<uint64_t>(hx(line, 9, 4)) << 4;
    } else if (type == 4) {
      base = static_cast<uint64_t>(hx(line, 9, 4)) << 16;
    } else if (type == 5) {
      entry = hx(line, 9, 8);
      have_entry = true;
    } else if (type == 1) {
      break;
    }
  }
  if (!have_entry) entry = 0x80000000ULL;
  return true;
}

// A RAM without byte enables and its controller, shared by the slaves.
// free_at: when the RAM finishes its current operation.
struct RamSide {
  std::unique_ptr<RamMergeCtrl> ctrl;
  sc_time free_at = SC_ZERO_TIME;
};

// AXI slave: memory and the benchmark devices
template <typename Cfg>
class TbSubordinate : public sc_module {
  typedef axi::axi4<Cfg> axi_;
  static constexpr unsigned BB = Cfg::dataWidth / 8;

public:
  sc_in<bool> clk, rst_bar;
  typename cycle6::axi_names<typename axi_::read>::subordinate rd;
  typename cycle6::axi_names<typename axi_::write>::subordinate wr;
  std::shared_ptr<SparseMem> mem = std::make_shared<SparseMem>(); // can be shared
  std::shared_ptr<RamSide> ram; // null: memory with byte enables
  int latency = 0;
  uint64_t htif_tohost = 0x80001000ULL; // tohost symbol of riscv-tests, see --tohost
  uint64_t reads = 0, writes = 0;
  std::function<void(const char *)> on_stop;

  SC_HAS_PROCESS(TbSubordinate);
  explicit TbSubordinate(sc_module_name n) : sc_module(n), clk("clk"), rst_bar("rst_bar"), rd("rd"), wr("wr") {
    SC_THREAD(read_accept);
    sensitive << clk.pos();
    async_reset_signal_is(rst_bar, false);
    SC_THREAD(read_respond);
    sensitive << clk.pos();
    async_reset_signal_is(rst_bar, false);
    SC_THREAD(write_accept);
    sensitive << clk.pos();
    async_reset_signal_is(rst_bar, false);
    SC_THREAD(write_respond);
    sensitive << clk.pos();
    async_reset_signal_is(rst_bar, false);
  }

private:
  static constexpr uint64_t DRAM_BASE = 0x80000000ULL, DRAM_SIZE = 0x20000000ULL;
  static constexpr uint64_t TO_HOST = 0x90000000ULL,
                            HALTER = 0x90000018ULL, UART = 0x10000000ULL;

  bool in_dram(uint64_t a) const { return a >= DRAM_BASE && a - DRAM_BASE < DRAM_SIZE; }
  // Like the Cycle6 VP bus: addresses below 512 MB that are no device map to
  // the RAM. Some bare metal tests keep gp and sp there.
  static bool low_alias(uint64_t a) {
    return a < DRAM_SIZE && !(a >= UART && a < UART + 0x100) && !(a >= 0x02000000ULL && a < 0x02010000ULL) &&
           !(a >= 0x0C000000ULL && a < 0x10000000ULL);
  }
  static uint64_t ram_addr(uint64_t a) { return low_alias(a) ? DRAM_BASE + a : a; }

  // Requests are accepted back to back. Each answer leaves `latency` cycles
  // after its request was accepted (at least 1), in order.
  struct PendingRead { sc_time ready; typename axi_::AddrPayload ar; };
  struct PendingB { sc_time ready; typename axi_::WRespPayload b; };
  std::deque<PendingRead> rq_;
  std::deque<PendingB> bq_;
  sc_time period_ = sc_time(10, SC_NS);
  static unsigned halter_writes_;

  sc_time due() const { return sc_time_stamp() + latency * period_; }

  // The RAM is busy for `cycles` after its current operation; returns when
  // it is done.
  sc_time ram_reserve(unsigned cycles) {
    const sc_time start = ram->free_at > sc_time_stamp() ? ram->free_at : sc_time_stamp();
    ram->free_at = start + cycles * period_;
    return ram->free_at;
  }
  // The same, and wait until the RAM is done (read data is needed now).
  void ram_busy(unsigned cycles) {
    if (!cycles) return;
    const sc_time done = ram_reserve(cycles);
    while (sc_time_stamp() < done) wait();
  }

  void read_accept() {
    rd.ar.Reset();
    wait();
    while (true) {
      typename axi_::AddrPayload ar = rd.ar.Pop();
      rq_.push_back({due(), ar}); // time counts from when the request is accepted
    }
  }

  void read_respond() {
    rd.r.Reset();
    wait();
    while (true) {
      wait();
      if (rq_.empty() || rq_.front().ready > sc_time_stamp()) continue;
      typename axi_::AddrPayload ar = rq_.front().ar;
      rq_.pop_front();
      const unsigned beats = static_cast<unsigned>(ar.len.to_uint()) + 1;
      // A single read narrower than the bus has the register address in AR.
      // The data goes on the byte lanes of the bus word around it.
      uint64_t a = ar.addr.to_uint64() & ~static_cast<uint64_t>(BB - 1);
      for (unsigned b = 0; b < beats; b++, a += BB) {
        typename axi_::ReadPayload r;
        r.id = ar.id;
        r.resp = axi::AXI4_Encoding::XRESP::OKAY;
        if (ram && in_dram(ram_addr(a))) {
          uint8_t buf[BB];
          ram_busy(ram->ctrl->read(ram_addr(a), buf, BB));
          for (unsigned i = 0; i < BB; i++) r.data.set_slc(8 * i, NVUINTW(8)(buf[i]));
          r.last = (b + 1 == beats);
          rd.r.Push(r);
          reads++;
          continue;
        }
        for (unsigned i = 0; i < BB; i++) {
          uint8_t v = 0;
          if (in_dram(ram_addr(a + i))) v = mem->read(ram_addr(a + i));
          else if ((a + i) >= UART && (a + i) < UART + 0x100) v = 0x60;
          else if (!((a + i) >= TO_HOST && (a + i) < TO_HOST + 0x100)) r.resp = axi::AXI4_Encoding::XRESP::SLVERR;
          r.data.set_slc(8 * i, NVUINTW(8)(v));
        }
        r.last = (b + 1 == beats);
        rd.r.Push(r);
        reads++;
      }
    }
  }

  void write_accept() {
    wr.aw.Reset();
    wr.w.Reset();
    wait();
    std::deque<typename axi_::AddrPayload> awq;
    std::deque<typename axi_::WritePayload> wq;
    while (true) {
      // AW and W are taken separately, both can arrive in the same cycle.
      wait();
      typename axi_::AddrPayload aw_in;
      typename axi_::WritePayload w_in;
      if (wr.aw.PopNB(aw_in)) awq.push_back(aw_in);
      if (wr.w.PopNB(w_in)) wq.push_back(w_in);
      if (awq.empty()) continue;
      const unsigned need = static_cast<unsigned>(awq.front().len.to_uint()) + 1;
      if (wq.size() < need) continue;
      typename axi_::AddrPayload aw = awq.front();
      awq.pop_front();
      const unsigned beats = need;
      uint64_t a = aw.addr.to_uint64();
      typename axi_::WRespPayload b;
      b.id = aw.id;
      b.resp = axi::AXI4_Encoding::XRESP::OKAY;
      const char *stop = nullptr;
      unsigned ram_cycles = 0;
      for (unsigned k = 0; k < beats; k++, a += BB) {
        typename axi_::WritePayload w = wq.front();
        wq.pop_front();
        uint64_t val = 0;   // the strobed bytes, lowest first
        uint64_t first = 0; // address of the first strobed byte
        int n = 0;
        uint8_t bytes[BB];
        bool strb[BB];
        for (unsigned i = 0; i < BB; i++) {
          strb[i] = w.wstrb[i];
          bytes[i] = static_cast<uint8_t>(w.data.template slc<8>(8 * i).to_uint());
          if (!strb[i]) continue;
          if (n == 0) first = a + i;
          if (n < 8) val |= static_cast<uint64_t>(bytes[i]) << (8 * n);
          n++;
          if (!ram && in_dram(ram_addr(a + i))) mem->write(ram_addr(a + i), bytes[i]);
        }
        if (n == 0) continue;
        if (ram && in_dram(ram_addr(a))) ram_cycles += ram->ctrl->write(ram_addr(a), bytes, strb, BB);
        if (first == HALTER) {
          if (val == 0xE000000CULL) {
            std::cout << "[HALTER] stop\n" << std::flush;
            halter_writes_ = 0;
          } else {
            std::cout << "[HALTER] " << halter_writes_++ << ": " << val << "\n" << std::flush;
          }
        } else if (first == htif_tohost && (val >> 48) == 0x0101) {
          // HTIF console character: print it, then clear tohost so the
          // program's wait loop goes on.
          std::cout << static_cast<char>(val & 0xFF) << std::flush;
          if (ram) {
            const uint8_t z[8] = {};
            const bool all[8] = {true, true, true, true, true, true, true, true};
            ram_cycles += ram->ctrl->write(htif_tohost, z, all, 8);
          } else {
            for (int i = 0; i < 8; i++) mem->write(htif_tohost + i, 0);
          }
        } else if (first == TO_HOST || first == htif_tohost) {
          if (val == 1) std::cout << "\n[HTIF] PASS\n" << std::flush;
          else if (val & 1) std::cout << "\n[HTIF] FAIL (test " << (val >> 1) << ")\n" << std::flush;
          else std::cout << "\n[HTIF] STOP (val=" << val << ")\n" << std::flush;
          stop = "tohost";
        } else if (first == UART) {
          std::cout << static_cast<char>(val & 0xFF) << std::flush;
        } else if (!in_dram(ram_addr(first)) && !(first >= UART && first < UART + 0x100)) {
          b.resp = axi::AXI4_Encoding::XRESP::SLVERR;
        }
      }
      writes++;
      // B leaves when the RAM has done what this write needed. A write that
      // only went into the merge buffer is answered after the latency.
      sc_time ready = due();
      if (ram_cycles) {
        const sc_time done = ram_reserve(ram_cycles);
        if (done > ready) ready = done;
      }
      bq_.push_back({ready, b});
      if (stop && on_stop) on_stop(stop);
    }
  }

  void write_respond() {
    wr.b.Reset();
    wait();
    while (true) {
      wait();
      if (bq_.empty() || bq_.front().ready > sc_time_stamp()) continue;
      typename axi_::WRespPayload b = bq_.front().b;
      bq_.pop_front();
      wr.b.Push(b);
    }
  }
};

template <typename Cfg> unsigned TbSubordinate<Cfg>::halter_writes_ = 0;

// The platform
typedef cycle6::cycle6_cva6<core_config, matchlib_axi_config> Core;

typedef TbSubordinate<matchlib_axi_config> Sub;
typedef axi::axi4<matchlib_axi_config> axi_t;
// Interconnect for --splitter. Port 0 is the DRAM range, port 1 the rest.
typedef AxiSplitter<matchlib_axi_config, 2, matchlib_axi_config::addrWidth, true, false> Splitter;

SC_MODULE(Platform) {
  sc_in<bool> clk{"clk"};
  sc_signal<bool> rst_bar{"rst_bar"}, timer_irq{"timer_irq"}, soft_irq{"soft_irq"}, ext_irq{"ext_irq"};
  axi_t::read::chan<> rch{"rch"};
  axi_t::write::chan<> wch{"wch"};
  Core core;
  std::vector<Sub *> subs; // subs[0] has the program
  Splitter *split = nullptr;
  std::vector<axi_t::read::chan<> *> srch;
  std::vector<axi_t::write::chan<> *> swch;
  sc_signal<NVUINTW(matchlib_axi_config::addrWidth)> bound[2][2];
  uint64_t max_cycles = 0;

  Platform(sc_module_name n, uint64_t entry, bool use_splitter) : sc_module(n), core("core", entry) {
    core.clk(clk);
    core.rst_bar(rst_bar);
    core.timer_irq(timer_irq);
    core.soft_irq(soft_irq);
    core.ext_irq(ext_irq);
    core.axi_rd(rch);
    core.axi_wr(wch);
    if (!use_splitter) {
      subs.push_back(new Sub("mem"));
      subs[0]->rd(rch);
      subs[0]->wr(wch);
    } else {
      split = new Splitter("splitter");
      split->clk(clk);
      split->reset_bar(rst_bar);
      split->axi_rd_m(rch);
      split->axi_wr_m(wch);
      for (int i = 0; i < 2; i++) {
        subs.push_back(new Sub(i == 0 ? "dram" : "devices"));
        srch.push_back(new axi_t::read::chan<>(sc_gen_unique_name("srch")));
        swch.push_back(new axi_t::write::chan<>(sc_gen_unique_name("swch")));
        split->axi_rd_s_ar[i](srch[i]->ar);
        split->axi_rd_s_r[i](srch[i]->r);
        split->axi_wr_s_aw[i](swch[i]->aw);
        split->axi_wr_s_w[i](swch[i]->w);
        split->axi_wr_s_b[i](swch[i]->b);
        subs[i]->rd(*srch[i]);
        subs[i]->wr(*swch[i]);
        split->addrBound[i][0](bound[i][0]);
        split->addrBound[i][1](bound[i][1]);
      }
      subs[1]->mem = subs[0]->mem; // both ports use one memory
    }
    for (auto *s : subs) {
      s->clk(clk);
      s->rst_bar(rst_bar);
    }
    SC_THREAD(reset_and_watch);
    sensitive << clk.pos();
  }
  SC_HAS_PROCESS(Platform);

  void reset_and_watch() {
    rst_bar.write(false);
    timer_irq.write(false);
    soft_irq.write(false);
    ext_irq.write(false);
    bound[0][0].write(0x80000000UL); // DRAM, 0x8000_0000 to 0x9FFF_FFFF
    bound[0][1].write(0x9FFFFFFFUL);
    bound[1][0].write(1);            // empty range, so port 1 is the default
    bound[1][1].write(0);
    for (int i = 0; i < 5; i++) wait();
    rst_bar.write(true);
    uint64_t c = 0;
    while (true) {
      wait();
      if (max_cycles && ++c >= max_cycles) {
        std::cout << "\n[TB] --max-cycles reached\n";
        sc_stop();
      }
    }
  }
};

int sc_main(int argc, char *argv[]) {
  std::string hex;
  int latency = 0;
  uint64_t max_cycles = 0;
  uint64_t tohost = 0x80001000ULL;
  bool use_splitter = false;
  bool tohost_given = false;
  std::vector<std::pair<uint64_t, uint64_t>> cacheable;
  bool ram_rmw = false, ram_keep = false;
  int ram_merge = -1;
  unsigned ram_width = AXIPORT_DATA_WIDTH, t_r = 2, t_m = 1, t_w = 1;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "-f" && i + 1 < argc) hex = argv[++i];
    else if (a == "--latency" && i + 1 < argc) latency = std::atoi(argv[++i]);
    else if (a == "--max-cycles" && i + 1 < argc) max_cycles = std::strtoull(argv[++i], nullptr, 10);
    else if (a == "--tohost" && i + 1 < argc) {
      tohost = std::strtoull(argv[++i], nullptr, 0);
      tohost_given = true;
    }
    else if (a == "--splitter") use_splitter = true;
    else if (a == "--ram-rmw") ram_rmw = true;
    else if (a == "--ram-merge" && i + 1 < argc) ram_merge = std::atoi(argv[++i]);
    else if (a == "--ram-keep-reads") ram_keep = true;
    else if (a == "--ram-width" && i + 1 < argc) ram_width = static_cast<unsigned>(std::atoi(argv[++i]));
    else if (a == "--ram-timing" && i + 1 < argc) {
      if (std::sscanf(argv[++i], "%u,%u,%u", &t_r, &t_m, &t_w) != 3) { std::cerr << "--ram-timing needs R,M,W\n"; return 1; }
    }
    else if (a == "--cacheable" && i + 1 < argc) {
      std::string v = argv[++i];
      size_t c = v.find(':');
      if (c == std::string::npos) { std::cerr << "--cacheable needs FROM:TO\n"; return 1; }
      cacheable.push_back({std::strtoull(v.substr(0, c).c_str(), nullptr, 0), std::strtoull(v.substr(c + 1).c_str(), nullptr, 0)});
    }
    else {
      std::cerr << "Usage: " << argv[0] << " -f program.hex [--latency N] [--max-cycles N] [--tohost ADDR] [--splitter] [--cacheable FROM:TO]\n"
                 "       [--ram-rmw | --ram-merge N [--ram-keep-reads]] [--ram-width BITS] [--ram-timing R,M,W]\n";
      return 1;
    }
  }
  if (hex.empty()) {
    std::cerr << "Usage: " << argv[0] << " -f program.hex [--latency N] [--max-cycles N] [--tohost ADDR] [--splitter] [--cacheable FROM:TO]\n"
                 "       [--ram-rmw | --ram-merge N [--ram-keep-reads]] [--ram-width BITS] [--ram-timing R,M,W]\n";
    return 1;
  }

  sc_core::sc_report_handler::set_actions("/IEEE_Std_1666/deprecated", sc_core::SC_DO_NOTHING);
  sc_clock clk("clk", sc_time(10, SC_NS));
  SparseMem tmp;
  uint64_t entry = 0;
  if (!load_ihex(hex, tmp, entry)) {
    std::cerr << "cannot read " << hex << "\n";
    return 1;
  }
  Platform top("top", entry, use_splitter);
  top.clk(clk);
  top.max_cycles = max_cycles;
  for (auto *sub : top.subs) {
    sub->latency = latency;
    sub->htif_tohost = tohost;
    sub->on_stop = [](const char *) { sc_stop(); };
  }
  // With --tohost (riscv-tests) that page only has tohost and fromhost,
  // which the platform writes too, so keep it out of the D$. Without the
  // option, 0x8000_1000 is normal program memory and stays cached.
  if (tohost_given) top.core.set_uncached_window(tohost & ~0xFFFULL, 0x1000);
  // tohost and the HALTER result port are device registers inside the
  // cacheable range: every write must reach them, so never merge them.
  top.core.add_nonidempotent_region(0x90000000ULL, 0x900000FFULL);
  if (!cacheable.empty()) {
    top.core.clear_cacheable_regions();
    for (auto &r : cacheable) top.core.add_cacheable_region(r.first, r.second);
  }
  load_ihex(hex, *top.subs[0]->mem, entry);
  if (ram_rmw && ram_merge >= 0) { std::cerr << "--ram-rmw and --ram-merge exclude each other\n"; return 1; }
  if (ram_keep && ram_merge <= 0) { std::cerr << "--ram-keep-reads needs --ram-merge N with N > 0\n"; return 1; }
  if (ram_rmw || ram_merge >= 0) {
    if (ram_width < 8 || ram_width > AXIPORT_DATA_WIDTH || (ram_width & (ram_width - 1))) {
      std::cerr << "--ram-width must be a power of two from 8 to the bus width\n";
      return 1;
    }
    RamMergeCtrl::Config rc;
    rc.word_bytes = ram_width / 8;
    rc.entries = ram_merge > 0 ? static_cast<unsigned>(ram_merge) : 0;
    rc.keep_reads = ram_keep;
    rc.t_read = t_r;
    rc.t_modify = t_m;
    rc.t_write = t_w;
    auto mem = top.subs[0]->mem;
    auto side = std::make_shared<RamSide>();
    side->ctrl.reset(new RamMergeCtrl(rc, [mem](uint64_t a) { return mem->read(a); },
                                      [mem](uint64_t a, uint8_t v) { mem->write(a, v); }));
    for (auto *sub : top.subs) sub->ram = side; // one RAM behind both splitter ports
  }

  std::cout << "Cycle6 AXI-port core: " << AXIPORT_DATA_WIDTH << "-bit AXI, entry 0x" << std::hex << entry
            << std::dec << ", memory latency " << latency << " cycles"
            << (use_splitter ? ", via matchlib AxiSplitter" : "") << "\n";
  if (auto &side = top.subs[0]->ram) {
    const auto &c = side->ctrl->config();
    std::cout << "RAM without byte enables: " << 8 * c.word_bytes << "-bit words, "
              << (c.entries ? "merge buffer of " + std::to_string(c.entries) + " words" + (c.keep_reads ? " (keeps reads)" : "")
                            : std::string("one RMW per partial word"))
              << ", read/modify/write " << c.t_read << "/" << c.t_modify << "/" << c.t_write << " cycles\n";
  }
  sc_start();
  top.core.cpu().printStats();
  if (std::getenv("AXIPORT_DEBUG_STORES")) { // the last committed stores
    top.core.cpu().print_recent_stores(16);
  }
  uint64_t rb = 0, wb = 0;
  for (auto *sub : top.subs) {
    rb += sub->reads;
    wb += sub->writes;
  }
  std::cout << "AXI transfers at the memory: " << rb << " read beats, " << wb << " writes\n";
  std::cout << "D$ refills waiting for earlier writes: " << top.core.refill_wait_cycles() << " cycles\n";
  std::cout << "Stores merged in the write buffer: " << top.core.write_merges() << "\n";
  if (auto &side = top.subs[0]->ram) {
    const unsigned fc = side->ctrl->flush(); // words still in the merge buffer
    const auto &st = side->ctrl->stats();
    std::cout << "RAM: " << st.ram_reads << " reads, " << st.ram_writes << " writes, " << st.rmws << " RMW, "
              << st.full_writes << " full-word writes, " << st.merges << " merged writes, " << st.buffer_reads
              << " reads from the buffer, " << st.cycles << " busy cycles (" << fc << " to flush at the end)\n";
  }
  return 0;
}
