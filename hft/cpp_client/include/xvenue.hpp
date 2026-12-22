// xvenue.hpp — Phase 7: cross-venue touch cache in shared memory.
//
// The C++ client speaks to ONE venue per process (EXCHANGE_URL), so the
// finale's multi_venue mode runs two bots, VENUE=0 and VENUE=1, that share
// this POD region (XVENUE_SHM names it). Each strategy writes its own venue's
// top of book for a symbol and reads the other venue's, to spot a crossed NBBO
// (a stale quote to pick off) and to avoid posting a passive quote that the
// other venue already trades through.
//
// Layout: 128 symbol slots, open addressing on a hash of the name. Each slot
// has one seqlock-protected Touch per venue; only that venue's strategy writes
// it (single writer), the other only reads. Claiming a slot for a new symbol
// is a CAS on `state` (0 empty -> 1 claiming -> 2 ready), so both processes
// agree on the slot without a lock.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace xvenue {

struct Touch {  // one venue's top of book for one symbol
  double bid = 0, ask = 0;
  std::int32_t bid_qty = 0, ask_qty = 0;
  std::int64_t stamp_ns = 0;  // gateway receive time of the snapshot
};

struct alignas(64) Slot {
  std::atomic<std::uint32_t> state;  // 0 empty, 1 claiming, 2 ready
  char name[16];
  struct alignas(64) Side {
    std::atomic<std::uint32_t> seq;  // odd while being written
    Touch t;
  } venue[2];
};

constexpr int kSlots = 128;
struct Region {
  std::atomic<std::uint64_t> magic;
  Slot slots[kSlots];
};
constexpr std::uint64_t kMagic = 0x7876656e75653037ULL;  // "xvenue07"
static_assert(std::is_trivially_destructible<Region>::value, "shared POD region");

class Cache {
 public:
  // Maps (creating if needed) the region `name`. `venue` is 0 or 1.
  bool open(const char* name, int venue) {
    venue_ = venue;
    const int fd = ::shm_open(name, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return false;
    struct stat st {};
    if (::fstat(fd, &st) != 0 ||
        (st.st_size < static_cast<off_t>(sizeof(Region)) && ::ftruncate(fd, sizeof(Region)) != 0)) {
      ::close(fd);
      return false;
    }
    void* p = ::mmap(nullptr, sizeof(Region), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) return false;
    r_ = static_cast<Region*>(p);  // ftruncate zero-fills: an all-zero Region is a valid empty cache
    r_->magic.store(kMagic, std::memory_order_release);
    return true;
  }
  bool ok() const { return r_ != nullptr; }
  int venue() const { return venue_; }

  // Slot for `symbol`, claimed if new; nullptr if the table is full or another
  // process is claiming it right now (try again on the next snapshot).
  Slot* slot(std::string_view symbol) {
    if (!r_ || symbol.empty() || symbol.size() >= sizeof(Slot::name)) return nullptr;
    std::uint32_t h = 2166136261u;  // FNV-1a
    for (char c : symbol) h = (h ^ static_cast<unsigned char>(c)) * 16777619u;
    for (int i = 0; i < kSlots; ++i) {
      Slot& s = r_->slots[(h + static_cast<std::uint32_t>(i)) % kSlots];
      std::uint32_t st = s.state.load(std::memory_order_acquire);
      if (st == 0) {
        if (s.state.compare_exchange_strong(st, 1, std::memory_order_acq_rel)) {
          std::memset(s.name, 0, sizeof(s.name));
          std::memcpy(s.name, symbol.data(), symbol.size());
          s.state.store(2, std::memory_order_release);
          return &s;
        }
      }
      if (st == 1) return nullptr;  // being claimed by the other process
      if (st == 2 && symbol == std::string_view(s.name, strnlen(s.name, sizeof(s.name)))) return &s;
    }
    return nullptr;
  }

  void write(Slot& s, const Touch& t) {  // single writer: this venue's strategy
    auto& v = s.venue[venue_];
    const std::uint32_t q = v.seq.load(std::memory_order_relaxed);
    v.seq.store(q + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    v.t = t;
    v.seq.store(q + 2, std::memory_order_release);
  }

  // The other venue's touch; false if never written or mid-write twice in a row.
  bool read_other(const Slot& s, Touch& out) const {
    const auto& v = s.venue[1 - venue_];
    for (int tries = 0; tries < 2; ++tries) {
      const std::uint32_t a = v.seq.load(std::memory_order_acquire);
      if (a & 1u) continue;
      out = v.t;
      std::atomic_thread_fence(std::memory_order_acquire);
      if (v.seq.load(std::memory_order_relaxed) == a) return a != 0;
    }
    return false;
  }

 private:
  Region* r_ = nullptr;
  int venue_ = 0;
};

}  // namespace xvenue
