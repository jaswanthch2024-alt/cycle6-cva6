// SPDX-License-Identifier: GPL-3.0-or-later
#include "CPU_P64_6_Cycle.h"
#ifndef ENABLE_AXI_PORT
#include "CLINT.h"
#endif
#include "spdlog/spdlog.h"
#include <iostream>
#include <cstdlib>

uint64_t global_cpu_cycle = 0;

namespace riscv_tlm {

#if defined(ENABLE_AXI_PORT)
using AxiM = riscv_axi::AxiPortIf;
#elif defined(ENABLE_AXI_CONTENTION)
using AxiM = riscv_axi::AxiContentionTop;
#endif

static inline int clz64(uint64_t val) {
  if (val == 0) return 64;
  int n = 0;
  if ((val & 0xFFFFFFFF00000000ULL) == 0) { n += 32; val <<= 32; }
  if ((val & 0xFFFF000000000000ULL) == 0) { n += 16; val <<= 16; }
  if ((val & 0xFF00000000000000ULL) == 0) { n += 8;  val <<= 8;  }
  if ((val & 0xF000000000000000ULL) == 0) { n += 4;  val <<= 4;  }
  if ((val & 0xC000000000000000ULL) == 0) { n += 2;  val <<= 2;  }
  if ((val & 0x8000000000000000ULL) == 0) { n += 1;  val <<= 1;  }
  return n;
}

// Latency of CVA6's serial divider (paper Section IV-E). A and B are the
// operands as the divider sees them: already sign- or zero-extended for the
// 32-bit *W forms. The leading-zero difference gives the number of quotient
// bits; 1 cycle for B = 0, B = -1 (signed) or a zero quotient.
static int serial_div_cycles(uint64_t A, uint64_t B, bool is_signed) {
  const bool a_neg = is_signed && (static_cast<int64_t>(A) < 0);
  const bool b_neg = is_signed && (static_cast<int64_t>(B) < 0);
  const uint64_t a_in = a_neg ? (~A + 1) : A;
  const uint64_t b_in = b_neg ? ~B : B;
  const int shift_a = (a_in == 0) ? 64 : clz64(a_in);
  const int div_shift = clz64(b_in) - shift_a;
  const bool b_zero = (b_in == 0) && !b_neg;
  const bool b_neg_one = (b_in == 0) && b_neg;
  if (div_shift < 0 || b_zero || b_neg_one) return 1;
  return div_shift + 6;
}

CPURV64P6_Cycle::CPURV64P6_Cycle(sc_core::sc_module_name const &name,
                                 BaseType PC, bool debug)
    : CPU(name, debug) {

  register_bank = new Registers<BaseType>();
#ifdef ENABLE_AXI_PORT
  // AXI port build: all data accesses use these two functions. They read
  // from the D$ data when they can, otherwise over AXI.
  {
    auto *cbm = new CallbackMemoryInterface();
    cbm->read_cb = [this](uint64_t a, int sz) { return axi_mem_read(a, sz); };
    cbm->write_cb = [this](uint64_t a, uint64_t v, int sz) { axi_mem_write(a, v, sz); };
    mem_intf = cbm;
  }
  icache.enable_data();
  dcache.enable_data();
#else
  mem_intf = new MemoryInterface();
#endif

  register_bank->setPC(PC);
  // Initialize Stack Pointer (SP) to the top of memory (minus 8 bytes for
  // alignment)
  register_bank->setValue(Registers<BaseType>::sp, DEFAULT_MEMORY_SIZE - 8);
  // Initialize Global Pointer (GP) for bare-metal global variables
  // GP = 0x10FF3: places buffer (gp-2035) at 0x10800, 4-byte aligned, above
  // .text end (0x10722)
  register_bank->setValue(Registers<BaseType>::gp, 0x10FF3);
  int_cause = 0;

  instr_bus.register_invalidate_direct_mem_ptr(this,
                                               &CPU::invalidate_direct_mem_ptr);

  base_inst = new BASE_ISA<BaseType>(0, register_bank, mem_intf);
  a_inst = new A_extension<BaseType>(0, register_bank, mem_intf);
  c_inst = new C_extension<BaseType>(0, register_bank, mem_intf);
  m_inst = new M_extension<BaseType>(0, register_bank, mem_intf);
  f_inst = new F_extension<BaseType>(0, register_bank, mem_intf);
  d_inst = new D_extension<BaseType>(0, register_bank, mem_intf);

  next_pc = PC; // Initialize the Next Program Counter
  store_drain_remaining = 0;

  // MMU: initialized here so it can use the already-constructed mem_intf.
  mmu = new MMU(mem_intf, /*ptw_mem_cycles=*/2);

  if (const char *ll = std::getenv("VP_LOAD_LAT")) {
    int v = std::atoi(ll);
    if (v >= 1 && v <= LOAD_HIT_SLOTS) {
      load_hit_penalty = v;
      logger->info("VP_LOAD_LAT={}: D$-hit load latency override", v);
    }
  }
  load_hit_slots_active = load_hit_penalty;
  if (const char *ct = std::getenv("VP_CVA6_TIMING")) {
    cva6_timing = std::atoi(ct) != 0;
    if (cva6_timing) {
      waw_mode = 2;           // CVA6's rule for every writer, loads included
      load_addr_penalty = 0;  // that rule covers what B9 charged for
      dmiss_extra = 3;        // 7 cycles per D$ miss, as the RTL
      logger->info("VP_CVA6_TIMING=1: 32-bit fetch, same-register wait, shorter D$ miss (BUGS.md B18)");
    }
  }
  if (const char *wb = std::getenv("VP_WAW_BUBBLE")) waw_mode = std::atoi(wb);
  if (const char *db = std::getenv("VP_DMISS_BLOCK")) dmiss_block = std::atoi(db);
  if (const char *dx = std::getenv("VP_DMISS_EXTRA")) {
    dmiss_extra = std::atoi(dx);
    logger->info("VP_DMISS_EXTRA={}: D$ miss fill-tail override", dmiss_extra);
  }
  // Branch predictor rules: default = CVA6's frontend rules (cva6_predict(),
  // docs/BUGS.md B13); VP_BP=legacy restores the original VP predictor.
  if (const char *bp = std::getenv("VP_BP")) {
    bp_cva6 = (std::string(bp) != "legacy");
    if (!bp_cva6) logger->info("VP_BP=legacy: original VP predictor (non-default)");
  }

  // Replacement policy, LFSR by default as in CVA6. VP_CACHE_POLICY sets both
  // caches to LRU/MRU/PLRU/NRU/LFU for comparison; VP_ICACHE_POLICY and
  // VP_DCACHE_POLICY set one cache only.
  {
    // The two caches are different template instances, so their Policy enums
    // are different types and have to be looked up separately.
    auto policy_for = [&](auto &cache, const std::string &name) {
      using Pol = typename std::decay_t<decltype(cache)>::Policy;
      if (name == "LRU") { cache.set_policy(Pol::LRU); return true; }
      if (name == "MRU") { cache.set_policy(Pol::MRU); return true; }
      if (name == "PLRU") { cache.set_policy(Pol::PLRU); return true; }
      if (name == "NRU") { cache.set_policy(Pol::NRU); return true; }
      if (name == "LFU") { cache.set_policy(Pol::LFU); return true; }
      return false;
    };
    const char *shared = std::getenv("VP_CACHE_POLICY");
    const char *ipol = std::getenv("VP_ICACHE_POLICY");
    const char *dpol = std::getenv("VP_DCACHE_POLICY");
    if (!ipol) ipol = shared;
    if (!dpol) dpol = shared;
    if (ipol && policy_for(icache, ipol)) {
      logger->info("I$ cache policy set to {} (non-RTL-accurate, comparison mode)", ipol);
    }
    if (dpol && policy_for(dcache, dpol)) {
      logger->info("D$ cache policy set to {} (non-RTL-accurate, comparison mode)", dpol);
    }
  }

  // VP_DCACHE_SLOTS: more outstanding D$ misses, as an experiment. The WT
  // D$ has one MSHR; more would need CVA6's HPDcache (BUGS.md B7).
  if (const char *slots = std::getenv("VP_DCACHE_SLOTS")) {
    int n = std::atoi(slots);
    if (n < 1) n = 1;
    if (n > MAX_DCACHE_MISS_SLOTS) n = MAX_DCACHE_MISS_SLOTS;
    dcache_miss_slots_active = n;
    logger->info("VP_DCACHE_SLOTS={}: D$ outstanding-miss slots overridden (non-RTL-accurate unless ={})", n, DCACHE_MISS_SLOTS_DEFAULT);
  }
#ifdef ENABLE_AXI_PORT
  // There is one D$ refill channel, so only one miss can be outstanding.
  if (dcache_miss_slots_active != 1) {
    logger->warn("VP_DCACHE_SLOTS ignored in the AXI-port build (one D$ refill at a time)");
    dcache_miss_slots_active = 1;
  }
#endif

  // Address traces for tools/cache_sweep/ (see trace_dcache_access()).
  if (const char *trace_path = std::getenv("VP_DCACHE_TRACE")) {
    dcache_trace_file = std::fopen(trace_path, "w");
    if (dcache_trace_file) {
      logger->info("VP_DCACHE_TRACE={}: dumping every D$ access address for offline replay", trace_path);
    } else {
      logger->error("VP_DCACHE_TRACE={}: failed to open for writing", trace_path);
    }
  }

  if (const char *itrace_path = std::getenv("VP_ICACHE_TRACE")) {
    icache_trace_file = std::fopen(itrace_path, "w");
    if (icache_trace_file) {
      logger->info("VP_ICACHE_TRACE={}: dumping every I$ fetch PC for offline replay", itrace_path);
    } else {
      logger->error("VP_ICACHE_TRACE={}: failed to open for writing", itrace_path);
    }
  }

  SC_THREAD(cycle_thread);

  logger->info("Created CPURV64P6_Cycle (6-stage CVA6-aligned) CPU");
}

CPURV64P6_Cycle::~CPURV64P6_Cycle() {
  delete register_bank;
  delete mem_intf;
  delete base_inst;
  delete a_inst;
  delete c_inst;
  delete m_inst;
  delete f_inst;
  delete d_inst;
  delete mmu;
  if (dcache_trace_file) std::fclose(dcache_trace_file);
}

void CPURV64P6_Cycle::set_clock(sc_core::sc_clock *c) {
  clk = c;
  if (clk)
    clock_period = clk->period();
#if defined(ENABLE_AXI_CONTENTION) && !defined(ENABLE_AXI_PORT)
  // The AXI model needs the clock, so it is built here rather than in the
  // constructor (still before sc_start).
  if (clk && !axi_top) {
    // Beats per refill = line bytes / bus bytes, per cache: 16 B lines on the
    // 64-bit bus give 2 beats, as in wt_axi_adapter.sv; the 128-bit build
    // gives 1. VP_AXI_BEATS overrides both.
    int icache_burst_beats = static_cast<int>(icache.line_bytes() / (riscv_axi::AxiCfg::dataWidth / 8));
    int dcache_burst_beats = static_cast<int>(dcache.line_bytes() / (riscv_axi::AxiCfg::dataWidth / 8));
    if (icache_burst_beats < 1) icache_burst_beats = 1;
    if (dcache_burst_beats < 1) dcache_burst_beats = 1;
    if (const char *beats = std::getenv("VP_AXI_BEATS")) {
      int b = std::atoi(beats);
      if (b < 1) b = 1;
      logger->info("VP_AXI_BEATS={}: AXI refill burst length overridden for both caches (non-RTL-accurate unless it matches each cache's own line-derived beats)", b);
      icache_burst_beats = b;
      dcache_burst_beats = b;
    }
    axi_top = new riscv_axi::AxiContentionTop(clk, axi_slave_latency, icache_burst_beats, dcache_burst_beats);
  }
#endif
}

// =============================================================================
// Process
// =============================================================================

void CPURV64P6_Cycle::cycle_thread() {
  stats.cycles = 0;
  stats.instructions = 0;

  // Reserve space for pipeline trace to avoid reallocations
  pipeline_trace.reserve(trace_limit);

  bool prev_cycle_flush = false;

  // --- Main Simulation Loop ---
  while (true) {
    // WFI: move mtime to one tick before mtimecmp, then sleep until an
    // interrupt line changes instead of stepping every cycle (BUG-24).
    if (wfi_stall) {
#ifdef ENABLE_AXI_PORT
      if (wfi_hook) wfi_hook();
#else
      if (clint_ptr) {
        clint_ptr->fast_forward_to_deadline();
      }
#endif
      // WFI wakes on any pending enabled interrupt even with SIE clear.
      // Linux idles with SIE=0 and sets it right after the wfi, so resume at
      // wfi+4 and let that instruction enable the interrupt.
      bool csr_irq_pending = (csr.mip & csr.mie) != 0 || timer_irq_in.read() ||
                             msip_irq_in.read() || ext_irq_in.read();
      if (!csr_irq_pending) {
        // The timer fires one tick (1 us) after the fast-forward; the 100 ms
        // timeout is only an upper bound.
        sc_core::wait(sc_core::sc_time(100000, sc_core::SC_US),
                      timer_irq_in.value_changed_event() |
                          msip_irq_in.value_changed_event() |
                          ext_irq_in.value_changed_event());
      } else {
        wfi_stall = false;
      }
#ifdef ENABLE_AXI_PORT
      wait_posedge();
    } else {
      wait_posedge();
    }
#else
      if (clk)
        sc_core::wait(clk->posedge_event());
      else
        sc_core::wait(clock_period);
    } else {
      if (clk) {
        sc_core::wait(clk->posedge_event());
      } else {
        // no clock bound
        sc_core::wait(clock_period);
      }
    }
#endif

    commit_count_this_cycle = 0;
    committed_pc_this_cycle = 0;
    pending_csr_write.valid = false;
    global_cpu_cycle = stats.cycles;

    // Clock edge: copy the *_next latches into the current ones. A stalled
    // stage keeps its latch; stall_ex (partial store-buffer overlap) freezes
    // everything so the load retries.
    if (prev_cycle_flush) {
      issue_ex_reg.valid = false;
      id_issue_reg.valid = false;
      fetch_id_reg.valid = false;
      pcgen_fetch_reg.valid = false;
    } else {
      // 1. Backend Transfer (EX Stage Latch)
      if (!stall_ex) {
        issue_ex_reg = issue_ex_next;
      }

      // 2. Midstage Transfer (Issue Stage Latch)
      if (!stall_issue) {
        id_issue_reg = id_issue_next;
      }

      // 3. Frontend Decoupled FIFO Transfer (Push to queue)
      if (fetch_id_next.valid) {
        if (fetch_queue.size() < FETCH_QUEUE_CAPACITY) {
          fetch_queue.push_back({
            fetch_id_next.pc,
            fetch_id_next.instr,
            fetch_id_next.is_compressed,
            fetch_id_next.predicted_taken,
            fetch_id_next.predicted_target,
            fetch_id_next.is_ras_call,
            fetch_id_next.is_ras_return
          });
        }
        if (fetch_pair.valid && fetch_queue.size() < FETCH_QUEUE_CAPACITY) {
          fetch_queue.push_back({fetch_pair.pc, fetch_pair.instr, true, fetch_pair.taken,
                                 fetch_pair.target, false, false});
        }
        fetch_pair.valid = false;
        fetch_id_next.valid = false;
      }

      // 4. Decode Stage Latch Transfer (Pop from queue)
      if (!stall_issue) {
        if (!fetch_queue.empty()) {
          auto entry = fetch_queue.front();
          fetch_id_reg.pc = entry.pc;
          fetch_id_reg.instr = entry.instr;
          fetch_id_reg.is_compressed = entry.is_compressed;
          fetch_id_reg.predicted_taken = entry.predicted_taken;
          fetch_id_reg.predicted_target = entry.predicted_target;
          fetch_id_reg.is_ras_call = entry.is_ras_call;
          fetch_id_reg.is_ras_return = entry.is_ras_return;
          fetch_id_reg.valid = true;
          fetch_queue.erase(fetch_queue.begin());
        } else {
          fetch_id_reg.valid = false;
          diag_if_empty_cycles++; // like the RTL's if_empty
        }
      }
    }

    // 5. Fetch Stage Latch Transfer
    pcgen_fetch_reg = pcgen_fetch_next;

    // --- Sync CLINT interrupt lines into mip ---
    if (timer_irq_in.read())
      csr.mip |= (1ULL << 7); // MTIP
    else
      csr.mip &= ~(1ULL << 7);
    if (msip_irq_in.read())
      csr.mip |= (1ULL << 3); // MSIP
    else
      csr.mip &= ~(1ULL << 3);
    if (ext_irq_in.read())
      csr.mip |= (1ULL << 9); // SEIP (supervisor external)
    else
      csr.mip &= ~(1ULL << 9);

    cpu_process_IRQ();

    // --- Execute Pipeline Stages (Reverse Order) ---
    // Executing in reverse order allows stages to read the state produced by
    // the previous stage in the CURRENT cycle (before it gets overwritten),
    // simulating parallel hardware.

    // 6. Commit: Retire instructions and update architectural state.
    Commit_stage();

    // 5. Execute: Perform ALU operations and memory address calculations.
    EX_stage();

    // PCGen_stage() clears both flags, so keep copies for the trace and for
    // the end-of-program check: the bubble cycle after a flush has an empty
    // pipeline and must not be taken as the end.
    bool this_cycle_flush = flush_pipeline;
    bool this_cycle_bubble = taken_redirect_bubble;

    // 4. Issue: Dispatch instructions to execution units and allocate ROB
    // entries.
    Issue_stage();

    // 3. Decode: Decode instructions and read register operands.
    ID_stage();

    // 2. Fetch: Retrieve instructions from memory.
    Fetch_stage();

    // 1. PC Generation: Determine the next Program Counter.
    PCGen_stage();

    stats.cycles++;
    if (commit_count_this_cycle == 0) { // diagnostics only
      diag_zero_commit_cycles++;
      diag_stall_run_len++;
    } else if (diag_stall_run_len > 0) {
      diag_stall_run_count++;
      diag_stall_run_sum += diag_stall_run_len;
      if (diag_stall_run_len > diag_stall_run_max) diag_stall_run_max = diag_stall_run_len;
      diag_stall_run_len = 0;
    }

    csr.tick_counters(commit_count_this_cycle);

    // Diagnostic no-progress watchdog (VP_WATCHDOG=<cycles>, default off): if no
    // instruction retires for that many cycles, dump the pipeline state and stop.
    {
      static const uint64_t wd_limit = [] { const char *e = std::getenv("VP_WATCHDOG"); return e ? std::strtoull(e, nullptr, 10) : 0ULL; }();
      static uint64_t wd_last_instr = 0, wd_last_cycle = 0;
      if (wd_limit) {
        if (stats.instructions != wd_last_instr) { wd_last_instr = stats.instructions; wd_last_cycle = stats.cycles; }
        else if (stats.cycles - wd_last_cycle > wd_limit) {
          std::cout << "[WATCHDOG] no retirement for " << wd_limit << " cycles at cycle " << stats.cycles << "\n"
                    << std::hex << "  next_pc=" << next_pc << " pcgen_fetch_reg(v=" << pcgen_fetch_reg.valid << ",pc=" << pcgen_fetch_reg.pc
                    << ") fetch_id(v=" << fetch_id_reg.valid << ",pc=" << fetch_id_reg.pc << ") id_issue(v=" << id_issue_reg.valid
                    << ",pc=" << id_issue_reg.pc << ") issue_ex(v=" << issue_ex_reg.valid << ",pc=" << issue_ex_reg.pc << ")\n" << std::dec
                    << "  stall_pcgen=" << stall_pcgen << " stall_fetch=" << stall_fetch << " stall_issue=" << stall_issue
                    << " flush=" << flush_pipeline << " bubble=" << taken_redirect_bubble << " wfi=" << wfi_stall
                    << " rob=" << scoreboard.get_count() << " fq=" << fetch_queue.size()
                    << " icache_miss_rem=" << icache_miss_remaining
#ifdef ENABLE_AXI_CONTENTION
                    << " icache_axi_pending=" << icache_axi_pending
#endif
                    << "\n" << std::hex << "  rob head: pc=" << scoreboard.get_head().pc << " fu=" << std::dec << (int)scoreboard.get_head().fu
                    << " ready=" << scoreboard.get_head().ready << " rd=" << (int)scoreboard.get_head().rd << " idx=" << scoreboard.get_head_index()
                    << " | busy: mul=" << mul_fu.busy << " div=" << div_fu.busy << " dmiss=" << dcache_miss_fu_any_busy()
                    << " lhit=" << load_hit_any_busy() << " fpu=" << fpu_any_busy() << " csrw=" << pending_csr_write.valid
                    << " store_drain=" << store_drain_remaining
                    << "\n" << std::hex << "  mip=" << csr.mip << " mstatus=" << csr.mstatus << " mcause=" << csr.mcause
                    << " scause=" << csr.scause << " sepc=" << csr.sepc << " satp=" << csr.satp << std::dec << std::endl;
          printStats();
          sc_core::sc_stop();
          break;
        }
      }
    }



    // --- Pipeline Trace Recording ---
    // Record the state of every pipeline stage for visualization.
    // Only record up to trace_limit entries to bound memory usage.
    {
      PipelineTraceEntry te;
      te.cycle = stats.cycles;
      te.pc_pcgen = pcgen_fetch_next.valid ? pcgen_fetch_next.pc : 0;
      te.pc_fetch = pcgen_fetch_reg.valid ? pcgen_fetch_reg.pc : 0;
      te.pc_id = fetch_id_reg.valid ? fetch_id_reg.pc : 0;
      te.pc_issue = id_issue_reg.valid ? id_issue_reg.pc : 0;
      te.pc_ex = issue_ex_reg.valid ? issue_ex_reg.pc : 0;
      te.pc_commit = committed_pc_this_cycle;
      te.pcgen_valid = pcgen_fetch_next.valid;
      te.fetch_valid = pcgen_fetch_reg.valid;
      te.id_valid = fetch_id_reg.valid;
      te.issue_valid = id_issue_reg.valid;
      te.ex_valid = issue_ex_reg.valid;
      te.commit_valid = commit_count_this_cycle;
      te.is_stall_pcgen = stall_pcgen;
      te.is_stall_fetch = stall_fetch;
      te.is_stall_issue = stall_issue;
      te.is_flush = this_cycle_flush;

      if (pipeline_trace.size() < trace_limit) {
        pipeline_trace.push_back(te);
      } else {
        pipeline_trace[trace_idx] = te;
      }
      trace_idx = (trace_idx + 1) % trace_limit;
    }

    // End of program: everything is empty and nothing is being fetched.
    // Not in the first 100 cycles, after a flush or bubble, or in WFI, where
    // the pipeline is empty only for a moment.
    if (stats.cycles > 100 && !this_cycle_flush && !this_cycle_bubble && !wfi_stall &&
        !pcgen_fetch_reg.valid &&
        !pcgen_fetch_next
             .valid &&
        !fetch_id_reg.valid &&
        !id_issue_reg.valid && !issue_ex_reg.valid && scoreboard.is_empty()) {

      std::cout << "Pipeline Empty & ROB Empty. Stopping Simulation."
                << std::endl;
      std::cout << "  mcause: 0x" << std::hex << csr.mcause << " | mepc: 0x"
                << csr.mepc << " | mtval: 0x" << csr.mtval << " | mstatus: 0x"
                << csr.mstatus << std::dec << std::endl;
      printStats();
      sc_core::sc_stop();
      break;
    }

    prev_cycle_flush = this_cycle_flush;
  }
}

// =============================================================================
// PCGen Stage (Program Counter Generation)
// =============================================================================

void CPURV64P6_Cycle::PCGen_stage() {
  // 1. Check for Flush/Redirect from EX Stage (Highest Priority)
  // If a branch/jump misprediction or exception occurred, we must redirect the
  // PC immediately.
  if (flush_pipeline) {
    next_pc = pc_redirect_target;
    flush_pipeline = false;
    pc_redirect_valid = false;
    trap_pending = false; // Trap redirect consumed
    // A mispredict redirect costs the same one-cycle bubble as a predicted
    // taken branch (BUGS.md B6). Only branch/jump mispredicts pay it; traps and
    // interrupts also come through here but were never checked against RTL.
    // VP_NO_B6_BUBBLE turns it off for comparison.
    { static const bool no_b6 = std::getenv("VP_NO_B6_BUBBLE") != nullptr;
      taken_redirect_bubble = flush_is_branch_mispredict && !no_b6; }
    flush_is_branch_mispredict = false;
    pcgen_fetch_next.valid = false;
    
    // Decoupled frontend: flush instruction fetch queue and pipeline stages
    fetch_queue.clear();
    fetch_id_next.valid = false;
    id_issue_next.valid = false;
    issue_ex_next.valid = false;
    return;
  }

  if (wfi_stall) {
    stall_fetch = true;
    stall_pcgen = true;
    pcgen_fetch_next.valid = false;
    return;
  }

  // 2. Stall Check
  // Decoupled frontend: stall PCGen if instruction queue is full
  if (fetch_queue.size() >= FETCH_QUEUE_CAPACITY) {
    stall_pcgen = true;
    return;
  }

  // If a structural hazard or backpressure exists (e.g., ROB full), do not
  // update the PC.
  if (stall_pcgen) {
    // next_pc is kept, so the same PC goes out once the stall clears.
    return;
  }

  // Taken-branch redirect bubble: a correctly-predicted taken branch/jump costs
  // one fetch cycle to steer the frontend to the target (CVA6 BTB redirect
  // latency). Consume it here as a one-cycle bubble; next_pc already = target.
  if (taken_redirect_bubble) {
    taken_redirect_bubble = false;
    pcgen_fetch_next.valid = false;
    stats.stalls++;
    return;
  }

  // 3. Normal Operation
  uint64_t current_pc = next_pc;
  pcgen_fetch_next.pc = current_pc;
  pcgen_fetch_next.valid = true;

  // Legacy predictor (VP_BP=legacy). With the default CVA6 rules prediction
  // happens in Fetch instead, in cva6_predict().
  uint32_t btb_idx = (current_pc >> 2) % 32;
  uint32_t bht_idx = (current_pc >> 2) % 128;

  bool predict_taken = false;
  uint64_t pt_target = 0;

  if (!bp_cva6 && btb[btb_idx].valid && btb[btb_idx].tag == current_pc) {
    if (btb[btb_idx].is_return) {
      if (!ras.empty()) {
        pt_target = ras.back();
        ras.pop_back(); // Speculatively pop
        predict_taken = true;
      }
    } else if (bht[bht_idx] >= 2) {
      pt_target = btb[btb_idx].target;
      predict_taken = true;
    }
  }

  pcgen_fetch_next.predicted_taken = predict_taken;
  pcgen_fetch_next.predicted_target = pt_target;

  if (predict_taken) {
    next_pc = pt_target;
    taken_redirect_bubble = true; // charge 1 fetch bubble to redirect to target
  } else {
    next_pc = current_pc + 4; // Default increment
  }
}

// =============================================================================
// Fetch Stage
// =============================================================================

void CPURV64P6_Cycle::Fetch_stage() {
  fetch_pair.valid = false;
  // Flush: cancel pending I$ miss and inject bubble.
  if (flush_pipeline) {
    icache_miss_remaining = 0;
#ifdef ENABLE_AXI_CONTENTION
    // Drop an in-flight I$ refill; its result is thrown away.
    if (icache_axi_pending) {
      axi_top->ack(AxiM::ICACHE);
      icache_axi_pending = false;
    }
#endif
    fetch_id_next.valid = false;
    return;
  }

  // Decoupled frontend: stall Fetch if instruction queue is full
  if (fetch_queue.size() >= FETCH_QUEUE_CAPACITY) {
    stall_fetch = true;
    return;
  }

  if (stall_fetch) {
    return; // Retain current output state
  }

  if (!pcgen_fetch_reg.valid) {
    fetch_id_next.valid = false;
    return;
  }

  // --- I$ miss penalty countdown ---
  // While counting down, hold the PC (stall_pcgen) and inject bubbles
  // downstream. When the counter reaches 0 we fall through and re-fetch (the
  // cache line is now warm).
#ifdef ENABLE_AXI_CONTENTION
  // AXI mode: an in-flight I$ refill completes when the arbiter+slave return
  // the read. Poll done(); on completion, ack and fall through to re-fetch.
  if (icache_axi_pending) {
    if (axi_top->done(AxiM::ICACHE)) {
#ifdef ENABLE_AXI_PORT
      if (axi_top->error(AxiM::ICACHE))
        logger->warn("AXI error response on I$ refill of {:#x}", axi_top->line_addr(AxiM::ICACHE));
      icache.fill(icache_refill_va, axi_top->line(AxiM::ICACHE));
#endif
      axi_top->ack(AxiM::ICACHE);
      icache_axi_pending = false;
      // fall through: cache line now warm, re-fetch this cycle
    } else {
      stats.icache_miss_cycles++;
      stall_pcgen = true;
      fetch_id_next.valid = false;
      return;
    }
  }
#else
  if (icache_miss_remaining > 0) {
    icache_miss_remaining--;
    stats.icache_miss_cycles++;
    stall_pcgen = true;
    fetch_id_next.valid = false;
    return;
  }
#endif

  uint64_t current_pc = pcgen_fetch_reg.pc;
  uint32_t instr = 0;

  // ITLB: translate the fetch address when sv39 is on and we are not in M-mode.
  uint64_t fetch_pa = current_pc;
  {
    auto tr = mmu->translate(current_pc, csr, MMU::FETCH);
    if (tr.fault) {
      // A fetch fault is only architectural if this fetch is on the committed
      // path. CVA6 carries the fault down the pipeline and drops it if an older
      // branch mispredicted; here it is taken at Fetch, so hold until every
      // older instruction has resolved (front end drained). Without this a
      // wrong-path fetch to a garbage BTB/RAS target (CVA6's BTB is tagless)
      // raises a real trap and corrupts CSR state.
      if (!fetch_fault_nonspeculative()) {
        stall_pcgen = true;
        fetch_id_next.valid = false;
        return;
      }
      // Instruction page fault: redirect to trap handler.
      // tval = faulting virtual address (current_pc) per RISC-V spec.
      uint64_t tvec =
          csr.take_exception(tr.fault_cause, current_pc, current_pc);
      pc_redirect_target = tvec;
      pc_redirect_valid = true;
      flush_pipeline = true;
      trap_pending = true;
      fetch_id_next.valid = false;
      return;
    }
    if (tr.stall_cycles > 0) {
      // ITLB miss: add PTW latency to the I$ miss countdown.
      icache_miss_remaining += tr.stall_cycles;
      stats.itlb_miss_cycles += static_cast<uint64_t>(tr.stall_cycles);
      stall_pcgen = true;
      fetch_id_next.valid = false;
      return;
    }
    fetch_pa = tr.paddr;
    if (!csr.pmp_check(fetch_pa, 4, false, true)) {
      if (!fetch_fault_nonspeculative()) {
        stall_pcgen = true;
        fetch_id_next.valid = false;
        return;
      }
      uint64_t tvec =
          csr.take_exception(CAUSE::INSTR_ACCESS, current_pc, current_pc);
      pc_redirect_target = tvec;
      pc_redirect_valid = true;
      flush_pipeline = true;
      trap_pending = true;
      fetch_id_next.valid = false;
      return;
    }
  }

#ifdef ENABLE_AXI_PORT
  if (!is_cacheable(fetch_pa)) {
    // An uncached fetch is a real bus read, so a wrong path one is never sent.
    // Wait until the fetch is certain.
    if (!fetch_fault_nonspeculative()) {
      stall_pcgen = true;
      fetch_id_next.valid = false;
      return;
    }
    if (!axi_top->addr_fits(fetch_pa)) { // nothing there on this bus
      uint64_t tvec = csr.take_exception(CAUSE::INSTR_ACCESS, current_pc, current_pc);
      pc_redirect_target = tvec;
      pc_redirect_valid = true;
      flush_pipeline = true;
      trap_pending = true;
      fetch_id_next.valid = false;
      return;
    }
    //like cva6 the code from outside the cacheable region is fetched directly from memory, without going through the I$.
    uint64_t dw = axi_blocking_read(fetch_pa & ~7ULL, 8);
    uint64_t off = fetch_pa & 7;
    uint32_t lo = (dw >> (off * 8)) & 0xFFFF;
    uint32_t hi = 0;
    if ((lo & 3) == 3) {                       // 32-bit instruction
      if (off <= 4) {
        hi = (dw >> (8 * (off + 2))) & 0xFFFF;
      } else {                                 // off == 6: upper half is in the next 8 bytes
        const uint64_t nva = current_pc + 2;
        uint64_t npa = fetch_pa + 2;
        if ((nva & 0xFFF) == 0) {              // and on the next page
          auto tr2 = mmu->translate(nva, csr, MMU::FETCH);
          if (tr2.fault) {
            if (!fetch_fault_nonspeculative()) {
              stall_pcgen = true;
              fetch_id_next.valid = false;
              return;
            }
            uint64_t tvec = csr.take_exception(tr2.fault_cause, current_pc, nva);
            pc_redirect_target = tvec;
            pc_redirect_valid = true;
            flush_pipeline = true;
            trap_pending = true;
            fetch_id_next.valid = false;
            return;
          }
          npa = tr2.paddr;
        }
        hi = axi_blocking_read(npa & ~7ULL, 8) & 0xFFFF;
      }
    }
    instr = lo | (hi << 16);
    axi_uncached_fetches++;
  } else
  {
    // Instructions come from the I$ data. A missing line is refilled over
    // AXI. A 32-bit instruction at the end of a line also needs the next line.
    auto start_refill = [&](uint64_t va, uint64_t pa) {
      axi_top->request(AxiM::ICACHE, pa);
      icache_axi_pending = true;
      icache_refill_va = va;
      stats.icache_miss_cycles++;
      stall_pcgen = true;
      fetch_id_next.valid = false;
    };
    trace_icache_access(current_pc);
    bool ihit = icache.access(current_pc); // I$ indexed by VA (VIPT)
    if (!ihit) stats.icache_misses++;
    const uint8_t *l0 = ihit ? icache.line_data(current_pc) : nullptr;
    if (!l0) { start_refill(current_pc, fetch_pa); return; }
    const uint64_t ILB = icache.line_bytes();
    const uint64_t off = current_pc & (ILB - 1);
    uint32_t lo = l0[off] | (static_cast<uint32_t>(l0[off + 1]) << 8);
    uint32_t hi = 0;
    if ((lo & 3) == 3) {
      if (off + 4 <= ILB) {
        hi = l0[off + 2] | (static_cast<uint32_t>(l0[off + 3]) << 8);
      } else {
        const uint64_t nva = current_pc + 2;
        uint64_t npa = fetch_pa + 2;
        if ((nva & 0xFFF) == 0) { // the second half is on the next page
          auto tr2 = mmu->translate(nva, csr, MMU::FETCH);
          if (tr2.fault) {
            if (!fetch_fault_nonspeculative()) {
              stall_pcgen = true;
              fetch_id_next.valid = false;
              return;
            }
            uint64_t tvec = csr.take_exception(tr2.fault_cause, current_pc, nva);
            pc_redirect_target = tvec;
            pc_redirect_valid = true;
            flush_pipeline = true;
            trap_pending = true;
            fetch_id_next.valid = false;
            return;
          }
          npa = tr2.paddr;
        }
        bool h2 = icache.access(nva);
        if (!h2) stats.icache_misses++;
        const uint8_t *l1 = h2 ? icache.line_data(nva) : nullptr;
        if (!l1) { start_refill(nva, npa); return; }
        hi = l1[0] | (static_cast<uint32_t>(l1[1]) << 8);
      }
    }
    instr = lo | (hi << 16);
  }
#else
  if (!fetch_instruction(fetch_pa, instr)) {
    fetch_id_next.valid = false;
    fetch_id_next.is_compressed = false;
    return;
  }

  // --- I$ hit/miss check ---
  trace_icache_access(current_pc);
  if (!icache.access(current_pc)) { // I$ indexed by VA (VIPT)
    stats.icache_misses++;
#ifdef ENABLE_AXI_CONTENTION
    // Post the refill through the shared AXI port; latency (incl. contention
    // behind a D$ miss) emerges from the arbiter + slave, not a flat counter.
    axi_top->request(AxiM::ICACHE, fetch_pa);
    icache_axi_pending = true;
#else
    icache_miss_remaining = icache_miss_penalty - 1;
#endif
    stats.icache_miss_cycles++;
    stall_pcgen = true;
    fetch_id_next.valid = false;
    return;
  }
#endif

  // --- I$ hit: deliver instruction to ID stage ---
  bool is_c = (instr & 0x3) != 0x3;
  fetch_id_next.pc = current_pc;
  fetch_id_next.instr = instr;
  fetch_id_next.is_compressed = is_c;
  fetch_id_next.valid = true;
  fetch_id_next.predicted_taken = pcgen_fetch_reg.predicted_taken;
  fetch_id_next.predicted_target = pcgen_fetch_reg.predicted_target;

  if (bp_cva6) {
    // CVA6 scans the instruction as it leaves the I$ and redirects PCGen.
    // Fetch runs before PCGen here, so the redirect takes effect this cycle,
    // and a taken prediction still costs the one-cycle bubble (BUGS.md B2).
    uint64_t tgt = 0;
    bool taken = cva6_predict(current_pc, instr, is_c, tgt);
    fetch_id_next.predicted_taken = taken;
    fetch_id_next.predicted_target = taken ? tgt : 0;
    if (taken) {
      next_pc = tgt;
      taken_redirect_bubble = true;
    } else if (is_c) {
      next_pc -= 2;
    }
    // CVA6 fetches 32 bits a cycle. A 16-bit instruction in the upper half of
    // the word this one ended in arrives together with it.
    const uint64_t npc = current_pc + (is_c ? 2 : 4);
    if (cva6_timing && !taken && (npc & 3) == 2 && (npc >> 12) == (current_pc >> 12) &&
        fetch_queue.size() + 2 <= FETCH_QUEUE_CAPACITY) {
      uint32_t half = 3; // 3: not a 16-bit instruction
#ifdef ENABLE_AXI_PORT
      if (is_cacheable(fetch_pa)) {
        if (const uint8_t *l = icache.line_data(npc)) {
          const uint64_t o = npc & (icache.line_bytes() - 1);
          half = l[o] | (static_cast<uint32_t>(l[o + 1]) << 8);
        }
      }
#else
      uint32_t word = 0;
      if (npc / icache.line_bytes() == current_pc / icache.line_bytes() &&
          fetch_instruction(fetch_pa + (npc - current_pc), word))
        half = word & 0xFFFF;
#endif
      if ((half & 3) != 3) {
        uint64_t tgt2 = 0;
        const bool taken2 = cva6_predict(npc, half, true, tgt2);
        fetch_pair = {true, npc, half, taken2, taken2 ? tgt2 : 0};
        if (taken2) {
          next_pc = tgt2;
          taken_redirect_bubble = true;
        } else {
          next_pc = npc + 2;
        }
      }
    }
    return;
  }

  if (is_c && !pcgen_fetch_reg.predicted_taken)
    next_pc -= 2;
}

bool CPURV64P6_Cycle::cva6_is_return(uint32_t instr, bool is_c) {
  if (!is_c) {
    uint32_t rd = (instr >> 7) & 31, rs1 = (instr >> 15) & 31;
    return (instr & 0x7F) == 0x67 && (rs1 == 1 || rs1 == 5) && rs1 != rd;
  }
  uint32_t rs1 = (instr >> 7) & 31;
  bool c_jr = (instr & 3) == 2 && ((instr >> 13) & 7) == 4 &&
              ((instr >> 2) & 31) == 0 && !((instr >> 12) & 1);
  return c_jr && (rs1 == 1 || rs1 == 5);
}

// CVA6 frontend.sv + instr_scan.sv prediction for one fetched instruction.
bool CPURV64P6_Cycle::cva6_predict(uint64_t pc, uint32_t instr, bool is_c,
                                   uint64_t &target) {
  auto sext = [](uint64_t v, int bits) {
    return static_cast<int64_t>(v << (64 - bits)) >> (64 - bits);
  };
  bool branch = false, jump = false, jalr = false, call = false;
  bool ret = cva6_is_return(instr, is_c);
  int64_t imm = 0;
  if (!is_c) {
    uint32_t op = instr & 0x7F, rd = (instr >> 7) & 31;
    if (op == 0x63) {
      branch = true;
      imm = sext((((instr >> 31) & 1) << 12) | (((instr >> 7) & 1) << 11) |
                 (((instr >> 25) & 0x3F) << 5) | (((instr >> 8) & 0xF) << 1), 13);
    } else if (op == 0x6F) {
      jump = true;
      imm = sext((((instr >> 31) & 1) << 20) | (((instr >> 12) & 0xFF) << 12) |
                 (((instr >> 20) & 1) << 11) | (((instr >> 21) & 0x3FF) << 1), 21);
    } else if (op == 0x67) {
      jalr = !ret;
    }
    call = (op == 0x6F || op == 0x67) && (rd == 1 || rd == 5);
  } else {
    uint32_t q = instr & 3, f3 = (instr >> 13) & 7;
    if (q == 1 && f3 == 5) {                       // c.j
      jump = true;
      imm = sext((((instr >> 12) & 1) << 11) | (((instr >> 8) & 1) << 10) |
                 (((instr >> 9) & 3) << 8) | (((instr >> 6) & 1) << 7) |
                 (((instr >> 7) & 1) << 6) | (((instr >> 2) & 1) << 5) |
                 (((instr >> 11) & 1) << 4) | (((instr >> 3) & 7) << 1), 12);
    } else if (q == 1 && (f3 == 6 || f3 == 7)) {   // c.beqz / c.bnez
      branch = true;
      imm = sext((((instr >> 12) & 1) << 8) | (((instr >> 5) & 3) << 6) |
                 (((instr >> 2) & 1) << 5) | (((instr >> 10) & 3) << 3) |
                 (((instr >> 3) & 3) << 1), 9);
    } else if (q == 2 && f3 == 4 && ((instr >> 2) & 31) == 0) {
      if ((instr >> 12) & 1) { jalr = true; call = true; }  // c.jalr
      else if (!ret) jalr = true;                           // c.jr (not ra)
    }
  }

  bool taken = false;
  if (branch) {
    const auto &e = c6_bht[(pc >> 1) % 128];
    taken = e.valid ? ((e.ctr >> 1) & 1) : (imm < 0);
    if (taken) target = pc + imm;
  } else if (jump) {
    taken = true;
    target = pc + imm;
  } else if (ret) {
    if (c6_ras[0].valid) { taken = true; target = c6_ras[0].ra; }
  } else if (jalr) {
    const auto &b = c6_btb[(pc >> 1) % 32];
    if (b.valid) { taken = true; target = b.target; }
  }

  {
    // Debug: VP_BP_MASK bit0 cond, bit1 jal, bit2 return, bit3 jalr -> never predict that kind taken.
    static const int mask = [] { const char *e = std::getenv("VP_BP_MASK"); return e ? std::atoi(e) : 0; }();
    if (mask && taken && ((branch && (mask & 1)) || (jump && (mask & 2)) || (ret && (mask & 4)) || (jalr && (mask & 8))))
      taken = false;
  }

  // RAS update at prediction time (ras.sv): pop on a predicted return,
  // push the link address on a call; both at once replaces the top.
  bool pop = ret && c6_ras[0].valid;
  uint64_t link = pc + (is_c ? 2 : 4);
  if (pop && call) {
    c6_ras[0] = {true, link};
  } else if (call) {
    c6_ras[1] = c6_ras[0];
    c6_ras[0] = {true, link};
  } else if (pop) {
    c6_ras[0] = c6_ras[1];
    c6_ras[1] = {false, 0};
  }
  return taken;
}

// True when no older instruction can still redirect the front end: every stage
// between Fetch and Commit-bound execution is empty, so a fetch fault here is on
// the architectural path.
bool CPURV64P6_Cycle::fetch_fault_nonspeculative() const {
  return fetch_queue.empty() && !fetch_id_reg.valid && !id_issue_reg.valid &&
         !id_issue_next.valid && !issue_ex_reg.valid && !issue_ex_next.valid;
}

bool CPURV64P6_Cycle::fetch_instruction(uint64_t addr, uint32_t &data) {
  if (dmi_ptr_valid && addr >= dmi_start_addr && (addr + 4) <= dmi_end_addr) {
    std::memcpy(&data, dmi_ptr + (addr - dmi_start_addr), 4);
    return true;
  }

  tlm::tlm_generic_payload trans;
  sc_core::sc_time delay = sc_core::SC_ZERO_TIME;

  trans.set_command(tlm::TLM_READ_COMMAND);
  trans.set_address(addr);
  trans.set_data_ptr(reinterpret_cast<unsigned char *>(&data));
  trans.set_data_length(4);
  trans.set_streaming_width(4);
  trans.set_byte_enable_ptr(nullptr);
  trans.set_dmi_allowed(false);
  trans.set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);

  instr_bus->b_transport(trans, delay);

  if (trans.is_response_error())
    return false;

  if (trans.is_dmi_allowed()) {
    tlm::tlm_dmi dmi_data;
    if (instr_bus->get_direct_mem_ptr(trans, dmi_data)) {
      dmi_ptr_valid = true;
      dmi_ptr = dmi_data.get_dmi_ptr();
      dmi_start_addr = dmi_data.get_start_address();
      dmi_end_addr = dmi_data.get_end_address();
    }
  }
  return true;
}

// =============================================================================
// ID Stage (Decode)
// =============================================================================

void CPURV64P6_Cycle::ID_stage() {
  if (flush_pipeline) {
    id_issue_next.valid = false;
    return;
  }

  if (stall_issue) {
    return; // Hold current state
  }

  if (!fetch_id_reg.valid) {
    id_issue_next.valid = false;
    return;
  }

  uint32_t instr = fetch_id_reg.instr;
  id_issue_next.pc = fetch_id_reg.pc;
  id_issue_next.instr = instr;
  id_issue_next.funct7 = 0;
  id_issue_next.imm = 0;
  id_issue_next.is_illegal = false;

  id_issue_next.predicted_taken = fetch_id_reg.predicted_taken;
  id_issue_next.predicted_target = fetch_id_reg.predicted_target;
  id_issue_next.is_ras_call = false;
  id_issue_next.is_ras_return = false;

  // =========================================================================
  // Compressed (C-extension) Instruction Expansion
  // Expand 16-bit instruction to equivalent 32-bit decoded fields so that the
  // Issue and EX stages need no knowledge of compressed encoding.
  // =========================================================================
  if (fetch_id_reg.is_compressed) {
    id_issue_next.is_compressed = true;

    // Use lower 16 bits; upper bits may contain the next instruction's bytes
    uint16_t ci = static_cast<uint16_t>(instr & 0xFFFF);
    c_inst->setInstr(static_cast<uint32_t>(ci));
    op_C_Codes c_deco = c_inst->decode();

    switch (c_deco) {
    // -- Quadrant 0 ----------------------------------------------------
    case OP_C_ADDI4SPN: {
      // ADDI rd', x2, nzuimm: nzuimm=0 is illegal (spec 16.3)
      int64_t addi4spn_imm = static_cast<int64_t>(c_inst->get_imm_ADDI4SPN());
      if (addi4spn_imm == 0) {
        id_issue_next.is_illegal = true;
        id_issue_next.valid = true;
        return;
      }
      id_issue_next.opcode = 0x13;
      id_issue_next.funct3 = 0;
      id_issue_next.rd = c_inst->get_rdp();
      id_issue_next.rs1 = 2;
      id_issue_next.rs2 = 0;
      id_issue_next.imm = addi4spn_imm;
      break;
    }
    case OP_C_LW:
      // LW rd', offset(rs1')
      id_issue_next.opcode = 0x03;
      id_issue_next.funct3 = 2;
      id_issue_next.rd = c_inst->get_rdp();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_L());
      break;
    case OP_C_LD:
      // LD rd', offset(rs1')  [RV64; also covers C.FLW in RV64 decoded as LD]
      id_issue_next.opcode = 0x03;
      id_issue_next.funct3 = 3;
      id_issue_next.rd = c_inst->get_rdp();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_CL());
      break;
    case OP_C_SW:
      // SW rs2', offset(rs1')
      id_issue_next.opcode = 0x23;
      id_issue_next.funct3 = 2;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = c_inst->get_rs2p();
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_L());
      break;
    case OP_C_SD:
      // SD rs2', offset(rs1')  [RV64; also covers C.FSW in RV64 decoded as SD]
      id_issue_next.opcode = 0x23;
      id_issue_next.funct3 = 3;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = c_inst->get_rs2p();
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_CL());
      break;
    case OP_C_FLD:
      // FLD rd', offset(rs1')
      id_issue_next.opcode = 0x07;
      id_issue_next.funct3 = 3;
      id_issue_next.rd = c_inst->get_rdp();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_CL());
      break;
    case OP_C_FSD:
      // FSD rs2', offset(rs1')
      id_issue_next.opcode = 0x27;
      id_issue_next.funct3 = 3;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = c_inst->get_rs2p();
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_CL());
      break;

    // -- Quadrant 1 ----------------------------------------------------
    case OP_C_NOP:
      // NOP -> ADDI x0, x0, 0
      id_issue_next.opcode = 0x13;
      id_issue_next.funct3 = 0;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = 0;
      id_issue_next.rs2 = 0;
      id_issue_next.imm = 0;
      break;
    case OP_C_ADDI:
      // ADDI rd, rd, nzimm
      id_issue_next.opcode = 0x13;
      id_issue_next.funct3 = 0;
      id_issue_next.rd = c_inst->get_rs1(); // bits[11:7] = rd
      id_issue_next.rs1 = c_inst->get_rs1();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_ADDI());
      break;
    case OP_C_ADDIW:
      // ADDIW rd, rd, imm  [RV64: C.JAL maps here in RV64]
      id_issue_next.opcode = 0x1B;
      id_issue_next.funct3 = 0;
      id_issue_next.rd = c_inst->get_rs1();
      id_issue_next.rs1 = c_inst->get_rs1();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_ADDI());
      break;
    case OP_C_LI:
      // ADDI rd, x0, imm
      id_issue_next.opcode = 0x13;
      id_issue_next.funct3 = 0;
      id_issue_next.rd = c_inst->get_rs1();
      id_issue_next.rs1 = 0;
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_ADDI());
      break;
    case OP_C_ADDI16SP: {
      // Distinguishing C.ADDI16SP (rd==x2) from C.LUI (rd!=x2)
      uint32_t rd_f = (ci >> 7) & 0x1F;
      if (rd_f == 2) {
        // ADDI x2, x2, nzimm
        id_issue_next.opcode = 0x13;
        id_issue_next.funct3 = 0;
        id_issue_next.rd = 2;
        id_issue_next.rs1 = 2;
        id_issue_next.rs2 = 0;
        id_issue_next.imm = static_cast<int64_t>(
            static_cast<int32_t>(c_inst->get_imm_ADDI16SP()));
      } else {
        // LUI rd, nzimm
        id_issue_next.opcode = 0x37;
        id_issue_next.rd = rd_f;
        id_issue_next.rs1 = 0;
        id_issue_next.rs2 = 0;
        id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_LUI());
      }
      break;
    }
    case OP_C_SRLI: {
      // SRLI rd', rd', shamt
      uint32_t shamt = (((ci >> 12) & 1) << 5) | ((ci >> 2) & 0x1F);
      id_issue_next.opcode = 0x13;
      id_issue_next.funct3 = 5;
      id_issue_next.rd = c_inst->get_rs1p();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(shamt); // SRLI: imm[10]=0
      break;
    }
    case OP_C_SRAI: {
      // SRAI rd', rd', shamt: imm[10]=1 signals arithmetic shift in 64-bit
      // SRLI/SRAI
      uint32_t shamt = (((ci >> 12) & 1) << 5) | ((ci >> 2) & 0x1F);
      id_issue_next.opcode = 0x13;
      id_issue_next.funct3 = 5;
      id_issue_next.rd = c_inst->get_rs1p();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(shamt | 0x400);
      break;
    }
    case OP_C_ANDI:
      // ANDI rd', rd', imm
      id_issue_next.opcode = 0x13;
      id_issue_next.funct3 = 7;
      id_issue_next.rd = c_inst->get_rs1p();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_ADDI());
      break;
    case OP_C_SUB:
      // SUB rd', rd', rs2'
      id_issue_next.opcode = 0x33;
      id_issue_next.funct3 = 0;
      id_issue_next.funct7 = 0x20;
      id_issue_next.rd = c_inst->get_rs1p();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = c_inst->get_rs2p();
      break;
    case OP_C_XOR:
      // XOR rd', rd', rs2'
      id_issue_next.opcode = 0x33;
      id_issue_next.funct3 = 4;
      id_issue_next.funct7 = 0;
      id_issue_next.rd = c_inst->get_rs1p();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = c_inst->get_rs2p();
      break;
    case OP_C_OR:
      // OR rd', rd', rs2'
      id_issue_next.opcode = 0x33;
      id_issue_next.funct3 = 6;
      id_issue_next.funct7 = 0;
      id_issue_next.rd = c_inst->get_rs1p();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = c_inst->get_rs2p();
      break;
    case OP_C_AND:
      // AND rd', rd', rs2'
      id_issue_next.opcode = 0x33;
      id_issue_next.funct3 = 7;
      id_issue_next.funct7 = 0;
      id_issue_next.rd = c_inst->get_rs1p();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = c_inst->get_rs2p();
      break;
    case OP_C_SUBW:
      // SUBW rd', rd', rs2'  [RV64]
      id_issue_next.opcode = 0x3B;
      id_issue_next.funct3 = 0;
      id_issue_next.funct7 = 0x20;
      id_issue_next.rd = c_inst->get_rs1p();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = c_inst->get_rs2p();
      break;
    case OP_C_ADDW:
      // ADDW rd', rd', rs2'  [RV64]
      id_issue_next.opcode = 0x3B;
      id_issue_next.funct3 = 0;
      id_issue_next.funct7 = 0;
      id_issue_next.rd = c_inst->get_rs1p();
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = c_inst->get_rs2p();
      break;
    case OP_C_J:
      // JAL x0, offset  (C.J: no link, rd=0)
      id_issue_next.opcode = 0x6F;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = 0;
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_J());
      break;
    case OP_C_BEQZ:
      // BEQ rs1', x0, offset
      id_issue_next.opcode = 0x63;
      id_issue_next.funct3 = 0;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = 0;
      id_issue_next.imm =
          static_cast<int64_t>(static_cast<int32_t>(c_inst->get_imm_CB()));
      break;
    case OP_C_BNEZ:
      // BNE rs1', x0, offset
      id_issue_next.opcode = 0x63;
      id_issue_next.funct3 = 1;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = c_inst->get_rs1p();
      id_issue_next.rs2 = 0;
      id_issue_next.imm =
          static_cast<int64_t>(static_cast<int32_t>(c_inst->get_imm_CB()));
      break;

    // -- Quadrant 2 ----------------------------------------------------
    case OP_C_SLLI: {
      // SLLI rd, rd, shamt
      uint32_t shamt = (((ci >> 12) & 1) << 5) | ((ci >> 2) & 0x1F);
      id_issue_next.opcode = 0x13;
      id_issue_next.funct3 = 1;
      id_issue_next.rd = c_inst->get_rs1();
      id_issue_next.rs1 = c_inst->get_rs1();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(shamt);
      break;
    }
    case OP_C_LWSP:
      // LW rd, offset(x2)
      id_issue_next.opcode = 0x03;
      id_issue_next.funct3 = 2;
      id_issue_next.rd = c_inst->get_rs1();
      id_issue_next.rs1 = 2;
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_LWSP());
      break;
    case OP_C_LDSP:
      // LD rd, offset(x2)  [RV64]
      id_issue_next.opcode = 0x03;
      id_issue_next.funct3 = 3;
      id_issue_next.rd = c_inst->get_rs1();
      id_issue_next.rs1 = 2;
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_LDSP());
      break;
    case OP_C_JR:
      // JALR x0, 0(rs1)
      id_issue_next.opcode = 0x67;
      id_issue_next.funct3 = 0;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = c_inst->get_rs1();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = 0;
      break;
    case OP_C_MV:
      // ADD rd, x0, rs2
      id_issue_next.opcode = 0x33;
      id_issue_next.funct3 = 0;
      id_issue_next.funct7 = 0;
      id_issue_next.rd = c_inst->get_rs1();
      id_issue_next.rs1 = 0;
      id_issue_next.rs2 = c_inst->get_rs2();
      break;
    case OP_C_EBREAK:
      // Map to EBREAK (opcode=0x73, imm=1)
      id_issue_next.opcode = 0x73;
      id_issue_next.funct3 = 0;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = 0;
      id_issue_next.rs2 = 0;
      id_issue_next.imm = 1;
      break;
    case OP_C_JALR:
      // JALR x1, 0(rs1): stores pc+2 in ra (handled in EX via is_compressed)
      id_issue_next.opcode = 0x67;
      id_issue_next.funct3 = 0;
      id_issue_next.rd = 1; // ra
      id_issue_next.rs1 = c_inst->get_rs1();
      id_issue_next.rs2 = 0;
      id_issue_next.imm = 0;
      break;
    case OP_C_ADD:
      // ADD rd, rd, rs2
      id_issue_next.opcode = 0x33;
      id_issue_next.funct3 = 0;
      id_issue_next.funct7 = 0;
      id_issue_next.rd = c_inst->get_rs1();
      id_issue_next.rs1 = c_inst->get_rs1();
      id_issue_next.rs2 = c_inst->get_rs2();
      break;
    case OP_C_SWSP:
      // SW rs2, offset(x2)
      id_issue_next.opcode = 0x23;
      id_issue_next.funct3 = 2;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = 2;
      id_issue_next.rs2 = c_inst->get_rs2();
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_CSS());
      break;
    case OP_C_SDSP:
      // SD rs2, offset(x2)  [RV64]
      id_issue_next.opcode = 0x23;
      id_issue_next.funct3 = 3;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = 2;
      id_issue_next.rs2 = c_inst->get_rs2();
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_CSDSP());
      break;
    case OP_C_FLDSP:
      // FLD rd, offset(x2)
      id_issue_next.opcode = 0x07;
      id_issue_next.funct3 = 3;
      id_issue_next.rd = c_inst->get_rs1();
      id_issue_next.rs1 = 2;
      id_issue_next.rs2 = 0;
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_LDSP());
      break;
    case OP_C_FSDSP:
      // FSD rs2, offset(x2)
      id_issue_next.opcode = 0x27;
      id_issue_next.funct3 = 3;
      id_issue_next.rd = 0;
      id_issue_next.rs1 = 2;
      id_issue_next.rs2 = c_inst->get_rs2();
      id_issue_next.imm = static_cast<int64_t>(c_inst->get_imm_CSDSP());
      break;
    default:
      // Unrecognized or unsupported compressed instruction (e.g. C.FSDSP,
      // C.FLD). Mark as illegal so Issue_stage raises ILLEGAL_INSTR trap.
      id_issue_next.is_illegal = true;
      id_issue_next.valid = true;
      return;
    }
    id_issue_next.valid = true;

    // Correct branch predictor if it incorrectly predicted a non-branch
    // compressed instruction as taken
    bool is_branch_instr =
        (id_issue_next.opcode == 0x63 || id_issue_next.opcode == 0x6F ||
         id_issue_next.opcode == 0x67);
    // CVA6 has no decode-stage check of the prediction (is_ctrl_flow_i is unused in
    // issue_stage.sv). Under VP_BP=cva6 a mis-scanned non-branch (c.ebreak looks like
    // c.jalr) flows on and the older branch's EX resolution flushes the wrong path;
    // flushing here would also wipe the older instruction Issue just dispatched.
    if (!bp_cva6 && !is_branch_instr && fetch_id_reg.predicted_taken) {
      pc_redirect_target =
          fetch_id_reg.pc + 2; // Compressed instructions are always 2 bytes
      pc_redirect_valid = true;
      flush_pipeline = true;
      flush_is_branch_mispredict = true;
      stats.flushes++;
      stats.branch_mispredicts++;
      stats.mp_alias++;
    }
    return;
  }

  // =========================================================================
  // Standard 32-bit Instruction Decode
  // =========================================================================
  id_issue_next.is_compressed = false;
  id_issue_next.opcode = instr & 0x7F;
  id_issue_next.funct3 = (instr >> 12) & 0x7;
  id_issue_next.rs1 = (instr >> 15) & 0x1F;
  id_issue_next.rs2 = (instr >> 20) & 0x1F;

  // Mask unused registers to prevent false data hazard stalls
  if (id_issue_next.opcode == 0x37 || id_issue_next.opcode == 0x17 ||
      id_issue_next.opcode == 0x6F) {
    id_issue_next.rs1 = 0;
    id_issue_next.rs2 = 0;
  } else if (id_issue_next.opcode == 0x13 || id_issue_next.opcode == 0x1B ||
             id_issue_next.opcode == 0x03 || id_issue_next.opcode == 0x07 || id_issue_next.opcode == 0x67 ||
             (id_issue_next.opcode == 0x73 &&
              !(((instr >> 25) & 0x7F) == 0x09 &&
                ((instr >> 12) & 0x7) == 0))) {
    id_issue_next.rs2 = 0;
  }

  id_issue_next.funct7 = (instr >> 25) & 0x7F;

  // Decode Destination Register (rd)
  // S-Type (Store) and B-Type (Branch) do not have a destination register.
  if (id_issue_next.opcode == 0x23 || id_issue_next.opcode == 0x27 || id_issue_next.opcode == 0x63) {
    id_issue_next.rd = 0;
  } else {
    id_issue_next.rd = (instr >> 7) & 0x1F;
  }

  // Detect function calls and returns for RAS
  if (id_issue_next.opcode == 0x6F || id_issue_next.opcode == 0x67) {
    bool is_call = (id_issue_next.rd == 1 || id_issue_next.rd == 5);
    bool is_ret = (id_issue_next.opcode == 0x67 &&
                   (id_issue_next.rs1 == 1 || id_issue_next.rs1 == 5) &&
                   id_issue_next.rs1 != id_issue_next.rd);
    id_issue_next.is_ras_call = is_call;
    id_issue_next.is_ras_return = is_ret;
  }

  // Decode Immediate Value (Sign-Extended)
  switch (id_issue_next.opcode) {
  case 0x13: // I-type ALU
  case 0x1B: // I-type ALU-32 (ADDIW)
  case 0x03: // Load
  case 0x07: // FP Load (FLW/FLD)
  case 0x67: // JALR
    id_issue_next.imm = static_cast<int64_t>(static_cast<int32_t>(instr) >> 20);
    break;
  case 0x23: // S-type
  case 0x27: // FP Store (FSW/FSD)
    id_issue_next.imm = static_cast<int64_t>(
        static_cast<int32_t>(((instr >> 25) << 5) | ((instr >> 7) & 0x1F))
            << 20 >>
        20);
    break;
  case 0x63: // B-type
    id_issue_next.imm = static_cast<int64_t>(
        static_cast<int32_t>(
            ((instr >> 31) << 12) | (((instr >> 7) & 1) << 11) |
            (((instr >> 25) & 0x3F) << 5) | (((instr >> 8) & 0xF) << 1))
            << 19 >>
        19);
    break;
  case 0x37: // LUI
  case 0x17: // AUIPC
    id_issue_next.imm =
        static_cast<int64_t>(static_cast<int32_t>(instr & 0xFFFFF000));
    break;
  case 0x6F: // JAL
    id_issue_next.imm = static_cast<int64_t>(
        static_cast<int32_t>(
            ((instr >> 31) << 20) | (((instr >> 12) & 0xFF) << 12) |
            (((instr >> 20) & 1) << 11) | (((instr >> 21) & 0x3FF) << 1))
            << 11 >>
        11);
    break;
  case 0x73: // SYSTEM
    id_issue_next.imm = static_cast<int64_t>(static_cast<int32_t>(instr) >> 20);
    break;
  default:
    id_issue_next.imm = 0;
  }

  id_issue_next.valid = true;

  // Correct branch predictor if it incorrectly predicted a non-branch
  // instruction as taken
  bool is_branch_instr =
      (id_issue_next.opcode == 0x63 || id_issue_next.opcode == 0x6F ||
       id_issue_next.opcode == 0x67);
  if (!bp_cva6 && !is_branch_instr && fetch_id_reg.predicted_taken) {
        pc_redirect_target = fetch_id_reg.pc + (fetch_id_reg.is_compressed ? 2 : 4);
    pc_redirect_valid = true;
    flush_pipeline = true;
    flush_is_branch_mispredict = true;
    stats.flushes++;
    stats.branch_mispredicts++;
    stats.mp_alias++;
  }
}

// =============================================================================
// Issue Stage (Dispatch / Register Read)
// =============================================================================

void CPURV64P6_Cycle::Issue_stage() {
  // When EX is replaying a load (partial store-buffer overlap), freeze
  // upstream.
  if (stall_ex) {
    stall_issue = true;
    issue_ex_next.valid = false;
    return;
  }

  stall_pcgen = false;
  stall_fetch = false;
  stall_issue = false;

  if (flush_pipeline) {
    issue_ex_next.valid = false;
    return;
  }

  if (!id_issue_reg.valid) {
    issue_ex_next.valid = false;
    return;
  }

  // --- Load->address dependency bubble (gather/pointer-chase, BUGS.md B9) ---
  // Consume any pending extra cycles from a load result feeding a load/store
  // address before dispatching this instruction.
  if (load_addr_extra > 0) {
    load_addr_extra--;
    stall_issue = true;
    issue_ex_next.valid = false;
    stats.stalls++;
    return;
  }

  // --- Functional unit classification (must precede structural hazard check)
  // --- For M-extension: funct3 0-3 = multiply family, funct3 4-7 =
  // divide/remainder family.
  FunctionalUnit fu = FunctionalUnit::ALU;
  {
    bool is_m = (id_issue_reg.funct7 == 0x01) &&
                (id_issue_reg.opcode == 0x33 || id_issue_reg.opcode == 0x3B);
    switch (id_issue_reg.opcode) {
    case 0x03:
    case 0x23:
    case 0x2F:
      fu = FunctionalUnit::LSU;
      break;
    case 0x63:
    case 0x6F:
    case 0x67:
      fu = FunctionalUnit::BRANCH;
      break;
    case 0x73:
      fu = FunctionalUnit::CSR;
      break;
    case 0x07:
    case 0x27:
    case 0x43:
    case 0x47:
    case 0x4B:
    case 0x4F:
    case 0x53:
      fu = FunctionalUnit::FPU;
      break;
    default:
      if (is_m)
        fu = (id_issue_reg.funct3 >= 4) ? FunctionalUnit::DIV
                                        : FunctionalUnit::MUL;
      break;
    }
  }

  bool writes_to_int_reg = true;
  if (fu == FunctionalUnit::FPU) {
    writes_to_int_reg = false;
    if (id_issue_reg.opcode == 0x53) {
      uint32_t f7 = id_issue_reg.funct7;
      if (f7 == 0x50 || f7 == 0x51 || f7 == 0x60 || f7 == 0x61 || f7 == 0x70 ||
          f7 == 0x71) {
        writes_to_int_reg = true;
      }
    }
  }
  bool writes_to_fp_reg = false;
  if (fu == FunctionalUnit::FPU) {
    writes_to_fp_reg = !writes_to_int_reg;
  }

  // --- Operand resolution with scoreboard forwarding (CVA6 rd_clobber path)
  // --- For each source register: if rd_clobber says it is busy, check whether
  // the producing scoreboard entry is already ready (EX ran before Issue this
  // cycle). If ready  -> forward the result directly; no stall needed. If not
  // yet ready -> stall until EX completes the producing instruction.
  uint64_t rs1_val = 0, rs2_val = 0;
  bool need_stall = false;

  bool reads_rs1_as_int = true;
  if (fu == FunctionalUnit::FPU) {
    reads_rs1_as_int = false;
    if (id_issue_reg.opcode == 0x07 || id_issue_reg.opcode == 0x27) {
      reads_rs1_as_int = true;
    } else if (id_issue_reg.opcode == 0x53) {
      uint32_t f7 = id_issue_reg.funct7;
      if (f7 == 0x68 || f7 == 0x69 || f7 == 0x78 || f7 == 0x79) {
        reads_rs1_as_int = true;
      }
    }
  }
  bool reads_rs2_as_int = (fu != FunctionalUnit::FPU);

  if (id_issue_reg.rs1 != 0 && reads_rs1_as_int) {
    const auto &clob = scoreboard.rd_clobber[id_issue_reg.rs1];
    if (clob.busy) {
      const auto &prod = scoreboard.get_entry(clob.trans_id);
      if (prod.ready) {
        rs1_val = prod.result;
        stats.forwarded_reads++;
      } else {
        need_stall = true;
      }
    } else {
      rs1_val = register_bank->getValue(id_issue_reg.rs1);
    }
  } else if (!reads_rs1_as_int) {
    const auto &clob = scoreboard.fp_clobber[id_issue_reg.rs1];
    if (clob.busy) {
      const auto &prod = scoreboard.get_entry(clob.trans_id);
      if (!prod.ready) {
        need_stall = true;
      } else {
        rs1_val = register_bank->getFPValue(id_issue_reg.rs1);
      }
    } else {
      rs1_val = register_bank->getFPValue(id_issue_reg.rs1);
    }
  }

  if (id_issue_reg.rs2 != 0 && reads_rs2_as_int) {
    const auto &clob = scoreboard.rd_clobber[id_issue_reg.rs2];
    if (clob.busy) {
      const auto &prod = scoreboard.get_entry(clob.trans_id);
      if (prod.ready) {
        rs2_val = prod.result;
        stats.forwarded_reads++;
      } else {
        need_stall = true;
      }
    } else {
      rs2_val = register_bank->getValue(id_issue_reg.rs2);
    }
  } else if (!reads_rs2_as_int) {
    const auto &clob = scoreboard.fp_clobber[id_issue_reg.rs2];
    if (clob.busy) {
      const auto &prod = scoreboard.get_entry(clob.trans_id);
      if (!prod.ready) {
        need_stall = true;
      } else {
        rs2_val = register_bank->getFPValue(id_issue_reg.rs2);
      }
    } else {
      rs2_val = register_bank->getFPValue(id_issue_reg.rs2);
    }
  }

  // Check rs3 for FMADD/FMSUB/FNMSUB/FNMADD instructions
  bool reads_rs3 =
      (id_issue_reg.opcode == 0x43 || id_issue_reg.opcode == 0x47 ||
       id_issue_reg.opcode == 0x4B || id_issue_reg.opcode == 0x4F);
  if (reads_rs3) {
    uint8_t rs3 = static_cast<uint8_t>((id_issue_reg.instr >> 27) & 0x1F);
    const auto &clob = scoreboard.fp_clobber[rs3];
    if (clob.busy) {
      const auto &prod = scoreboard.get_entry(clob.trans_id);
      if (!prod.ready) {
        need_stall = true;
      }
    }
  }

  // VP_WAW_BUBBLE selects the same-register rule (BUGS.md B12):
  //   0  old "shift bubble": stall a non-logical consumer of a shift in EX.
  //      Wrong in general (a shift into a different register is free on the
  //      RTL); kept only for comparison.
  //   1  default: extra cycle for back-to-back ALU/multiply writes to one rd.
  //   2  CVA6's general rule, wait while any uncommitted instruction writes
  //      the same rd. Worse overall because the load case is not right yet.
  const bool waw_bubble = (waw_mode == 1);
  const bool waw_clobber = (waw_mode == 2);
  if (waw_mode == 0 && issue_ex_reg.valid) {
    uint32_t ex_opcode = issue_ex_reg.instr & 0x7F;
    uint32_t ex_funct3 = (issue_ex_reg.instr >> 12) & 0x7;
    bool ex_is_shift = false;
    if (ex_opcode == 0x33 || ex_opcode == 0x3B || ex_opcode == 0x13 || ex_opcode == 0x1B) {
      if (ex_funct3 == 1 || ex_funct3 == 5) {
        ex_is_shift = true;
      }
    }
    if (ex_is_shift) {
      uint8_t ex_rd = issue_ex_reg.rd;
      if (ex_rd != 0) {
        if ((id_issue_reg.rs1 == ex_rd && reads_rs1_as_int) ||
            (id_issue_reg.rs2 == ex_rd && reads_rs2_as_int)) {
          // Check if consumer is a logical instruction (XOR=4, OR=6, AND=7)
          uint32_t op = id_issue_reg.opcode;
          uint32_t f3 = id_issue_reg.funct3;
          bool consumer_is_logical = (op == 0x33 || op == 0x3B || op == 0x13 || op == 0x1B) && 
                                     (f3 == 4 || f3 == 6 || f3 == 7);
          if (!consumer_is_logical) {
            need_stall = true;
          }
        }
      }
    }
  }

  // Mode 1. Two back-to-back ALU ops writing the same rd cost one extra cycle
  // on the RTL whether or not the second reads the first (add a0; add a0 runs
  // at 2 cycles/op). Same rd two apart, WAR, and RAW into another rd are free.
  {
    auto is_int_alu = [](uint32_t op) { return op == 0x33 || op == 0x3B || op == 0x13 || op == 0x1B; };
    // mul (funct3<4) counts as a producer (mul->add same rd = 3 cyc/op in RTL);
    // div/rem (funct3>=4) occupy EX for many cycles and are excluded.
    if (waw_bubble && issue_ex_reg.valid && is_int_alu(issue_ex_reg.instr & 0x7F) &&
        !(((issue_ex_reg.instr >> 25) & 0x7F) == 1 && ((issue_ex_reg.instr >> 12) & 0x7) >= 4) &&
        is_int_alu(id_issue_reg.opcode) && id_issue_reg.rd != 0 &&
        issue_ex_reg.rd == id_issue_reg.rd) {
      need_stall = true;
    }
    // multiply (2-cycle) -> same-rd ALU op: +1 after the multiply completes
    if (waw_bubble && mul_waw_rd > 0 && is_int_alu(id_issue_reg.opcode) &&
        id_issue_reg.rd == mul_waw_rd) {
      need_stall = true;
    }
  }

  // An instruction writing the same register (int or FP) as an FPU op still in
  // flight waits until that op commits (gen_check_waw_dependencies). On the
  // RTL a dependent same-register FP chain costs latency + 1. Not applied to
  // load producers, which makes load-heavy code worse (BUGS.md B12).
  // Known bug: rd != 0 also skips f0, which is a real FP register.
  {
    static const bool fpu_waw = [] { const char *e = std::getenv("VP_FPU_WAW"); return !(e && *e == '0'); }();
    if (fpu_waw && id_issue_reg.rd != 0 && (writes_to_int_reg || writes_to_fp_reg)) {
      const auto &clob = writes_to_fp_reg ? scoreboard.fp_clobber[id_issue_reg.rd]
                                          : scoreboard.rd_clobber[id_issue_reg.rd];
      if (clob.busy && clob.fu == FunctionalUnit::FPU) need_stall = true;
    }
  }

  // Mode 2, CVA6's rule (gen_check_waw_dependencies): wait while any
  // uncommitted instruction writes the same rd. Commit runs before Issue in a
  // cycle, so an entry committing this cycle has already cleared it.
  if (waw_clobber && writes_to_int_reg && id_issue_reg.rd != 0 &&
      scoreboard.rd_clobber[id_issue_reg.rd].busy) {
    need_stall = true;
  }

  // CSR RAW hazard: if previous instruction wrote a CSR that this one reads
  if (id_issue_reg.opcode == 0x73 && id_issue_reg.funct3 != 0) {
    uint16_t csr_addr = static_cast<uint16_t>(id_issue_reg.instr >> 20);
    if (pending_csr_write.valid && pending_csr_write.addr == csr_addr) {
      need_stall = true;
    }
  }

  // CSR/FPU RAW hazard: if previous instruction wrote an FPU CSR (fcsr, frm,
  // fflags) and this is an FPU instruction
  if (fu == FunctionalUnit::FPU) {
    if (pending_csr_write.valid &&
        (pending_csr_write.addr == 0x001 || pending_csr_write.addr == 0x002 ||
         pending_csr_write.addr == 0x003)) {
      need_stall = true;
    }
  }

  if (need_stall) {
    stall_issue = true;
    issue_ex_next.valid = false;
    stats.stalls++;
    return;
  }

  // Load result used as an address (pointer chase, gather; BUGS.md B9).
  // Loads mark their rd when they complete, ALU ops pass the mark on, and a
  // memory op whose base register is marked pays load_addr_penalty.
  {
    uint32_t op = id_issue_reg.opcode;
    uint8_t  rs1 = id_issue_reg.rs1, rd = id_issue_reg.rd;
    bool is_mem = (op == 0x03 || op == 0x23 || op == 0x07 || op == 0x27 || op == 0x2F);

    if (load_addr_penalty > 0 && is_mem && rs1 != 0 &&
        ((reg_load_tainted >> rs1) & 1u)) {
      // The detection cycle is already one stall, so the countdown adds the
      // remaining (penalty-1) to make the total extra latency == load_addr_penalty.
      load_addr_extra = load_addr_penalty - 1;
      stats.load_addr_events++;
      reg_load_tainted &= ~(1u << rs1); // charge once per produced address value
      stall_issue = true;
      issue_ex_next.valid = false;
      stats.stalls++;
      return;
    }

    // Taint propagation for the *next* instruction. Address arithmetic
    // (OP-IMM/OP, incl. word forms) that reads a tainted source keeps the taint;
    // any other non-load writer clears it. Loads taint rd at completion (EX).
    if (rd != 0) {
      bool is_addr_alu = (op == 0x13 || op == 0x33 || op == 0x1B || op == 0x3B);
      bool src_tainted = ((reg_load_tainted >> rs1) & 1u) ||
                         ((reg_load_tainted >> id_issue_reg.rs2) & 1u);
      if (is_addr_alu && src_tainted) {
        // Forward the taint as a single-use TOKEN: consume the source(s) so a
        // value loaded once and reused (e.g. a PIC/GOT base pointer) does not
        // keep re-tainting addresses. A genuine gather/chase re-loads each
        // iteration, so its token is re-created and keeps firing.
        reg_load_tainted &= ~(1u << rs1);
        reg_load_tainted &= ~(1u << id_issue_reg.rs2);
        reg_load_tainted |= (1u << rd);
      } else if (op != 0x03 && op != 0x07) { // not a load (loads taint in EX)
        reg_load_tainted &= ~(1u << rd);
      }
    }
  }

  // Structural hazards: the unit this instruction needs is still busy.
  // AMOs wait for a free miss slot like loads, although they never use one:
  // they access memory directly and get no refill timing.
  if ((fu == FunctionalUnit::MUL && mul_fu.busy) ||
      (fu == FunctionalUnit::DIV && div_fu.busy) ||
      // fpu_wrap.sv: FPnew accepts an op if its own op group is free, so add/mul
      // proceed while div/sqrt runs; a div/sqrt behind a busy div/sqrt goes into
      // the wrapper's hold register, and only later FPU ops stall (STALL state).
      // VP_FPU_LEGACY_BLOCK=1: old model (any FPU op waits for div/sqrt).
      (fu == FunctionalUnit::FPU && (fpu_pipe_full() || fpu_divsqrt_hold.busy ||
                                     (fpu_legacy_block() && fpu_divsqrt_fu.busy))) ||
      // FP loads (0x07) are classified as FPU but share the single LSU/D$ path,
      // so they must also wait for dcache_miss_fu: otherwise a second FP load
      // overwrites the in-flight miss and its scoreboard entry never completes.
      (id_issue_reg.opcode == 0x07 && dcache_miss_fu_full()) ||
      (fu == FunctionalUnit::LSU &&
       (id_issue_reg.opcode == 0x03 || id_issue_reg.opcode == 0x2F) &&
       (dcache_miss_fu_full() || load_hit_full()))) {
    stall_issue = true;
    issue_ex_next.valid = false;
    stats.stalls++;
    return;
  }

  // --- Store buffer speculative-queue full check ---
  // Only regular stores (0x23/0x27) need a spec buffer slot.
  // AMOs (0x2F) write directly to mem_intf at EX time for atomicity.
  if (id_issue_reg.opcode == 0x23 && store_buffer.is_full()) {
    stall_issue = true;
    issue_ex_next.valid = false;
    stats.stalls++;
    return;
  }

  // --- AMO (0x2F) store buffer drain stall ---
  // AMOs require absolute memory atomicity and order. They must stall in Issue
  // until the store buffer has completely drained to memory to prevent reading
  // or writing stale data.
  if (id_issue_reg.opcode == 0x2F && !store_buffer.is_empty()) {
    stall_issue = true;
    issue_ex_next.valid = false;
    stats.stalls++;
    return;
  }

  // SYSTEM instructions wait here until no multi-cycle unit is busy. A trap
  // flushes the scoreboard, and a miss, mul, div or FP result still in flight
  // would be lost (this crashed init). With all units idle, every older entry
  // is ready and the trap path commits them before the flush.
  if (id_issue_reg.opcode == 0x73) {
    bool multi_cycle_in_flight =
        dcache_miss_fu_any_busy() || mul_fu.busy || div_fu.busy || fpu_any_busy() ||
        load_hit_any_busy() || dmiss_tail_any_busy();
    if (multi_cycle_in_flight) {
      stall_issue = true;
      issue_ex_next.valid = false;
      stats.stalls++;
      return;
    }
  }

  // --- Scoreboard allocation (acts as issue FIFO / reorder buffer) ---
  int rob_idx = scoreboard.allocate();
  if (rob_idx < 0) {
    stall_issue = true;
    issue_ex_next.valid = false;
    stats.stalls++;
    return;
  }

  // --- Populate scoreboard entry metadata ---
  scoreboard[rob_idx].pc = id_issue_reg.pc;
  // AMOs (0x2F) write directly to mem_intf at EX time: they never use the
  // store buffer, so is_store must be false to prevent a spurious
  // commit_store() call.
  scoreboard[rob_idx].is_store =
      (id_issue_reg.opcode == 0x23 || id_issue_reg.opcode == 0x27);
  scoreboard[rob_idx].is_branch =
      (id_issue_reg.opcode == 0x63 || id_issue_reg.opcode == 0x6F ||
       id_issue_reg.opcode == 0x67);
  scoreboard[rob_idx].fu = fu;

  // --- Illegal Instruction Check ---
  if (id_issue_reg.is_illegal) {
    // Raise ILLEGAL_INSTR exception: trap handler will deal with it.
    // First, drain all older ready instructions so their register writes
    // are architecturally visible before the trap handler runs.
    while (scoreboard.head_ready()) {
      const auto &entry = scoreboard.get_head();
      if (entry.rd != 0) {
        register_bank->setValue(entry.rd, entry.result);
      }
      if (entry.is_store) {
        store_buffer.commit_store(scoreboard.get_head_index());
      }
      scoreboard.retire();
    }
    {
      uint64_t sb_addr, sb_data;
      int sb_size;
      while (store_buffer.drain_one(sb_addr, sb_data, sb_size)) {
        if (sb_size == 8)
          mem_intf->writeDataMem64(sb_addr, sb_data, sb_size);
        else
          mem_intf->writeDataMem(sb_addr, static_cast<uint32_t>(sb_data),
                                 sb_size);
      }
    }
    scoreboard.flush();
    store_buffer.flush_speculative();
    for (int i = 0; i < dcache_miss_slots_active; i++) {
#ifdef ENABLE_AXI_CONTENTION
      if (dcache_miss_fu[i].busy && dcache_miss_fu[i].trans_id != DMISS_HOLD) axi_top->ack(AxiM::DCACHE);
#endif
      dcache_miss_fu[i].busy = false;
    }
    mul_fu.busy = div_fu.busy = false;
    for (auto &lh : load_hit_pipe) lh.busy = false;
  for (auto &dt : dmiss_tail) dt.busy = false;
    for (auto &dt : dmiss_tail) dt.busy = false;
    for (int fs = 0; fs < FPU_SLOTS; fs++) fpu_pipe[fs].busy = false;
  fpu_divsqrt_fu.busy = false;
  fpu_divsqrt_hold.busy = false;
    uint64_t tvec = csr.take_exception(CAUSE::ILLEGAL_INSTR, id_issue_reg.pc,
                                       id_issue_reg.instr);
    pc_redirect_target = tvec;
    pc_redirect_valid = true;
    flush_pipeline = true;
    trap_pending = true;
    issue_ex_next.valid = false;
    return;
  }

  // --- Dispatch & Operand Read ---
  issue_ex_next.pc = id_issue_reg.pc;
  issue_ex_next.instr = id_issue_reg.instr;
  issue_ex_next.rs1_val = rs1_val;
  issue_ex_next.rs2_val = rs2_val;
  issue_ex_next.imm = id_issue_reg.imm;
  issue_ex_next.rd = id_issue_reg.rd;
  issue_ex_next.rs1 = id_issue_reg.rs1;
  issue_ex_next.rs2 = id_issue_reg.rs2;
  issue_ex_next.opcode = id_issue_reg.opcode;
  issue_ex_next.funct3 = id_issue_reg.funct3;
  issue_ex_next.funct7 = id_issue_reg.funct7;
  issue_ex_next.rob_index = rob_idx;
  issue_ex_next.is_compressed = id_issue_reg.is_compressed;
  issue_ex_next.valid = true;

  issue_ex_next.predicted_taken = id_issue_reg.predicted_taken;
  issue_ex_next.predicted_target = id_issue_reg.predicted_target;
  issue_ex_next.is_ras_call = id_issue_reg.is_ras_call;
  issue_ex_next.is_ras_return = id_issue_reg.is_ras_return;

  scoreboard[rob_idx].writes_to_fp_reg = writes_to_fp_reg;

  if (id_issue_reg.rd != 0 && writes_to_int_reg) {
    scoreboard.rd_clobber[id_issue_reg.rd] = {true, fu, rob_idx};
  } else if (writes_to_fp_reg) {
    scoreboard.fp_clobber[id_issue_reg.rd] = {true, fu, rob_idx};
  }
}
// =============================================================================
// EX Stage (Execute & Memory Access)
// =============================================================================

void CPURV64P6_Cycle::EX_stage() {
  // Clear stall_ex from previous cycle: will be re-set below if still needed.
  stall_ex = false;

  // --- Tick multi-cycle functional units (runs every cycle regardless of
  // issue_ex_reg) --- Each FU operates independently; the scoreboard handles
  // data-dependent stalls.
  mul_waw_rd = -1;
  if (mul_fu.busy) {
    stats.mul_stall_cycles++;
    if (--mul_fu.remaining == 0) {
      scoreboard.complete(mul_fu.trans_id, mul_fu.result, mul_fu.rd);
      mul_waw_rd = mul_fu.rd;
      mul_fu.busy = false;
    }
  }
  if (div_fu.busy) {
    stats.div_stall_cycles++;
    if (--div_fu.remaining == 0) {
      scoreboard.complete(div_fu.trans_id, div_fu.result, div_fu.rd);
      div_fu.busy = false;
    }
  }
  for (int dms = 0; dms < dcache_miss_slots_active; dms++) {
    auto &dmf = dcache_miss_fu[dms];
    if (!dmf.busy) continue;
    stats.dcache_miss_cycles++;
    // Diagnostic: count cycles where an I$ miss and a D$ miss overlap.
    if (dms == 0 && icache_miss_remaining > 0) diag_costall_cycles++;
#ifdef ENABLE_AXI_CONTENTION
    if (dmf.trans_id == DMISS_HOLD) { // fill still occupying the miss path
      if (--dmf.remaining <= 0) dmf.busy = false;
      continue;
    }
    // AXI mode: the D$ refill completes when the arbiter+slave return the read
    // (may be delayed behind an I$ miss holding the shared port = contention).
    if (axi_top->done(AxiM::DCACHE)) {
#ifdef ENABLE_AXI_PORT
      // Put the refilled line in the cache, add the stores that were written
      // meanwhile, and take the load value from it.
      uint64_t axi_result = dmf.result;
      {
        const uint64_t la = axi_top->line_addr(AxiM::DCACHE);
        const uint64_t DLB = dcache.line_bytes();
        uint8_t buf[riscv_axi::AxiPortIf::MAX_LINE_BYTES];
        std::memcpy(buf, axi_top->line(AxiM::DCACHE), DLB);
        if (axi_top->error(AxiM::DCACHE))
          logger->warn("AXI error response on D$ refill of {:#x}", la);
        for (const auto &pt : dline_patches)
          if (dcache.line_base(pt.addr) == la)
            for (int i = 0; i < pt.size; i++)
              buf[(pt.addr - la) + i] = static_cast<uint8_t>(pt.value >> (8 * i));
        dline_patches.clear();
        dcache.fill(la, buf);
        if (dmf.axi_line_load)
          axi_result = extract_load(buf, dmf.addr - la, dmf.ld_funct3);
        dmf.axi_line_load = false;
      }
      axi_top->ack(AxiM::DCACHE);
#else
      axi_top->ack(AxiM::DCACHE);
      // The load value is echoed through the AXI channel; check it matches
      // what was read over TLM. Not an assert(), because Release builds
      // define NDEBUG.
      uint64_t axi_result = axi_top->data(AxiM::DCACHE);
      if (axi_result != dmf.result) {
        logger->error("AXI channel data mismatch: got {:#x}, expected {:#x} "
                      "(direct mem_intf/fpu fetch) -- data path bug",
                      axi_result, dmf.result);
        std::abort();
      }
#endif
      if (dmiss_extra > 0) {
        // Line is back: the miss slot frees now (next miss can go out), but the
        // load result is usable only after the fill tail.
        int t = 0;
        while (t < DMISS_TAIL_SLOTS && dmiss_tail[t].busy) t++;
        if (t < DMISS_TAIL_SLOTS) {
          dmiss_tail[t] = dmf;
          dmiss_tail[t].busy = true;
          dmiss_tail[t].remaining = dmiss_extra;
          dmiss_tail[t].result = axi_result;
          if (dmiss_block > 0) {
            dmf.trans_id = DMISS_HOLD;
            dmf.remaining = dmiss_block;
          } else {
            dmf.busy = false;
          }
          continue;
        }
      }
      scoreboard.complete(dmf.trans_id, axi_result, dmf.rd);
      if (dmf.rd != 0) reg_load_tainted |= (1u << dmf.rd); // BUGS.md B9
      dmf.busy = false;
    }
#else
    if (--dmf.remaining == 0) {
      scoreboard.complete(dmf.trans_id, dmf.result, dmf.rd);
      if (dmf.rd != 0) reg_load_tainted |= (1u << dmf.rd); // BUGS.md B9
      dmf.busy = false;
    }
#endif
  }
  for (auto &dt : dmiss_tail) {
    if (!dt.busy) continue;
    if (--dt.remaining == 0) {
      scoreboard.complete(dt.trans_id, dt.result, dt.rd);
      if (dt.rd != 0) reg_load_tainted |= (1u << dt.rd); // BUGS.md B9
      dt.busy = false;
    }
  }
  if (load_hit_any_busy()) stats.load_use_stall_cycles++;
  for (auto &lh : load_hit_pipe) {
    if (!lh.busy) continue;
    if (--lh.remaining == 0) {
      scoreboard.complete(lh.trans_id, lh.result, lh.rd);
      if (lh.rd != 0) reg_load_tainted |= (1u << lh.rd); // BUGS.md B9
      lh.busy = false;
    }
  }
  // Pipelined FPU: tick every in-flight slot; each completes independently.
  for (int fs = 0; fs < FPU_SLOTS; fs++) {
    if (fpu_pipe[fs].busy) {
      if (--fpu_pipe[fs].remaining == 0) {
        scoreboard.complete(fpu_pipe[fs].trans_id, fpu_pipe[fs].result, fpu_pipe[fs].rd);
        fpu_pipe[fs].busy = false;
      }
    }
  }
  // FP divide/sqrt: iterative, non-pipelined blocking unit.
  if (fpu_divsqrt_fu.busy) {
    if (--fpu_divsqrt_fu.remaining == 0) {
      scoreboard.complete(fpu_divsqrt_fu.trans_id, fpu_divsqrt_fu.result, fpu_divsqrt_fu.rd);
      fpu_divsqrt_fu.busy = false;
      if (fpu_divsqrt_hold.busy) {
        // The held div/sqrt was accepted one cycle before this result left the
        // unit (RTL: back-to-back div/sqrt 22 cycles each vs 23 latency).
        fpu_divsqrt_fu = fpu_divsqrt_hold;
        fpu_divsqrt_hold.busy = false;
        if (fpu_divsqrt_fu.remaining > 1) fpu_divsqrt_fu.remaining--;
      }
    }
  }

  if (!issue_ex_reg.valid)
    return;

  // An interrupt was taken this cycle: the scoreboard is already flushed and
  // sepc points at the resume address. Executing now would complete flushed
  // entries, and a faulting instruction would overwrite sepc (this caused a
  // SIGBUS in init).
  if (flush_pipeline) {
    return;
  }

  uint64_t result = 0;
  bool branch_taken = false;
  uint64_t branch_target = 0;
  bool multi_cycle_dispatched =
      false; // Set when MUL/DIV starts; skips scoreboard.complete()

  // Precise-exception guard: if the faulting instruction is not at the ROB
  // head, older in-flight instructions (e.g., a dcache-miss load) must commit
  // first. Stall EX and retry next cycle rather than firing the trap
  // prematurely and skipping those instructions (which would corrupt register
  // state visible to the trap handler, and cause SRET to resume past the
  // skipped instructions).
  auto has_unready_older = [&]() -> bool {
    return !scoreboard.is_empty() &&
           scoreboard.get_head_index() != issue_ex_reg.rob_index;
  };

#ifdef ENABLE_AXI_PORT
  // FENCE.I: throw away the I$, it holds real data now.
  if (issue_ex_reg.opcode == 0x0F && issue_ex_reg.funct3 == 1)
    icache.flush();
#endif

  // 1. Execute ALU Operations
  switch (issue_ex_reg.opcode) {
  case 0x33: // R-type (Register-Register)
    if (issue_ex_reg.funct7 == 0x01) {
      // M-extension (RV64M): MUL/MULH/MULHSU/MULHU/DIV/DIVU/REM/REMU
      const int64_t s1 = static_cast<int64_t>(issue_ex_reg.rs1_val);
      const int64_t s2 = static_cast<int64_t>(issue_ex_reg.rs2_val);
      const uint64_t u1 = issue_ex_reg.rs1_val;
      const uint64_t u2 = issue_ex_reg.rs2_val;
      uint64_t mul_result = 0;
      switch (issue_ex_reg.funct3) {
      case 0x0:
        mul_result = static_cast<uint64_t>(s1 * s2);
        break;
      case 0x1:
        mul_result =
            static_cast<uint64_t>((static_cast<__int128>(s1) * s2) >> 64);
        break;
      case 0x2:
        mul_result = static_cast<uint64_t>(
            (static_cast<__int128>(s1) * static_cast<unsigned __int128>(u2)) >>
            64);
        break;
      case 0x3:
        mul_result = static_cast<uint64_t>(
            (static_cast<unsigned __int128>(u1) * u2) >> 64);
        break;
      case 0x4: // DIV (signed): division by zero and overflow per spec
        mul_result = (s2 == 0) ? static_cast<uint64_t>(-1LL)
                     : (s1 == INT64_MIN && s2 == -1LL)
                         ? static_cast<uint64_t>(s1)
                         : static_cast<uint64_t>(s1 / s2);
        break;
      case 0x5: // DIVU (unsigned)
        mul_result = (u2 == 0) ? UINT64_MAX : u1 / u2;
        break;
      case 0x6: // REM (signed)
        mul_result = (s2 == 0) ? static_cast<uint64_t>(s1)
                     : (s1 == INT64_MIN && s2 == -1LL)
                         ? 0
                         : static_cast<uint64_t>(s1 % s2);
        break;
      case 0x7: // REMU (unsigned)
        mul_result = (u2 == 0) ? u1 : u1 % u2;
        break;
      }
      bool is_div_op = (issue_ex_reg.funct3 >= 4);
      FunctionalUnitState &fu = is_div_op ? div_fu : mul_fu;
      fu.busy = true;

      int div_cycles = 1;
      if (is_div_op) {
        bool is_signed = (issue_ex_reg.funct3 == 4 || issue_ex_reg.funct3 == 6);
        div_cycles = serial_div_cycles(issue_ex_reg.rs1_val, issue_ex_reg.rs2_val, is_signed);
      }

      fu.remaining = is_div_op ? div_cycles : 1;
      fu.result = mul_result;
      fu.trans_id = issue_ex_reg.rob_index;
      fu.rd = issue_ex_reg.rd;
      multi_cycle_dispatched = true;
      break;
    }
    switch (issue_ex_reg.funct3) {
    case 0x0:
      if (issue_ex_reg.funct7 == 0x20)
        result = issue_ex_reg.rs1_val - issue_ex_reg.rs2_val;
      else
        result = issue_ex_reg.rs1_val + issue_ex_reg.rs2_val;
      break;
    case 0x1:
      result = issue_ex_reg.rs1_val << (issue_ex_reg.rs2_val & 0x3F);
      break;
    case 0x2:
      result = (static_cast<int64_t>(issue_ex_reg.rs1_val) <
                static_cast<int64_t>(issue_ex_reg.rs2_val));
      break;
    case 0x3:
      result = (issue_ex_reg.rs1_val < issue_ex_reg.rs2_val);
      break;
    case 0x4:
      result = issue_ex_reg.rs1_val ^ issue_ex_reg.rs2_val;
      break;
    case 0x5:
      if (issue_ex_reg.funct7 == 0x20)
        result = static_cast<int64_t>(issue_ex_reg.rs1_val) >>
                 (issue_ex_reg.rs2_val & 0x3F);
      else
        result = issue_ex_reg.rs1_val >> (issue_ex_reg.rs2_val & 0x3F);
      break;
    case 0x6:
      result = issue_ex_reg.rs1_val | issue_ex_reg.rs2_val;
      break;
    case 0x7:
      result = issue_ex_reg.rs1_val & issue_ex_reg.rs2_val;
      break;
    }
    break;
  case 0x13: // I-type ALU (Immediate-Register)
    switch (issue_ex_reg.funct3) {
    case 0x0:
      result = issue_ex_reg.rs1_val + issue_ex_reg.imm;
      break;
    case 0x2:
      result = (static_cast<int64_t>(issue_ex_reg.rs1_val) < issue_ex_reg.imm);
      break;
    case 0x3:
      result = (issue_ex_reg.rs1_val < static_cast<uint64_t>(issue_ex_reg.imm));
      break;
    case 0x4:
      result = issue_ex_reg.rs1_val ^ issue_ex_reg.imm;
      break;
    case 0x6:
      result = issue_ex_reg.rs1_val | issue_ex_reg.imm;
      break;
    case 0x7:
      result = issue_ex_reg.rs1_val & issue_ex_reg.imm;
      break;
    case 0x1:
      result = issue_ex_reg.rs1_val << (issue_ex_reg.imm & 0x3F);
      break;
    case 0x5:
      if ((issue_ex_reg.imm & 0x400) != 0)
        result = static_cast<int64_t>(issue_ex_reg.rs1_val) >>
                 (issue_ex_reg.imm & 0x3F);
      else
        result = issue_ex_reg.rs1_val >> (issue_ex_reg.imm & 0x3F);
      break;
    }
    break;
  case 0x37:
    result = issue_ex_reg.imm;
    break; // LUI
  case 0x17:
    result = issue_ex_reg.pc + issue_ex_reg.imm;
    break;   // AUIPC
  case 0x1B: // OP-IMM-32: ADDIW / SLLIW / SRLIW / SRAIW
    switch (issue_ex_reg.funct3) {
    case 0x0: // ADDIW
      result = static_cast<int64_t>(static_cast<int32_t>(issue_ex_reg.rs1_val) +
                                    static_cast<int32_t>(issue_ex_reg.imm));
      break;
    case 0x1: // SLLIW
      result = static_cast<int64_t>(
          static_cast<int32_t>(static_cast<uint32_t>(issue_ex_reg.rs1_val)
                               << (issue_ex_reg.imm & 0x1F)));
      break;
    case 0x5: // SRLIW (funct7=0) / SRAIW (funct7=0x20)
      if (issue_ex_reg.funct7 == 0x20)
        result =
            static_cast<int64_t>(static_cast<int32_t>(issue_ex_reg.rs1_val) >>
                                 (issue_ex_reg.imm & 0x1F));
      else
        result = static_cast<int64_t>(
            static_cast<int32_t>(static_cast<uint32_t>(issue_ex_reg.rs1_val) >>
                                 (issue_ex_reg.imm & 0x1F)));
      break;
    }
    break;
  case 0x3B: // OP-32: ADDW/SUBW + M-extension W-type
             // (MULW/DIVW/DIVUW/REMW/REMUW)
    if (issue_ex_reg.funct7 == 0x01) {
      const int32_t ws1 = static_cast<int32_t>(issue_ex_reg.rs1_val);
      const int32_t ws2 = static_cast<int32_t>(issue_ex_reg.rs2_val);
      const uint32_t wu1 = static_cast<uint32_t>(issue_ex_reg.rs1_val);
      const uint32_t wu2 = static_cast<uint32_t>(issue_ex_reg.rs2_val);
      int64_t w_result = 0;
      switch (issue_ex_reg.funct3) {
      case 0x0: // MULW
        w_result = static_cast<int64_t>(static_cast<int32_t>(ws1 * ws2));
        break;
      case 0x4: // DIVW: div-by-zero and INT32_MIN/-1 overflow per spec
        w_result = (ws2 == 0) ? static_cast<int64_t>(-1)
                   : (ws1 == INT32_MIN && ws2 == -1)
                       ? static_cast<int64_t>(ws1)
                       : static_cast<int64_t>(ws1 / ws2);
        break;
      case 0x5: // DIVUW
        w_result = (wu2 == 0)
                       ? static_cast<int64_t>(static_cast<int32_t>(-1))
                       : static_cast<int64_t>(static_cast<int32_t>(wu1 / wu2));
        break;
      case 0x6: // REMW
        w_result = (ws2 == 0) ? static_cast<int64_t>(ws1)
                   : (ws1 == INT32_MIN && ws2 == -1)
                       ? 0LL
                       : static_cast<int64_t>(ws1 % ws2);
        break;
      case 0x7: // REMUW
        w_result = (wu2 == 0)
                       ? static_cast<int64_t>(static_cast<int32_t>(wu1))
                       : static_cast<int64_t>(static_cast<int32_t>(wu1 % wu2));
        break;
      }
      bool is_div_w = (issue_ex_reg.funct3 >= 4);
      FunctionalUnitState &fw = is_div_w ? div_fu : mul_fu;
      fw.busy = true;

      int div_cycles = 1;
      if (is_div_w) {
        bool is_signed = (issue_ex_reg.funct3 == 4 || issue_ex_reg.funct3 == 6);
        uint64_t A, B;
        if (is_signed) {
          A = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(issue_ex_reg.rs1_val)));
          B = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(issue_ex_reg.rs2_val)));
        } else {
          A = static_cast<uint64_t>(static_cast<uint32_t>(issue_ex_reg.rs1_val));
          B = static_cast<uint64_t>(static_cast<uint32_t>(issue_ex_reg.rs2_val));
        }
        div_cycles = serial_div_cycles(A, B, is_signed);
      }

      fw.remaining = is_div_w ? div_cycles : 1;
      fw.result = static_cast<uint64_t>(w_result);
      fw.trans_id = issue_ex_reg.rob_index;
      fw.rd = issue_ex_reg.rd;
      multi_cycle_dispatched = true;
      break;
    }
    {
      const int32_t a = static_cast<int32_t>(issue_ex_reg.rs1_val);
      const int32_t b = static_cast<int32_t>(issue_ex_reg.rs2_val);
      const uint32_t ua = static_cast<uint32_t>(issue_ex_reg.rs1_val);
      const uint32_t shamt = static_cast<uint32_t>(issue_ex_reg.rs2_val) & 0x1F;
      switch (issue_ex_reg.funct3) {
      case 0x0: // ADDW / SUBW
        result = static_cast<int64_t>((issue_ex_reg.funct7 == 0x20) ? (a - b)
                                                                    : (a + b));
        break;
      case 0x1: // SLLW
        result = static_cast<int64_t>(static_cast<int32_t>(ua << shamt));
        break;
      case 0x5: // SRLW (funct7=0) / SRAW (funct7=0x20)
        if (issue_ex_reg.funct7 == 0x20)
          result = static_cast<int64_t>(a >> shamt);
        else
          result = static_cast<int64_t>(static_cast<int32_t>(ua >> shamt));
        break;
      default:
        result = 0;
        break;
      }
    }
    break;
  case 0x6F: // JAL
    // Link address is pc+2 for compressed C.J (but rd=0, so it's discarded
    // anyway)
    result = issue_ex_reg.pc + (issue_ex_reg.is_compressed ? 2u : 4u);
    branch_target = issue_ex_reg.pc + issue_ex_reg.imm;
    branch_taken = true;
    break;
  case 0x67: // JALR
    // C.JALR stores pc+2 in ra; C.JR has rd=0 so the value is discarded
    result = issue_ex_reg.pc + (issue_ex_reg.is_compressed ? 2u : 4u);
    branch_target =
        (issue_ex_reg.rs1_val + issue_ex_reg.imm) & ~static_cast<uint64_t>(1);
    branch_taken = true;
    break;
  case 0x63:          // Branch
    stats.branches++; // Count Branch
    branch_target = issue_ex_reg.pc + issue_ex_reg.imm;
    switch (issue_ex_reg.funct3) {
    case 0x0:
      branch_taken = (issue_ex_reg.rs1_val == issue_ex_reg.rs2_val);
      break;
    case 0x1:
      branch_taken = (issue_ex_reg.rs1_val != issue_ex_reg.rs2_val);
      break;
    case 0x4:
      branch_taken = (static_cast<int64_t>(issue_ex_reg.rs1_val) <
                      static_cast<int64_t>(issue_ex_reg.rs2_val));
      break;
    case 0x5:
      branch_taken = (static_cast<int64_t>(issue_ex_reg.rs1_val) >=
                      static_cast<int64_t>(issue_ex_reg.rs2_val));
      break;
    case 0x6:
      branch_taken = (issue_ex_reg.rs1_val < issue_ex_reg.rs2_val);
      break;
    case 0x7:
      branch_taken = (issue_ex_reg.rs1_val >= issue_ex_reg.rs2_val);
      break;
    }
    break;
  }

  // 2. Load/Store Execution (LSU)

  if (issue_ex_reg.opcode == 0x03) { // Load
    uint64_t vaddr = issue_ex_reg.rs1_val + issue_ex_reg.imm;
    uint64_t addr =
        vaddr; // declared before goto to avoid crossing initialization
    int cur_dcache_slot = -1; // slot allocated for THIS load's miss (if any)

    bool misaligned = false;
    switch (issue_ex_reg.funct3) {
    case 0x1:
    case 0x5: // halfword
      if (vaddr & 1)
        misaligned = true;
      break;
    case 0x2:
    case 0x6: // word
      if (vaddr & 3)
        misaligned = true;
      break;
    case 0x3: // doubleword
      if (vaddr & 7)
        misaligned = true;
      break;
    }
    if (misaligned) {
      // Handle natively (like hardware with misaligned support).
      // Translate VA, then do byte-level reads from the physical address.
      auto tr_ua = mmu->translate(vaddr, csr, MMU::LOAD);
      if (tr_ua.fault) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(tr_ua.fault_cause, issue_ex_reg.pc, vaddr);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      uint64_t pa_ua = tr_ua.paddr;
      int ua_bytes =
          (issue_ex_reg.funct3 == 0x3)
              ? 8
              : ((issue_ex_reg.funct3 == 0x2 || issue_ex_reg.funct3 == 0x6)
                     ? 4
                     : 2);
      uint64_t raw_ua = 0;
      for (int i = 0; i < ua_bytes; i++)
        raw_ua |= ((uint64_t)mem_intf->readDataMem(pa_ua + i, 1)) << (8 * i);
      switch (issue_ex_reg.funct3) {
      case 0x1:
        result = static_cast<int64_t>(static_cast<int16_t>(raw_ua));
        break; // LH
      case 0x2:
        result = static_cast<int64_t>(static_cast<int32_t>(raw_ua));
        break; // LW
      case 0x3:
        result = static_cast<int64_t>(raw_ua);
        break; // LD
      case 0x5:
        result = raw_ua & 0xFFFF;
        break; // LHU
      case 0x6:
        result = raw_ua & 0xFFFFFFFF;
        break; // LWU
      default:
        result = raw_ua;
        break;
      }
      scoreboard.complete(issue_ex_reg.rob_index, result, issue_ex_reg.rd);
      goto ex_done;
    }

    // DTLB
    {
      auto tr = mmu->translate(vaddr, csr, MMU::LOAD);
      if (tr.fault) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(tr.fault_cause, issue_ex_reg.pc, vaddr);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0); // unblock ROB
        multi_cycle_dispatched = true;
        goto ex_done;
      }
#ifdef ENABLE_AXI_PORT
      // The page table walk has already read over AXI and waited, so no
      // extra walk time is added here.
      if (tr.stall_cycles > 0)
        stats.dtlb_miss_cycles += static_cast<uint64_t>(tr.stall_cycles);
      addr = tr.paddr;
#else
      if (tr.stall_cycles > 0) {
        // DTLB miss: add PTW latency to effective load latency.
        stats.dtlb_miss_cycles += static_cast<uint64_t>(tr.stall_cycles);
        // Issue's structural hazard check (dcache_miss_fu_full()) already
        // guaranteed a free slot before this load was dispatched.
        cur_dcache_slot = dcache_miss_free_slot();
        if (cur_dcache_slot < 0) cur_dcache_slot = 0; // defensive fallback
        auto &dmf = dcache_miss_fu[cur_dcache_slot];
        dmf.busy = true;
#ifdef ENABLE_AXI_CONTENTION
        axi_top->request(AxiM::DCACHE, tr.paddr);
#else
        dmf.remaining = tr.stall_cycles + dcache_miss_penalty - 1;
#endif
        dmf.result = 0; // placeholder, overwritten below after real read
        dmf.trans_id = issue_ex_reg.rob_index;
        dmf.rd = issue_ex_reg.rd;
        multi_cycle_dispatched = true;
        addr = tr.paddr;
        // Still perform the memory read so the result is ready when the stall
        // expires. (We overwrite dcache_miss_fu.result below.)
      } else {
        addr = tr.paddr;
      }
#endif
    }
    int load_size = 0;
    switch (issue_ex_reg.funct3) {
    case 0x0:
    case 0x4:
      load_size = 1;
      break;
    case 0x1:
    case 0x5:
      load_size = 2;
      break;
    case 0x2:
    case 0x6:
      load_size = 4;
      break;
    case 0x3:
      load_size = 8;
      break;
    }

    if (!csr.pmp_check(addr, load_size, false, false)) {
      if (has_unready_older()) {
        stall_ex = true;
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      uint64_t tvec =
          csr.take_exception(CAUSE::LOAD_ACCESS, issue_ex_reg.pc, vaddr);
      pc_redirect_target = tvec;
      pc_redirect_valid = true;
      flush_pipeline = true;
      trap_pending = true;
      scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
      multi_cycle_dispatched = true;
      goto ex_done;
    }
    uint64_t fwd = 0;
    auto fwd_result = store_buffer.forward_load(addr, load_size, fwd);

    if (fwd_result == StoreBuffer<4, 4>::FwdResult::PARTIAL_OVERLAP) {
      // A buffered store partially overlaps this load but doesn't fully
      // contain it.  We cannot forward (mix of store-buffer + memory data)
      // and we cannot read memory (the buffered store hasn't drained yet).
      // Set stall_ex so the latch is frozen and the load retries next cycle.
      // The overlapping store will eventually drain via Commit_stage.
      stall_ex = true;
      multi_cycle_dispatched = true; // prevent spurious scoreboard.complete()
      goto ex_done;
    }
    if (fwd_result == StoreBuffer<4, 4>::FwdResult::HIT) {
      // Forward from the store buffer. CVA6 doesn't do this: on a page-offset
      // match its load waits for the store buffer to drain (load_unit.sv).
      uint64_t fwd_result_val = 0;
      switch (issue_ex_reg.funct3) {
      case 0x0:
        fwd_result_val = static_cast<uint64_t>(
            static_cast<int64_t>(static_cast<int8_t>(fwd)));
        break;
      case 0x1:
        fwd_result_val = static_cast<uint64_t>(
            static_cast<int64_t>(static_cast<int16_t>(fwd)));
        break;
      case 0x2:
        fwd_result_val = static_cast<uint64_t>(
            static_cast<int64_t>(static_cast<int32_t>(fwd)));
        break;
      case 0x3:
        fwd_result_val = fwd;
        break;
      case 0x4:
        fwd_result_val = fwd & 0xFFULL;
        break;
      case 0x5:
        fwd_result_val = fwd & 0xFFFFULL;
        break;
      case 0x6:
        fwd_result_val = fwd & 0xFFFFFFFFULL;
        break;
      }
      stats.load_store_forwards++;
      // Same latency as a D$ hit.
      if (int ls = load_hit_free_slot(); ls >= 0) {
        auto &lf = load_hit_pipe[ls];
        lf.busy = true;
        lf.remaining = load_hit_penalty;
        lf.result = fwd_result_val;
        lf.trans_id = issue_ex_reg.rob_index;
        lf.rd = issue_ex_reg.rd;
      }
      multi_cycle_dispatched = true;
    } else {
#ifdef ENABLE_AXI_PORT
      // No store forwarding. An uncached address is read over AXI and the
      // pipeline waits. A cached one hits the D$, or starts a refill and the
      // load gets its value when the line arrives (see the tick in EX_stage).
      if (!is_cacheable(addr)) {
        uint64_t raw = axi_mem_read(addr, load_size);
        uint8_t b[8];
        for (int i = 0; i < 8; i++) b[i] = static_cast<uint8_t>(raw >> (8 * i));
        uint64_t v = extract_load(b, 0, issue_ex_reg.funct3);
        if (int ls = load_hit_free_slot(); ls >= 0) {
          auto &lf = load_hit_pipe[ls];
          lf.busy = true;
          lf.remaining = load_hit_penalty;
          lf.result = v;
          lf.trans_id = issue_ex_reg.rob_index;
          lf.rd = issue_ex_reg.rd;
        }
        multi_cycle_dispatched = true;
      } else {
        trace_dcache_access(addr);
        bool dhit = dcache.access(addr);
        const uint8_t *dl = dhit ? dcache.line_data(addr) : nullptr;
        if (dl) {
          uint64_t v = extract_load(dl, addr & (dcache.line_bytes() - 1), issue_ex_reg.funct3);
          if (int ls = load_hit_free_slot(); ls >= 0) {
            auto &lf = load_hit_pipe[ls];
            lf.busy = true;
            lf.remaining = load_hit_penalty;
            lf.result = v;
            lf.trans_id = issue_ex_reg.rob_index;
            lf.rd = issue_ex_reg.rd;
          }
          multi_cycle_dispatched = true;
        } else {
          stats.dcache_misses++;
          cur_dcache_slot = dcache_miss_free_slot();
          if (cur_dcache_slot < 0) cur_dcache_slot = 0; // defensive fallback
          auto &dmf = dcache_miss_fu[cur_dcache_slot];
          dmf.busy = true;
          dline_patches.clear(); // earlier writes are ordered before this refill
          axi_top->request(AxiM::DCACHE, addr);
          dmf.result = 0;
          dmf.axi_line_load = true;
          dmf.addr = addr;
          dmf.ld_funct3 = issue_ex_reg.funct3;
          dmf.trans_id = issue_ex_reg.rob_index;
          dmf.rd = issue_ex_reg.rd;
          multi_cycle_dispatched = true;
        }
      }
#else
      // FwdResult::MISS, no overlapping stores in the buffer; safe to read
      // memory.
      uint64_t mem_result = 0;
      switch (issue_ex_reg.funct3) {
      case 0x0:
        mem_result = static_cast<uint64_t>(static_cast<int64_t>(
            static_cast<int8_t>(mem_intf->readDataMem(addr, 1))));
        break;
      case 0x1:
        mem_result = static_cast<uint64_t>(static_cast<int64_t>(
            static_cast<int16_t>(mem_intf->readDataMem(addr, 2))));
        break;
      case 0x2:
        mem_result = static_cast<uint64_t>(static_cast<int64_t>(
            static_cast<int32_t>(mem_intf->readDataMem(addr, 4))));
        break;
      case 0x3:
        mem_result = mem_intf->readDataMem64(addr, 8);
        break;
      case 0x4:
        mem_result = mem_intf->readDataMem(addr, 1);
        break;
      case 0x5:
        mem_result = mem_intf->readDataMem(addr, 2);
        break;
      case 0x6:
        mem_result = mem_intf->readDataMem(addr, 4);
        break;
      }
      if (multi_cycle_dispatched) {
        // DTLB miss already started dcache_miss_fu[cur_dcache_slot] before
        // mem_result was known (request() above was posted with a
        // placeholder); fill in the real result on that same slot now, and
        // (AXI build) update the in-flight request's real value too so
        // axi_top->data() returns the correct value once done().
        int slot = cur_dcache_slot >= 0 ? cur_dcache_slot : 0;
        dcache_miss_fu[slot].result = mem_result;
#ifdef ENABLE_AXI_CONTENTION
        axi_top->set_pending_wdata(AxiM::DCACHE, mem_result);
#endif
      } else {
        // D$ timing check: hit -> result available this cycle; miss -> defer via
        // FU.
        trace_dcache_access(addr);
        if (!dcache.access(addr)) {
          stats.dcache_misses++;
          cur_dcache_slot = dcache_miss_free_slot();
          if (cur_dcache_slot < 0) cur_dcache_slot = 0; // defensive fallback
          auto &dmf = dcache_miss_fu[cur_dcache_slot];
          dmf.busy = true;
#ifdef ENABLE_AXI_CONTENTION
          // mem_result is already known here (computed above) -- pass it so
          // axi_top->data() returns the CPU's real value, not a placeholder.
          axi_top->request(AxiM::DCACHE, addr, false, mem_result);
#else
          dmf.remaining = dcache_miss_penalty - 1;
#endif
          dmf.result = mem_result;
          dmf.trans_id = issue_ex_reg.rob_index;
          dmf.rd = issue_ex_reg.rd;
          multi_cycle_dispatched = true;
        } else {
          // D$ hit: result ready load_hit_penalty cycles later (3-cycle RTL hit).
          if (int ls = load_hit_free_slot(); ls >= 0) {
            auto &lf = load_hit_pipe[ls];
            lf.busy = true;
            lf.remaining = load_hit_penalty;
            lf.result = mem_result;
            lf.trans_id = issue_ex_reg.rob_index;
            lf.rd = issue_ex_reg.rd;
          }
          multi_cycle_dispatched = true;
        }
      }
#endif
    }
  } else if (issue_ex_reg.opcode ==
             0x23) { // Store -> translate VA then add to speculative queue
    uint64_t vaddr_s = issue_ex_reg.rs1_val + issue_ex_reg.imm;
    uint64_t store_pa =
        vaddr_s; // declared before goto to avoid crossing initialization

    bool misaligned = false;
    switch (issue_ex_reg.funct3) {
    case 0x1: // halfword
      if (vaddr_s & 1)
        misaligned = true;
      break;
    case 0x2: // word
      if (vaddr_s & 3)
        misaligned = true;
      break;
    case 0x3: // doubleword
      if (vaddr_s & 7)
        misaligned = true;
      break;
    }
    if (misaligned) {
      // Handle natively: byte-level write after VA->PA translation.
      auto tr_us = mmu->translate(vaddr_s, csr, MMU::STORE);
      if (tr_us.fault) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(tr_us.fault_cause, issue_ex_reg.pc, vaddr_s);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      uint64_t pa_us = tr_us.paddr;
      int us_bytes = (issue_ex_reg.funct3 == 0x3)
                         ? 8
                         : (issue_ex_reg.funct3 == 0x2 ? 4 : 2);
      uint64_t sval = issue_ex_reg.rs2_val;
      for (int i = 0; i < us_bytes; i++)
        mem_intf->writeDataMem(
            pa_us + i, static_cast<uint32_t>((sval >> (8 * i)) & 0xFF), 1);
      // Misaligned store bypassed store buffer: clear is_store so
      // Commit_stage does not call commit_store() (which would pop the
      // wrong spec entry and desynchronise the FIFO).
      scoreboard[issue_ex_reg.rob_index].is_store = false;
      scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
      goto ex_done;
    }

    {
      auto tr = mmu->translate(vaddr_s, csr, MMU::STORE);
      if (tr.fault) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(tr.fault_cause, issue_ex_reg.pc, vaddr_s);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      store_pa = tr.paddr;
    }
    int size = 0;
    switch (issue_ex_reg.funct3) {
    case 0x0:
      size = 1;
      break;
    case 0x1:
      size = 2;
      break;
    case 0x2:
      size = 4;
      break;
    case 0x3:
      size = 8;
      break;
    }

    if (!csr.pmp_check(store_pa, size, true, false)) {
      if (has_unready_older()) {
        stall_ex = true;
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      uint64_t tvec =
          csr.take_exception(CAUSE::STORE_ACCESS, issue_ex_reg.pc, vaddr_s);
      pc_redirect_target = tvec;
      pc_redirect_valid = true;
      flush_pipeline = true;
      trap_pending = true;
      scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
      multi_cycle_dispatched = true;
      goto ex_done;
    }

    store_buffer.add_store(store_pa, issue_ex_reg.rs2_val, size,
                           issue_ex_reg.rob_index);
    if (load_reservation_valid && load_reservation_addr >= store_pa &&
        load_reservation_addr < store_pa + size) {
      load_reservation_valid = false;
    }
  } else if (issue_ex_reg.opcode ==
             0x2F) { // AMO: Atomic Memory Operations (A extension)
    uint64_t vaddr_a = issue_ex_reg.rs1_val;
    uint64_t pa_a = vaddr_a;
    bool is_dword = (issue_ex_reg.funct3 == 0x3);
    uint32_t funct5 = issue_ex_reg.funct7 >> 2; // bits[31:27]

    // VA -> PA translation.
    // LR is a load: use LOAD permission. SC and AMO RMW require STORE
    // permission.
    {
      MMU::access_t amo_atype = (funct5 == 0x2) ? MMU::LOAD : MMU::STORE;
      auto tr = mmu->translate(vaddr_a, csr, amo_atype);
      if (tr.fault) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(tr.fault_cause, issue_ex_reg.pc, vaddr_a);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      pa_a = tr.paddr;
    }

    if (funct5 == 0x2) { // LR.W / LR.D
      // Check store buffer first: committed-but-not-yet-drained stores must be
      // visible to LR (same ordering guarantee as regular loads).
      // Issue holds AMOs until the store buffer is empty, so this should
      // always be a miss; the other cases are handled anyway.
      int lr_size = is_dword ? 8 : 4;
      uint64_t fwd_lr = 0;
      auto lr_fwd = store_buffer.forward_load(pa_a, lr_size, fwd_lr);
      if (lr_fwd == StoreBuffer<4, 4>::FwdResult::PARTIAL_OVERLAP) {
        stall_ex = true;
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      if (lr_fwd == StoreBuffer<4, 4>::FwdResult::HIT) {
        result = is_dword ? static_cast<int64_t>(fwd_lr)
                          : static_cast<int64_t>(static_cast<int32_t>(fwd_lr));
      } else if (is_dword) {
        result = static_cast<int64_t>(mem_intf->readDataMem64(pa_a, 8));
      } else {
        result = static_cast<int64_t>(
            static_cast<int32_t>(mem_intf->readDataMem(pa_a, 4)));
      }
      load_reservation_addr = pa_a;
      load_reservation_valid = true;
    } else if (funct5 == 0x3) { // SC.W / SC.D
      if (load_reservation_valid && load_reservation_addr == pa_a) {
        // SC success: write directly to memory for immediate atomicity.
        // Invalidate any store buffer entry for this address so that a
        // subsequent load sees the SC result and not stale buffered data.
        int sc_size = is_dword ? 8 : 4;
        if (is_dword)
          mem_intf->writeDataMem64(pa_a, issue_ex_reg.rs2_val, 8);
        else
          mem_intf->writeDataMem(
              pa_a, static_cast<uint32_t>(issue_ex_reg.rs2_val), 4);
        store_buffer.invalidate_address(pa_a, sc_size);
        result = 0; // success
      } else {
        result = 1; // failure
      }
      load_reservation_valid = false;
    } else { // AMO read-modify-write: read old value, compute new, write
             // directly (atomic)
      int amo_size = is_dword ? 8 : 4;
      if (is_dword) {
        uint64_t old64 = mem_intf->readDataMem64(pa_a, 8);
        uint64_t op64 = issue_ex_reg.rs2_val;
        uint64_t new64;
        switch (funct5) {
        case 0x1:
          new64 = op64;
          break; // AMOSWAP
        case 0x0:
          new64 = old64 + op64;
          break; // AMOADD
        case 0x4:
          new64 = old64 ^ op64;
          break; // AMOXOR
        case 0xC:
          new64 = old64 & op64;
          break; // AMOAND
        case 0x8:
          new64 = old64 | op64;
          break; // AMOOR
        case 0x10:
          new64 = (static_cast<int64_t>(old64) < static_cast<int64_t>(op64))
                      ? old64
                      : op64;
          break; // AMOMIN
        case 0x14:
          new64 = (static_cast<int64_t>(old64) > static_cast<int64_t>(op64))
                      ? old64
                      : op64;
          break; // AMOMAX
        case 0x18:
          new64 = (old64 < op64) ? old64 : op64;
          break; // AMOMINU
        case 0x1C:
          new64 = (old64 > op64) ? old64 : op64;
          break; // AMOMAXU
        default:
          new64 = old64;
          break;
        }
        mem_intf->writeDataMem64(pa_a, new64, amo_size);
        // Invalidate store buffer entries for this PA so subsequent
        // loads are not forwarded stale pre-AMO data.
        store_buffer.invalidate_address(pa_a, amo_size);
        load_reservation_valid = false;
        result = static_cast<int64_t>(old64); // rd gets old value
      } else {
        uint32_t old32 = mem_intf->readDataMem(pa_a, 4);
        uint32_t op32 = static_cast<uint32_t>(issue_ex_reg.rs2_val);
        uint32_t new32;
        switch (funct5) {
        case 0x1:
          new32 = op32;
          break; // AMOSWAP.W
        case 0x0:
          new32 = old32 + op32;
          break; // AMOADD.W
        case 0x4:
          new32 = old32 ^ op32;
          break; // AMOXOR.W
        case 0xC:
          new32 = old32 & op32;
          break; // AMOAND.W
        case 0x8:
          new32 = old32 | op32;
          break; // AMOOR.W
        case 0x10:
          new32 = (static_cast<int32_t>(old32) < static_cast<int32_t>(op32))
                      ? old32
                      : op32;
          break; // AMOMIN.W
        case 0x14:
          new32 = (static_cast<int32_t>(old32) > static_cast<int32_t>(op32))
                      ? old32
                      : op32;
          break; // AMOMAX.W
        case 0x18:
          new32 = (old32 < op32) ? old32 : op32;
          break; // AMOMINU.W
        case 0x1C:
          new32 = (old32 > op32) ? old32 : op32;
          break; // AMOMAXU.W
        default:
          new32 = old32;
          break;
        }
        mem_intf->writeDataMem(pa_a, new32, amo_size);
        // Invalidate store buffer entries for this PA so subsequent
        // loads are not forwarded stale pre-AMO data.
        store_buffer.invalidate_address(pa_a, amo_size);
        load_reservation_valid = false;
        result = static_cast<int64_t>(
            static_cast<int32_t>(old32)); // sign-extend to 64-bit
      }
    }
  }

  // 3. Branch Prediction Verification & Training
  bool is_branch_instruction; // declared without initializer to allow goto from
                              // above
  is_branch_instruction =
      (issue_ex_reg.opcode == 0x63 || issue_ex_reg.opcode == 0x6F ||
       issue_ex_reg.opcode == 0x67);

  if (is_branch_instruction) {
    if (branch_taken && (branch_target & 1)) {
      if (has_unready_older()) {
        stall_ex = true;
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      uint64_t tvec = csr.take_exception(CAUSE::INSTR_MISALIGN, issue_ex_reg.pc,
                                         branch_target);
      pc_redirect_target = tvec;
      pc_redirect_valid = true;
      flush_pipeline = true;
      trap_pending = true;
      scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
      multi_cycle_dispatched = true;
      goto ex_done;
    }

    bool mispredict =
        (branch_taken != issue_ex_reg.predicted_taken) ||
        (branch_taken && (branch_target != issue_ex_reg.predicted_target));

    if (bp_cva6) {
      // bht.sv: every resolved conditional branch updates its entry (valid=1,
      // saturating). btb.sv: only a mispredicted jalr that was not predicted
      // as a return writes its target.
      if (issue_ex_reg.opcode == 0x63) {
        auto &e = c6_bht[(issue_ex_reg.pc >> 1) % 128];
        e.valid = true;
        if (branch_taken) { if (e.ctr < 3) e.ctr++; }
        else              { if (e.ctr > 0) e.ctr--; }
      } else if (issue_ex_reg.opcode == 0x67 && mispredict &&
                 !(cva6_is_return(issue_ex_reg.instr, issue_ex_reg.is_compressed) &&
                   issue_ex_reg.predicted_taken)) {
        c6_btb[(issue_ex_reg.pc >> 1) % 32] = {true, branch_target};
      }
    } else {
      // Legacy predictor training (VP_BP=legacy).
      uint32_t btb_idx = (issue_ex_reg.pc >> 2) % 32;
      uint32_t bht_idx = (issue_ex_reg.pc >> 2) % 128;

      if (issue_ex_reg.opcode == 0x63) {
        uint8_t current_bht = bht[bht_idx];
        if (branch_taken) {
          if (current_bht < 3)
            bht[bht_idx]++;
        } else {
          if (current_bht > 0)
            bht[bht_idx]--;
        }
        btb[btb_idx].tag = issue_ex_reg.pc;
        btb[btb_idx].target = branch_target;
        btb[btb_idx].valid = true;
        btb[btb_idx].is_return = false;
      } else {                              // jal / jalr
        btb[btb_idx].tag = issue_ex_reg.pc;
        btb[btb_idx].target = branch_target;
        btb[btb_idx].valid = true;
        bht[bht_idx] = 3; // jumps are always taken

        if (issue_ex_reg.is_ras_call) {
          ras.push_back(issue_ex_reg.pc + (issue_ex_reg.is_compressed ? 2 : 4));
          if (ras.size() > 2)
            ras.erase(ras.begin());
        }
        if (issue_ex_reg.is_ras_return) {
          btb[btb_idx].is_return = true;
        }
      }
    }

    if (mispredict) {
      pc_redirect_target =
          branch_taken
              ? branch_target
              : (issue_ex_reg.pc + (issue_ex_reg.is_compressed ? 2 : 4));
      pc_redirect_valid = true;
      flush_pipeline = true;
      flush_is_branch_mispredict = true;
      stats.flushes++;
      stats.branch_mispredicts++;
      { static FILE *mp_trace = [] { const char *p = std::getenv("VP_MP_TRACE"); return p ? std::fopen(p, "w") : nullptr; }();
        if (mp_trace) std::fprintf(mp_trace, "%llx %d\n", (unsigned long long)issue_ex_reg.pc, branch_taken ? 1 : 0); }
      if (issue_ex_reg.opcode == 0x63) stats.mp_cond++;
      else if (issue_ex_reg.opcode == 0x6F) stats.mp_jal++;
      else if (cva6_is_return(issue_ex_reg.instr, issue_ex_reg.is_compressed)) stats.mp_ret++;
      else stats.mp_jalr++;
      if (!bp_cva6) ras.clear(); // VP-only recovery (CVA6 never flushes its RAS)

      // Flush only speculative instructions younger than this branch
      scoreboard.flush_speculative(issue_ex_reg.rob_index);
      store_buffer.flush_speculative(issue_ex_reg.rob_index, scoreboard);
      // Cancel multi-cycle FUs whose ROB entries were just flushed;
      // without this they'd write results to reallocated slots later.
      auto cancel_if_flushed = [&](auto &fu) {
        if (fu.busy && fu.trans_id >= 0 &&
            !scoreboard.get_entry(fu.trans_id).valid)
          fu.busy = false;
      };
      cancel_if_flushed(mul_fu);
      cancel_if_flushed(div_fu);
      for (int fs = 0; fs < FPU_SLOTS; fs++) cancel_if_flushed(fpu_pipe[fs]);
      cancel_if_flushed(fpu_divsqrt_fu);
      cancel_if_flushed(fpu_divsqrt_hold);
      if (!fpu_divsqrt_fu.busy && fpu_divsqrt_hold.busy) { fpu_divsqrt_fu = fpu_divsqrt_hold; fpu_divsqrt_hold.busy = false; }
      for (int i = 0; i < dcache_miss_slots_active; i++) {
#ifdef ENABLE_AXI_CONTENTION
        // Selective flush: release the D$ AXI refill only if this branch
        // actually cancelled it (younger than the mispredicted branch). An
        // older, still-valid D$ miss keeps its in-flight request.
        bool was_busy = dcache_miss_fu[i].busy;
        cancel_if_flushed(dcache_miss_fu[i]);
        if (was_busy && !dcache_miss_fu[i].busy)
          axi_top->ack(AxiM::DCACHE);
#else
        cancel_if_flushed(dcache_miss_fu[i]);
#endif
      }
      for (auto &lh : load_hit_pipe) cancel_if_flushed(lh);
      for (auto &dt : dmiss_tail) cancel_if_flushed(dt);
    }
  }

  // 4. System instructions (opcode 0x73): CSR, ECALL, EBREAK, MRET, SRET
  if (issue_ex_reg.opcode == 0x73) {
    const uint8_t f3 = issue_ex_reg.funct3;
    const uint16_t csr_addr = static_cast<uint16_t>(issue_ex_reg.imm & 0xFFF);

    if (f3 == 0) {
      // ECALL / EBREAK / MRET / SRET: distinguished by imm
      if (csr_addr == 0x000) {
        // ECALL: raise exception
        uint64_t cause;
        switch (csr.priv) {
        case PrivMode::U:
          cause = CAUSE::ECALL_U;
          break;
        case PrivMode::S:
          cause = CAUSE::ECALL_S;
          break;
        default:
          cause = CAUSE::ECALL_M;
          break;
        }
        // Bare-metal syscall shim (when running without OS at M-mode)
        if (csr.priv == PrivMode::M) {
          uint64_t syscall_num = register_bank->getValue(17);
          uint64_t a0 = register_bank->getValue(10);
          uint64_t a1 = register_bank->getValue(11);
          uint64_t a2 = register_bank->getValue(12);
          switch (syscall_num) {
          case 64: { // write(fd, buf, count)
            FILE *out = (a0 == 1) ? stdout : (a0 == 2) ? stderr : nullptr;
            if (out && a2 > 0) {
              for (uint64_t i = 0; i < a2; i++) {
                uint8_t byte =
                    static_cast<uint8_t>(mem_intf->readDataMem(a1 + i, 1));
                fputc(byte, out);
              }
              fflush(out);
            }
            register_bank->setValue(10, a2);
            break;
          }
          case 1:  // exit (legacy Newlib / bare-metal)
          case 93: // exit (standard Linux / proxy kernel)
            std::cout << "\n[ECALL] exit(" << a0 << ")" << std::endl;
            sc_core::sc_stop();
            break;
          case 214:
            register_bank->setValue(10, 0);
            break;
          default:
            register_bank->setValue(10, static_cast<uint64_t>(-38)); // -ENOSYS
            break;
          }
        } else {
          // S/U mode ECALL: trap to handler
          if (has_unready_older()) {
            stall_ex = true;
            multi_cycle_dispatched = true;
            goto ex_done;
          }
          trap_vector_addr = csr.take_exception(cause, issue_ex_reg.pc, 0);
          trap_pending = true;
          flush_pipeline = true;
          pc_redirect_target = trap_vector_addr;
          pc_redirect_valid = true;
        }
      } else if (csr_addr == 0x001) {
        // EBREAK traps (cause 3, mtval 0) instead of stopping the
        // simulation: OpenSBI uses it to probe for a debugger.

        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(CAUSE::BREAKPOINT, issue_ex_reg.pc, 0);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
      } else if (csr_addr == 0x302) {
        // MRET, M-mode only
        if (csr.priv != PrivMode::M) {
          uint64_t tvec = csr.take_exception(
              CAUSE::ILLEGAL_INSTR, issue_ex_reg.pc, issue_ex_reg.instr);
          pc_redirect_target = tvec;
          pc_redirect_valid = true;
          flush_pipeline = true;
        } else {
          uint64_t ret_pc = csr.mret();
          pc_redirect_target = ret_pc;
          pc_redirect_valid = true;
          flush_pipeline = true;
          mmu->flush_all(); // satp may have changed
#ifdef ENABLE_AXI_PORT
          icache.flush(); // the I$ is VA-tagged: drop lines of the old space
#endif
          load_reservation_valid = false;
          pending_priv_switch = true;
          pending_priv_switch_epc = ret_pc;
        }
      } else if (csr_addr == 0x102) {
        // SRET: illegal in U-mode, and in S-mode when mstatus.TSR is set
        if (csr.priv == PrivMode::U ||
            (csr.priv == PrivMode::S && (csr.mstatus & MSTATUS::TSR))) {
          uint64_t tvec = csr.take_exception(
              CAUSE::ILLEGAL_INSTR, issue_ex_reg.pc, issue_ex_reg.instr);
          pc_redirect_target = tvec;
          pc_redirect_valid = true;
          flush_pipeline = true;
        } else {
          uint64_t ret_pc = csr.sret();
          pc_redirect_target = ret_pc;
          pc_redirect_valid = true;
          flush_pipeline = true;
          load_reservation_valid = false;
          pending_priv_switch = true;
          pending_priv_switch_epc = ret_pc;
        }
      } else if (csr_addr == 0x105) {
        // WFI: wait for interrupt.
        // TW: trap on WFI in S/U mode if mstatus.TW=1
        if (csr.priv != PrivMode::M && (csr.mstatus & MSTATUS::TW)) {
          uint64_t tvec = csr.take_exception(
              CAUSE::ILLEGAL_INSTR, issue_ex_reg.pc, issue_ex_reg.instr);
          pc_redirect_target = tvec;
          pc_redirect_valid = true;
          flush_pipeline = true;
        } else {
          wfi_stall = true;
          result = 0;
          // Flush pipeline behind WFI and set resume PC to WFI+4.
          // Without this, instructions already in-flight (after WFI)
          // drain through the pipeline; their ret redirects fetch,
          // and the idle loop spins without advancing sim-time.
          flush_pipeline = true;
          pc_redirect_target = issue_ex_reg.pc + 4;
          pc_redirect_valid = true;
        }
      } else {
        // Check for SFENCE.VMA: funct7=0x09, funct3=0, rs1/rs2 in instruction
        // fields Encoded as: imm[31:20]=0b000100101XX where bits[24:20]=rs2,
        // bits[19:15]=rs1
        uint32_t raw = issue_ex_reg.instr;
        uint8_t f7 = static_cast<uint8_t>(raw >> 25);
        if (f7 == 0x09) {
          // SFENCE.VMA: flush TLBs per rs1/rs2
          bool rs1_zero = (issue_ex_reg.rs1 == 0);
          bool rs2_zero = (static_cast<uint8_t>((raw >> 20) & 0x1F) == 0);
          mmu->sfence_vma(issue_ex_reg.rs1_val, issue_ex_reg.rs2_val, rs1_zero,
                          rs2_zero);
#ifdef ENABLE_AXI_PORT
          icache.flush();
#endif
          flush_pipeline = true; // Redirect to PC+4 to drain pipeline
          pc_redirect_target = issue_ex_reg.pc + 4;
          pc_redirect_valid = true;
        }
        // Other unknown funct12: treat as NOP (future: illegal instruction
        // trap)
      }
    } else {
      // CSR instructions: CSRRW(I)=1/5, CSRRS(I)=2/6, CSRRC(I)=3/7
      bool is_imm = (f3 >= 5);
      uint64_t uimm = (issue_ex_reg.rs1) & 0x1F; // zimm for *I variants
      uint64_t rs1_v = is_imm ? uimm : issue_ex_reg.rs1_val;

      bool ok = false;
      uint64_t old_val = csr.read(csr_addr, ok);
      if (!ok) {
        // Illegal CSR access: trap
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        trap_vector_addr = csr.take_exception(
            CAUSE::ILLEGAL_INSTR, issue_ex_reg.pc, issue_ex_reg.instr);
        trap_pending = true;
        flush_pipeline = true;
        pc_redirect_target = trap_vector_addr;
        pc_redirect_valid = true;
      } else {
        // Read-modify-write semantics per spec
        uint8_t op = f3 & 0x3; // 1=RW, 2=RS, 3=RC
        bool written = false;
        if (op == 1) {
          csr.write(csr_addr, rs1_v); // CSRRW
          written = true;
        } else if (op == 2 && rs1_v != 0) {
          csr.write(csr_addr, old_val | rs1_v); // CSRRS
          written = true;
        } else if (op == 3 && rs1_v != 0) {
          csr.write(csr_addr, old_val & ~rs1_v); // CSRRC
          written = true;
        }
        if (written) {
          pending_csr_write = {true, csr_addr};
        }
        result = old_val; // CSR rd gets previous value
        // A satp write flushes both TLBs and the pipeline, as CVA6 does
        // (csr_regfile.sv). Otherwise Fetch, which runs in the same cycle,
        // translates an old PC with the new page table and faults (early-boot
        // hang).
        if (csr_addr == CSR::SATP) {
          mmu->flush_all();
#ifdef ENABLE_AXI_PORT
          icache.flush();
#endif
          // Redirect to PC+4 through the new translation mode.
          flush_pipeline = true;
          pc_redirect_target =
              issue_ex_reg.pc + (issue_ex_reg.is_compressed ? 2 : 4);
          pc_redirect_valid = true;
        }
      }
    }
  }

  // 4.5 Floating-Point Unit (FPU) Operations
  if (scoreboard[issue_ex_reg.rob_index].fu == FunctionalUnit::FPU) {
    bool writes_to_int_reg = false;
    if (issue_ex_reg.opcode == 0x53) {
      uint32_t f7 = issue_ex_reg.funct7;
      if (f7 == 0x50 || f7 == 0x51 || f7 == 0x60 || f7 == 0x61 || f7 == 0x70 ||
          f7 == 0x71) {
        writes_to_int_reg = true;
      }
    }

    bool is_double =
        (issue_ex_reg.opcode == 0x07 && issue_ex_reg.funct3 == 3) ||
        (issue_ex_reg.opcode == 0x27 && issue_ex_reg.funct3 == 3) ||
        (issue_ex_reg.opcode != 0x07 && issue_ex_reg.opcode != 0x27 &&
         ((issue_ex_reg.instr >> 25) & 0x3) == 1);

    // Handle address translation and PMP checking for float loads/stores
    uint64_t pa = 0;
    bool fp_load_dcache_miss = false;
    uint64_t fp_load_pa = 0; // carries FP-load paddr to the miss-handling site (AXI)
    if (issue_ex_reg.opcode == 0x07) { // Load-FP
      uint64_t vaddr = issue_ex_reg.rs1_val + issue_ex_reg.imm;
      bool misaligned = false;
      if (issue_ex_reg.funct3 == 2) {
        if (vaddr & 3)
          misaligned = true;
      } else if (issue_ex_reg.funct3 == 3) {
        if (vaddr & 7)
          misaligned = true;
      }
      if (misaligned) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(CAUSE::LOAD_MISALIGN, issue_ex_reg.pc, vaddr);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      auto tr = mmu->translate(vaddr, csr, MMU::LOAD);
      if (tr.fault) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(tr.fault_cause, issue_ex_reg.pc, vaddr);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      pa = tr.paddr;
      if (!csr.pmp_check(pa, is_double ? 8 : 4, false, false)) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(CAUSE::LOAD_ACCESS, issue_ex_reg.pc, vaddr);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      // FP loads go through the same L1 D$ as integer loads (CVA6 has one LSU).
#ifdef ENABLE_AXI_PORT
      // FP load: the line is refilled before execute() reads it. The pipeline
      // waits for this, so the timing is only approximate.
      if (is_cacheable(pa)) {
        trace_dcache_access(pa);
        bool dhit = dcache.access(pa);
        if (!dhit) stats.dcache_misses++;
        if (!dcache.line_data(pa)) {
          axi_blocking_line_fill(pa);
          fp_load_dcache_miss = true; // completion gets the fill tail below
        }
      }
      (void)fp_load_pa;
#else
      trace_dcache_access(pa);
      if (!dcache.access(pa)) {
        stats.dcache_misses++;
        fp_load_dcache_miss = true;
        fp_load_pa = pa;
      }
#endif
    } else if (issue_ex_reg.opcode == 0x27) { // Store-FP
      uint64_t vaddr = issue_ex_reg.rs1_val + issue_ex_reg.imm;
      bool misaligned = false;
      if (issue_ex_reg.funct3 == 2) {
        if (vaddr & 3)
          misaligned = true;
      } else if (issue_ex_reg.funct3 == 3) {
        if (vaddr & 7)
          misaligned = true;
      }
      if (misaligned) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(CAUSE::STORE_MISALIGN, issue_ex_reg.pc, vaddr);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      auto tr = mmu->translate(vaddr, csr, MMU::STORE);
      if (tr.fault) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(tr.fault_cause, issue_ex_reg.pc, vaddr);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      pa = tr.paddr;
      if (!csr.pmp_check(pa, is_double ? 8 : 4, true, false)) {
        if (has_unready_older()) {
          stall_ex = true;
          multi_cycle_dispatched = true;
          goto ex_done;
        }
        uint64_t tvec =
            csr.take_exception(CAUSE::STORE_ACCESS, issue_ex_reg.pc, vaddr);
        pc_redirect_target = tvec;
        pc_redirect_valid = true;
        flush_pipeline = true;
        trap_pending = true;
        scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
        multi_cycle_dispatched = true;
        goto ex_done;
      }
    }

    uint32_t fcsr_flags = 0;
    int latency = 0;
    uint64_t fpu_result = 0;

    uint32_t instr_to_decode = issue_ex_reg.instr;
    if (issue_ex_reg.is_compressed) {
      if (issue_ex_reg.opcode == 0x07) {
        instr_to_decode =
            ((issue_ex_reg.imm & 0xFFF) << 20) | (issue_ex_reg.rs1 << 15) |
            (issue_ex_reg.funct3 << 12) | (issue_ex_reg.rd << 7) | 0x07;
      } else if (issue_ex_reg.opcode == 0x27) {
        uint32_t imm = static_cast<uint32_t>(issue_ex_reg.imm);
        uint32_t imm_5 = imm & 0x1F;
        uint32_t imm_11 = (imm >> 5) & 0x7F;
        instr_to_decode = (imm_11 << 25) | (issue_ex_reg.rs2 << 20) |
                          (issue_ex_reg.rs1 << 15) |
                          (issue_ex_reg.funct3 << 12) | (imm_5 << 7) | 0x27;
      }
    }

    f_inst->setInstr(instr_to_decode);
    d_inst->setInstr(instr_to_decode);

    op_F_Codes f_op = f_inst->decode();
    op_D_Codes d_op = d_inst->decode();

    if (f_op != OP_F_ERROR) {
      latency =
          f_inst->execute(f_op, issue_ex_reg.rs1_val, issue_ex_reg.rs2_val, 0,
                          issue_ex_reg.rd, pa, fcsr_flags);
      if (writes_to_int_reg) {
        fpu_result = register_bank->getValue(issue_ex_reg.rd);
      }
    } else if (d_op != OP_D_ERROR) {
      latency =
          d_inst->execute(d_op, issue_ex_reg.rs1_val, issue_ex_reg.rs2_val, 0,
                          issue_ex_reg.rd, pa, fcsr_flags);
      if (writes_to_int_reg) {
        fpu_result = register_bank->getValue(issue_ex_reg.rd);
      }
    } else {
      if (has_unready_older()) {
        stall_ex = true;
        multi_cycle_dispatched = true;
        goto ex_done;
      }
      uint64_t tvec = csr.take_exception(CAUSE::ILLEGAL_INSTR, issue_ex_reg.pc,
                                         issue_ex_reg.instr);
      pc_redirect_target = tvec;
      pc_redirect_valid = true;
      flush_pipeline = true;
      trap_pending = true;
      scoreboard.complete(issue_ex_reg.rob_index, 0, 0);
      multi_cycle_dispatched = true;
      goto ex_done;
    }

    if (fcsr_flags != 0) {
      csr.set_fflags(fcsr_flags);
    }

    // FP stores (opcode 0x27) wrote directly to memory via f_inst/d_inst,
    // bypassing the store buffer.  Clear is_store so Commit_stage does not
    // call commit_store() (which would desynchronise the spec FIFO).
    if (issue_ex_reg.opcode == 0x27) {
      scoreboard[issue_ex_reg.rob_index].is_store = false;
    }

#ifdef ENABLE_AXI_PORT
    if (fp_load_dcache_miss) {
      // The refill is done already. The result is ready after the same fill
      // tail as an integer load miss.
      int t = 0;
      while (t < DMISS_TAIL_SLOTS && dmiss_tail[t].busy) t++;
      if (t < DMISS_TAIL_SLOTS && dmiss_extra > 0) {
        dmiss_tail[t].busy = true;
        dmiss_tail[t].remaining = dmiss_extra;
        dmiss_tail[t].result = fpu_result;
        dmiss_tail[t].trans_id = issue_ex_reg.rob_index;
        dmiss_tail[t].rd = issue_ex_reg.rd;
      } else {
        scoreboard.complete(issue_ex_reg.rob_index, fpu_result, issue_ex_reg.rd);
      }
    } else
#endif
    if (fp_load_dcache_miss) {
      // FP load miss: same refill timing as an integer load miss. The FP
      // register is already written by execute(); this only delays completion.
      int fp_slot = dcache_miss_free_slot();
      if (fp_slot < 0) fp_slot = 0; // defensive fallback
      auto &dmf = dcache_miss_fu[fp_slot];
      dmf.busy = true;
#ifdef ENABLE_AXI_CONTENTION
      // Pass the loaded value so it is echoed back through the AXI channel.
      axi_top->request(AxiM::DCACHE, fp_load_pa, false, fpu_result);
#else
      dmf.remaining = dcache_miss_penalty - 1;
#endif
      dmf.result = fpu_result;
      dmf.trans_id = issue_ex_reg.rob_index;
      dmf.rd = issue_ex_reg.rd;
    } else if (latency <= 1) {
      // Single-cycle FPU ops (FMV, FCLASS, etc.): complete immediately.
      scoreboard.complete(issue_ex_reg.rob_index, fpu_result, issue_ex_reg.rd);
    } else if (latency > 5) {
      // FP divide/sqrt: iterative, non-pipelined. If it is busy, the op waits
      // in the wrapper's hold register and starts when the unit frees.
      auto &dst = fpu_divsqrt_fu.busy ? fpu_divsqrt_hold : fpu_divsqrt_fu;
      dst.busy = true;
      dst.remaining = latency - 1;
      dst.result = fpu_result;
      dst.trans_id = issue_ex_reg.rob_index;
      dst.rd = issue_ex_reg.rd;
    } else {
      // Pipelined addmul/convert: place in a free slot (Issue stalls if all busy).
      int slot = -1;
      for (int fs = 0; fs < FPU_SLOTS; fs++) if (!fpu_pipe[fs].busy) { slot = fs; break; }
      if (slot < 0) slot = 0; // fallback (should not happen: issue stalls when full)
      fpu_pipe[slot].busy = true;
      fpu_pipe[slot].remaining = latency - 1;
      fpu_pipe[slot].result = fpu_result;
      fpu_pipe[slot].trans_id = issue_ex_reg.rob_index;
      fpu_pipe[slot].rd = issue_ex_reg.rd;
    }
    multi_cycle_dispatched = true;
  }

// 5. Complete instruction in scoreboard: result stored here until commit.
//    Multi-cycle FUs (MUL/DIV/D$-miss) call complete() themselves when they
//    finish.
ex_done:
  if (!multi_cycle_dispatched && issue_ex_reg.rob_index >= 0) {
    scoreboard.complete(issue_ex_reg.rob_index, result, issue_ex_reg.rd);
  }

  if (trap_pending) {
    // Synchronous trap: commit everything older than the trapping
    // instruction first, so the handler sees their results.

    while (scoreboard.head_ready() &&
           scoreboard.get_head_index() != issue_ex_reg.rob_index) {
      const auto &entry = scoreboard.get_head();
      if (entry.rd != 0 && !entry.writes_to_fp_reg) {

        register_bank->setValue(entry.rd, entry.result);
      }
      if (entry.is_store) {
        store_buffer.commit_store(scoreboard.get_head_index());
      }
      scoreboard.retire();
    }
    // Now drain committed stores to memory so trap handler sees them.
    {
      uint64_t sb_addr, sb_data;
      int sb_size;
      while (store_buffer.drain_one(sb_addr, sb_data, sb_size)) {
        if (sb_size == 8)
          mem_intf->writeDataMem64(sb_addr, sb_data, sb_size);
        else
          mem_intf->writeDataMem(sb_addr, static_cast<uint32_t>(sb_data),
                                 sb_size);
      }
    }

    scoreboard.flush();
    store_buffer.flush_speculative();
    for (int i = 0; i < dcache_miss_slots_active; i++) {
#ifdef ENABLE_AXI_CONTENTION
      if (dcache_miss_fu[i].busy && dcache_miss_fu[i].trans_id != DMISS_HOLD) axi_top->ack(AxiM::DCACHE);
#endif
      dcache_miss_fu[i].busy = false;
    }
    mul_fu.busy = div_fu.busy = false;
    for (auto &lh : load_hit_pipe) lh.busy = false;
  for (auto &dt : dmiss_tail) dt.busy = false;
    for (auto &dt : dmiss_tail) dt.busy = false;
    for (int fs = 0; fs < FPU_SLOTS; fs++) fpu_pipe[fs].busy = false;
  fpu_divsqrt_fu.busy = false;
  fpu_divsqrt_hold.busy = false;
    multi_cycle_dispatched = true;
    load_reservation_valid = false;
  }
}

// =============================================================================
// Commit Stage (Architectural Commit)
// =============================================================================

void CPURV64P6_Cycle::Commit_stage() {
  if (store_drain_remaining > 0) {
    store_drain_remaining--;
  }

  // Drain one committed store per cycle, whether or not anything commits.
  // store_write_penalty is 0, so the drain never waits.
  if (store_drain_remaining == 0) {
    uint64_t addr, data;
    int size;
    if (store_buffer.drain_one(addr, data, size)) {
      if (size == 8)
        mem_intf->writeDataMem64(addr, data, size);
      else
        mem_intf->writeDataMem(addr, static_cast<uint32_t>(data), size);

      store_drain_remaining = store_write_penalty;

      // Log recent stores for post-mortem analysis
      auto &rs = recent_stores[recent_store_idx % RECENT_STORE_LOG_SIZE];
      rs.pa = addr;
      rs.data = data;
      rs.size = size;
      rs.pc = pc_current;
      rs.cycle = stats.cycles;
      recent_store_idx++;
    }
  }

  for (int port = 0; port < 2; ++port) {
    if (!scoreboard.head_ready())
      break;

    const auto &entry = scoreboard.get_head();
    const int head_idx = scoreboard.get_head_index();

    // 1. Store commit: move from speculative queue to committed queue.
    //    drain_one() above will write it to memory next cycle.
    if (entry.is_store) {
      if (store_buffer.commit_is_full()) {
        break; // Stall commit until committed queue drains
      }
      bool ok = store_buffer.commit_store(head_idx);
      if (!ok) {
        std::cerr << "[BUG] commit_store failed: spec queue empty at PC=0x"
                  << std::hex << entry.pc << std::dec << "\n";
      }
    }

    // 2. Architectural register update.
    if (entry.rd != 0) {
      if (entry.writes_to_fp_reg) {
        auto &clob = scoreboard.fp_clobber[entry.rd];
        if (clob.trans_id == head_idx) {
          clob.busy = false;
          clob.trans_id = -1;
        }
      } else {
        register_bank->setValue(entry.rd, entry.result);
        auto &clob = scoreboard.rd_clobber[entry.rd];
        if (clob.trans_id == head_idx) {
          clob.busy = false;
          clob.trans_id = -1;
        }
      }
    }

    // 3. Statistics and trace.
    stats.instructions++;
    if (perf)
      perf->instructionsInc();
    pending_priv_switch =
        false; // instruction committed -> priv switch is architecturally visible
    commit_count_this_cycle++;
    committed_pc_this_cycle = entry.pc;
    pc_current = entry.pc;

    if (csr.priv == PrivMode::M)
      stats.m_instrs++;
    else if (csr.priv == PrivMode::S) {
      stats.s_instrs++;
    } else {
      stats.u_instrs++;
    }

    // 4. Retire: advance scoreboard head pointer.
    scoreboard.retire();
  }

  if (commit_count_this_cycle == 2)
    stats.dual_commits++;
}

// =============================================================================
// Helpers
// =============================================================================

bool CPURV64P6_Cycle::cpu_process_IRQ() {
  int cause = csr.pending_interrupt();
  if (cause < 0)
    return false;

  // The EPC has to be found before the flush: it is the oldest uncommitted
  // instruction, i.e. the scoreboard head, or the oldest latch if the
  // scoreboard is empty.
  uint64_t irq_epc;
  if (pending_priv_switch) {
    irq_epc = pending_priv_switch_epc;
    pending_priv_switch = false;
  } else {
    if (!scoreboard.is_empty()) {
      irq_epc = scoreboard.get_head().pc;
    } else if (issue_ex_reg.valid) {
      irq_epc = issue_ex_reg.pc;
    } else if (id_issue_reg.valid) {
      irq_epc = id_issue_reg.pc;
    } else if (fetch_id_reg.valid) {
      irq_epc = fetch_id_reg.pc;
    } else if (pcgen_fetch_reg.valid) {
      irq_epc = pcgen_fetch_reg.pc;
    } else {
      irq_epc = next_pc;
    }
  }


  scoreboard.flush();
  store_buffer.flush_speculative();
  for (int i = 0; i < dcache_miss_slots_active; i++) {
#ifdef ENABLE_AXI_CONTENTION
    if (dcache_miss_fu[i].busy && dcache_miss_fu[i].trans_id != DMISS_HOLD) axi_top->ack(AxiM::DCACHE);
#endif
    dcache_miss_fu[i].busy = false;
  }
  mul_fu.busy = div_fu.busy = false;
  for (auto &lh : load_hit_pipe) lh.busy = false;
  for (auto &dt : dmiss_tail) dt.busy = false;
  for (int fs = 0; fs < FPU_SLOTS; fs++) fpu_pipe[fs].busy = false;
  fpu_divsqrt_fu.busy = false;
  fpu_divsqrt_hold.busy = false;
  stall_ex = false; // Cancel any pending EX replay

  // Invalidate any outstanding LR reservation: per RISC-V spec, interrupts
  // must break LR/SC sequences to prevent livelock across interrupt handlers.
  load_reservation_valid = false;

  uint64_t tvec = csr.take_interrupt(static_cast<uint64_t>(cause), irq_epc);
  pc_redirect_target = tvec;
  pc_redirect_valid = true;
  flush_pipeline = true;
  trap_pending = true;
  wfi_stall = false; // Wake from WFI
  return true;
}

void CPURV64P6_Cycle::call_interrupt(tlm::tlm_generic_payload &m_trans,
                                     sc_core::sc_time &delay) {
  interrupt = true;
  memcpy(&int_cause, m_trans.get_data_ptr(), sizeof(BaseType));
  delay = sc_core::SC_ZERO_TIME;
}

std::uint64_t CPURV64P6_Cycle::getStartDumpAddress() {
  return register_bank->getValue(Registers<BaseType>::t0);
}

std::uint64_t CPURV64P6_Cycle::getEndDumpAddress() {
  return register_bank->getValue(Registers<BaseType>::t1);
}

void CPURV64P6_Cycle::printStats() const {
  const char *priv_str = (csr.priv == PrivMode::M)   ? "M"
                         : (csr.priv == PrivMode::S) ? "S"
                                                     : "U";
  std::cout << "  Architecture: RV64IMAC (CVA6 6-Stage, M+S+U, sv39 MMU)\n";
  std::cout << "  Final Priv:   " << priv_str << "-mode\n";
  std::cout << "  Final PC:     0x" << std::hex << pc_current << std::dec
            << "\n";
  std::cout << "  M-mode Instr: " << stats.m_instrs << "\n";
  std::cout << "  S-mode Instr: " << stats.s_instrs << "\n";
  std::cout << "  U-mode Instr: " << stats.u_instrs << "\n";
  std::cout << "  Cycles:       " << stats.cycles << "\n";
  std::cout << "  Instructions: " << stats.instructions << "\n";
  std::cout << "  CPI:          " << std::fixed << std::setprecision(2)
            << stats.get_cpi() << "\n";
  std::cout << "  IPC:          " << std::fixed << std::setprecision(3)
            << stats.get_ipc() << "\n";
  std::cout << "  Stalls:       " << stats.stalls << "\n";
  std::cout << "  Forwarded:    " << stats.forwarded_reads
            << "  (RAW resolved by fwd)\n";
  std::cout << "  LD/ST Fwd:    " << stats.load_store_forwards
            << "  (loads from store buf)\n";
  std::cout << "  MUL busy:     " << stats.mul_stall_cycles
            << "  (cycles multiplier active)\n";
  std::cout << "  DIV busy:     " << stats.div_stall_cycles
            << "  (cycles divider active)\n";
  {
    uint64_t ia = icache.get_accesses(), im = icache.get_misses();
    uint64_t da = dcache.get_accesses(), dm = dcache.get_misses();
    std::cout << "  I$ accesses:  " << ia << "\n";
    if (ia > 0)
      std::cout << "  I$ miss rate: " << std::fixed << std::setprecision(2)
                << (100.0 * im / ia) << "%  (" << im << " misses, "
                << stats.icache_miss_cycles << " stall cycles)\n";
    std::cout << "  D$ accesses:  " << da << "\n";
    if (da > 0)
      std::cout << "  D$ miss rate: " << std::fixed << std::setprecision(2)
                << (100.0 * dm / da) << "%  (" << dm << " misses, "
                << stats.dcache_miss_cycles << " stall cycles)\n";
  }
  std::cout << "  Load-use stalls: " << stats.load_use_stall_cycles
            << "  (1-cycle penalty per D$-hit/fwd load)\n";
  if (mmu) {
    const auto &ms = mmu->stats;
    uint64_t it = ms.itlb_hits + ms.itlb_misses;
    uint64_t dt = ms.dtlb_hits + ms.dtlb_misses;
    if (it > 0)
      std::cout << "  ITLB miss rt: " << std::fixed << std::setprecision(2)
                << (100.0 * ms.itlb_misses / it) << "%  (" << ms.itlb_misses
                << " misses, " << stats.itlb_miss_cycles << " stall cycles)\n";
    if (dt > 0)
      std::cout << "  DTLB miss rt: " << std::fixed << std::setprecision(2)
                << (100.0 * ms.dtlb_misses / dt) << "%  (" << ms.dtlb_misses
                << " misses, " << stats.dtlb_miss_cycles << " stall cycles, "
                << ms.ptw_walks << " PTW walks)\n";
  }
  std::cout << "  Dual commits: " << stats.dual_commits
            << "  (cycles where 2 instrs committed)\n";
  std::cout << "  Load->addr bubbles: " << stats.load_addr_events
            << "  (B9 gather/pointer-chase penalties)\n";
  std::cout << "  DIAG I$+D$ co-stall cycles: " << diag_costall_cycles
            << "  (I$ miss AND D$ miss both active same cycle)\n";
  std::cout << "  DIAG zero-commit cycles: " << diag_zero_commit_cycles
            << "  (" << (stats.cycles > 0 ? 100.0 * diag_zero_commit_cycles / stats.cycles : 0)
            << "% of total cycles produce NO forward progress)\n";
  std::cout << "  DIAG stall runs: " << diag_stall_run_count
            << "  avg_len=" << (diag_stall_run_count ? (double)diag_stall_run_sum / diag_stall_run_count : 0.0)
            << "  max_len=" << diag_stall_run_max << "\n";
  std::cout << "  DIAG if_empty cycles: " << diag_if_empty_cycles
            << "  (" << (stats.cycles > 0 ? 100.0 * diag_if_empty_cycles / stats.cycles : 0)
            << "% -- RTL if_empty was 6.8%)\n";
  if (stats.cycles > 0)
    std::cout << "  Dual commit rate: " << std::fixed << std::setprecision(1)
              << (100.0 * stats.dual_commits / stats.cycles) << "%\n";
  std::cout << "  Flushes:      " << stats.flushes << "\n";
  std::cout << "  Branches:     " << stats.branches << "\n";
  std::cout << "  Mispredicts:  " << stats.branch_mispredicts << "\n";
  std::cout << "    by kind:    cond " << stats.mp_cond << ", jal " << stats.mp_jal
            << ", ret " << stats.mp_ret << ", jalr " << stats.mp_jalr
            << ", BTB-alias " << stats.mp_alias << "\n";
  if (stats.branches > 0) {
    std::cout << "  Predict Rate: " << std::fixed << std::setprecision(1)
              << (100.0 * (stats.branches - stats.branch_mispredicts) /
                  stats.branches)
              << "%\n";
  }
  std::cout << "  Trace entries: " << pipeline_trace.size() << "\n";
#ifdef ENABLE_AXI_PORT
  std::cout << "  AXI port: " << axi_blocking_cycles
            << " cycles with the pipeline waiting on blocking AXI accesses\n"
            << "    blocking reads: " << axi_blk_uncached << " uncached (last at 0x" << std::hex
            << axi_last_uncached << std::dec << "), " << axi_blk_cached
            << " cacheable but line not in D$, " << axi_blk_linefill << " FP-load line fills; "
            << axi_blk_wq_full << " cycles waiting for write-queue room\n";
#endif
}

void CPURV64P6_Cycle::dumpPipelineTrace(const std::string &filename) const {
  std::ofstream ofs(filename);
  if (!ofs.is_open()) {
    std::cerr << "[ERROR] Could not open " << filename << " for writing."
              << std::endl;
    return;
  }

  ofs << "cycle,pc_pcgen,pc_fetch,pc_id,pc_issue,pc_ex,pc_commit,"
      << "pcgen_valid,fetch_valid,id_valid,issue_valid,ex_valid,commit_valid,"
      << "stall_pcgen,stall_fetch,stall_issue,flush\n";

  size_t size = pipeline_trace.size();
  size_t start = (size < trace_limit) ? 0 : trace_idx;
  for (size_t i = 0; i < size; ++i) {
    const auto &e = pipeline_trace[(start + i) % trace_limit];
    ofs << e.cycle << ","
        << "0x" << std::hex << e.pc_pcgen << ","
        << "0x" << e.pc_fetch << ","
        << "0x" << e.pc_id << ","
        << "0x" << e.pc_issue << ","
        << "0x" << e.pc_ex << ","
        << "0x" << e.pc_commit << "," << std::dec << e.pcgen_valid << ","
        << e.fetch_valid << "," << e.id_valid << "," << e.issue_valid << ","
        << e.ex_valid << "," << e.commit_valid << "," << e.is_stall_pcgen << ","
        << e.is_stall_fetch << "," << e.is_stall_issue << "," << e.is_flush
        << "\n";
  }

  ofs.close();
  std::cout << "  Pipeline trace written to: " << filename << " ("
            << pipeline_trace.size() << " entries)" << std::endl;
}

#ifdef ENABLE_AXI_PORT
// AXI port build: helpers that move the memory data over AXI.

void CPURV64P6_Cycle::attach_axi_port(riscv_axi::AxiPortIf *port,
                                      sc_core::sc_in<bool> *cp,
                                      sc_core::sc_time period) {
  axi_top = port;
  clk_port = cp;
  clock_period = period;
}

void CPURV64P6_Cycle::add_cacheable_region(uint64_t from, uint64_t to) {
  if (from > to)
    SC_REPORT_ERROR("cycle6_cva6", "cacheable region has from > to");
  cacheable_regions.push_back({from, to});
}

void CPURV64P6_Cycle::wait_posedge() {
  if (clk_port)
    sc_core::wait(clk_port->posedge_event());
  else if (clk)
    sc_core::wait(clk->posedge_event());
  else
    sc_core::wait(clock_period);
}

// One cycle where the whole pipeline waits for an AXI access. It is counted
// like any other cycle.
void CPURV64P6_Cycle::axi_wait_cycle() {
  wait_posedge();
  stats.cycles++;
  axi_blocking_cycles++;
  csr.tick_counters(0);
}

uint64_t CPURV64P6_Cycle::extract_load(const uint8_t *line, uint64_t off,
                                       uint8_t funct3) {
  uint64_t raw = 0;
  const int n = (funct3 & 3) == 0 ? 1 : (funct3 & 3) == 1 ? 2 : (funct3 & 3) == 2 ? 4 : 8;
  for (int i = 0; i < n; i++)
    raw |= static_cast<uint64_t>(line[off + i]) << (8 * i);
  switch (funct3) {
  case 0x0: return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(raw)));
  case 0x1: return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(raw)));
  case 0x2: return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(raw)));
  default:  return raw; // ld, lbu, lhu, lwu: already zero-extended by n
  }
}

uint64_t CPURV64P6_Cycle::axi_blocking_read(uint64_t addr, int size) {
  while (!axi_top->post_read(addr, size))
    axi_wait_cycle();
  do {
    axi_wait_cycle();
  } while (!axi_top->read_done());
  uint64_t v = axi_top->read_value();
  if (axi_top->read_error())
    logger->warn("AXI error response on read of {:#x} (size {})", addr, size);
  axi_top->read_ack();
  return v;
}

// Refill the D$ line for addr and wait for it. The tag must be there
// already, Cache::access() allocates it.
void CPURV64P6_Cycle::axi_blocking_line_fill(uint64_t addr) {
  const uint64_t la = dcache.line_base(addr);
  axi_blk_linefill++;
  while (!axi_top->post_read(la, -1))
    axi_wait_cycle();
  do {
    axi_wait_cycle();
  } while (!axi_top->read_done());
  if (axi_top->read_error())
    logger->warn("AXI error response on D$ line read of {:#x}", la);
  // The queue is in order, so memory has every earlier store already. The
  // pending patches for this line are older than the data just read.
  for (auto it = dline_patches.begin(); it != dline_patches.end();)
    it = (dcache.line_base(it->addr) == la) ? dline_patches.erase(it) : it + 1;
  dcache.fill(la, axi_top->read_line());
  axi_top->read_ack();
}

// Reads for atomics, page table walks, FP loads, misaligned and uncached
// loads. Use the D$ line if it is there, else one AXI read after all earlier
// writes.
uint64_t CPURV64P6_Cycle::axi_mem_read(uint64_t addr, int size) {
  if (is_cacheable(addr)) {
    if (const uint8_t *l = dcache.line_data(addr)) {
      const uint64_t off = addr & (dcache.line_bytes() - 1);
      if (off + size <= dcache.line_bytes()) {
        uint64_t v = 0;
        for (int i = 0; i < size; i++)
          v |= static_cast<uint64_t>(l[off + i]) << (8 * i);
        return v;
      }
    }
  }
  if (is_cacheable(addr)) {
    axi_blk_cached++;
  } else {
    axi_blk_uncached++;
    axi_last_uncached = addr;
  }
  return axi_blocking_read(addr, size);
}

// All writes (store buffer, FP stores, atomics, PTE updates) go to AXI. The
// D$ is write through without allocate: a line that is there is updated, and
// a line that is still being refilled gets the bytes when it arrives.
void CPURV64P6_Cycle::axi_mem_write(uint64_t addr, uint64_t value, int size) {
  const bool cacheable = is_cacheable(addr);
  if (cacheable) {
    if (!dcache.patch(addr, value, size) && dcache.tag_present(addr))
      dline_patches.push_back({addr, value, size});
  }
  while (!axi_top->post_write(addr, value, size, !cacheable || is_nonidempotent(addr))) {
    axi_blk_wq_full++;
    axi_wait_cycle();
  }
}
#endif // ENABLE_AXI_PORT

} // namespace riscv_tlm
