// SPDX-License-Identifier: GPL-3.0-or-later
// Memory controller for a RAM without byte enables.
//
// The RAM only reads and writes whole words (word_bytes wide). A write that
// does not cover a whole word needs a read-modify-write (RMW): read the word,
// put the new bytes in, write it back.
//
// Without the merge buffer (entries = 0) every partial word is one RMW at
// once. With it, partial writes go into a small buffer, one entry per RAM
// word, and later writes to the same word merge into that entry. An entry
// leaves the buffer when a new word needs its place (least recently used
// first) or at flush(): as a plain write when all its bytes are known,
// otherwise as one RMW for all the writes merged into it. Reads see the
// buffered bytes, so the data is always the newest.
//
// With keep_reads, words read from the RAM stay in the buffer as clean
// entries. A partial write to such a word needs no RAM read later.
//
// Every call returns the RAM cycles it used (t_read, t_modify, t_write per
// operation, not pipelined); the caller turns them into time.
#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <vector>

class RamMergeCtrl {
 public:
  struct Config {
    unsigned word_bytes = 8; // RAM word width in bytes
    unsigned entries = 0;    // merge buffer entries, 0: one RMW per partial word
    bool keep_reads = false; // keep words read from the RAM as clean entries
    unsigned t_read = 2, t_modify = 1, t_write = 1;
  };
  struct Stats {
    uint64_t ram_reads = 0, ram_writes = 0; // RAM operations
    uint64_t rmws = 0;                      // read-modify-writes (each also counted above)
    uint64_t full_writes = 0;               // words written without a read
    uint64_t merges = 0;                    // writes merged into an entry
    uint64_t buffer_reads = 0;              // reads answered from the buffer
    uint64_t cycles = 0;                    // RAM cycles in total
  };

  RamMergeCtrl(const Config &c, std::function<uint8_t(uint64_t)> rd, std::function<void(uint64_t, uint8_t)> wr)
      : cfg_(c), rd_(std::move(rd)), wr_(std::move(wr)), buf_(c.entries) {
    for (auto &e : buf_) {
      e.data.resize(c.word_bytes);
      e.valid.resize(c.word_bytes);
    }
  }

  const Config &config() const { return cfg_; }
  const Stats &stats() const { return st_; }

  // Write the bytes with strb set, data[i] goes to addr + i.
  unsigned write(uint64_t addr, const uint8_t *data, const bool *strb, unsigned n) {
    unsigned cyc = 0;
    for_words(addr, n, [&](uint64_t w, unsigned lo, unsigned hi, unsigned src) {
      unsigned cnt = 0;
      for (unsigned i = lo; i < hi; i++) cnt += strb[src + i - lo] ? 1 : 0;
      if (cnt == 0) return;
      Entry *e = find(w);
      if (cnt == cfg_.word_bytes) { // whole word: no read needed
        if (e) e->used = false;     // replaced completely
        for (unsigned i = 0; i < cfg_.word_bytes; i++) wr_(w * cfg_.word_bytes + i, data[src + i]);
        cyc += ram_write(true);
        return;
      }
      if (!e && cfg_.entries == 0) { // no buffer: RMW now
        for (unsigned i = lo; i < hi; i++)
          if (strb[src + i - lo]) wr_(w * cfg_.word_bytes + i, data[src + i - lo]);
        cyc += rmw();
        return;
      }
      if (e) {
        st_.merges++;
      } else {
        cyc += allocate(w, e);
      }
      for (unsigned i = lo; i < hi; i++) {
        if (!strb[src + i - lo]) continue;
        e->data[i] = data[src + i - lo];
        e->valid[i] = true;
      }
      e->dirty = true;
      e->last_use = ++clock_;
    });
    st_.cycles += cyc;
    return cyc;
  }

  // Read n bytes at addr into out.
  unsigned read(uint64_t addr, uint8_t *out, unsigned n) {
    unsigned cyc = 0;
    for_words(addr, n, [&](uint64_t w, unsigned lo, unsigned hi, unsigned dst) {
      Entry *e = find(w);
      if (e && all_valid(*e)) {
        st_.buffer_reads++;
        e->last_use = ++clock_;
        for (unsigned i = lo; i < hi; i++) out[dst + i - lo] = e->data[i];
        return;
      }
      cyc += cfg_.t_read;
      st_.ram_reads++;
      std::vector<uint8_t> word(cfg_.word_bytes);
      for (unsigned i = 0; i < cfg_.word_bytes; i++) word[i] = rd_(w * cfg_.word_bytes + i);
      if (e) { // put the buffered bytes over the RAM word
        cyc += cfg_.t_modify;
        for (unsigned i = 0; i < cfg_.word_bytes; i++)
          if (e->valid[i]) word[i] = e->data[i];
        if (cfg_.keep_reads) { // now the entry knows every byte
          e->data = word;
          std::fill(e->valid.begin(), e->valid.end(), true);
        }
        e->last_use = ++clock_;
      } else if (cfg_.keep_reads && cfg_.entries > 0) {
        cyc += allocate(w, e);
        e->data = word;
        std::fill(e->valid.begin(), e->valid.end(), true);
        e->dirty = false;
        e->last_use = ++clock_;
      }
      for (unsigned i = lo; i < hi; i++) out[dst + i - lo] = word[i];
    });
    st_.cycles += cyc;
    return cyc;
  }

  // Write every dirty entry to the RAM (end of the run).
  unsigned flush() {
    unsigned cyc = 0;
    for (auto &e : buf_)
      if (e.used) cyc += evict(e);
    st_.cycles += cyc;
    return cyc;
  }

 private:
  struct Entry {
    bool used = false, dirty = false;
    uint64_t word = 0, last_use = 0;
    std::vector<uint8_t> data;
    std::vector<bool> valid;
  };

  // Call f(word index, first byte, end byte, offset in the caller's buffer)
  // for every RAM word that [addr, addr + n) touches.
  template <typename F> void for_words(uint64_t addr, unsigned n, F f) {
    const unsigned wb = cfg_.word_bytes;
    unsigned done = 0;
    while (done < n) {
      const uint64_t a = addr + done;
      const unsigned lo = static_cast<unsigned>(a % wb);
      const unsigned hi = (n - done < wb - lo) ? lo + (n - done) : wb;
      f(a / wb, lo, hi, done);
      done += hi - lo;
    }
  }
  Entry *find(uint64_t w) {
    for (auto &e : buf_)
      if (e.used && e.word == w) return &e;
    return nullptr;
  }
  bool all_valid(const Entry &e) const {
    for (bool v : e.valid)
      if (!v) return false;
    return true;
  }
  unsigned ram_write(bool full) {
    st_.ram_writes++;
    if (full) st_.full_writes++;
    return cfg_.t_write;
  }
  unsigned rmw() {
    st_.rmws++;
    st_.ram_reads++;
    st_.ram_writes++;
    return cfg_.t_read + cfg_.t_modify + cfg_.t_write;
  }
  // Take a free entry, or the least recently used one, for word w.
  unsigned allocate(uint64_t w, Entry *&out) {
    unsigned cyc = 0;
    Entry *v = nullptr;
    for (auto &e : buf_)
      if (!e.used) { v = &e; break; }
    if (!v) {
      v = &buf_[0];
      for (auto &e : buf_)
        if (e.last_use < v->last_use) v = &e;
      cyc = evict(*v);
    }
    v->used = true;
    v->dirty = false;
    v->word = w;
    std::fill(v->valid.begin(), v->valid.end(), false);
    out = v;
    return cyc;
  }
  // The RAM gets the entry: nothing if it is clean, a plain write if all
  // bytes are known, otherwise an RMW. The data goes to the backing store.
  unsigned evict(Entry &e) {
    e.used = false;
    if (!e.dirty) return 0;
    const bool full = all_valid(e);
    for (unsigned i = 0; i < cfg_.word_bytes; i++)
      if (e.valid[i]) wr_(e.word * cfg_.word_bytes + i, e.data[i]);
    return full ? ram_write(true) : rmw();
  }

  Config cfg_;
  std::function<uint8_t(uint64_t)> rd_;
  std::function<void(uint64_t, uint8_t)> wr_;
  std::vector<Entry> buf_;
  Stats st_;
  uint64_t clock_ = 0;
};
