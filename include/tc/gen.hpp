#pragma once
// Seeded synthetic ITCH stream generator. Keeps the live order set so that
// cancels/deletes/executes/replaces reference real orders, random-walks each
// symbol's mid, and uses a message mix close to a real NASDAQ day
// (Add ~46%, Delete ~37%, Replace ~9%, Execute ~4%, Cancel ~2%, Trade ~2%).
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "tc/itch.hpp"

namespace tc {

class ItchGenerator {
 public:
  struct Config {
    uint64_t seed = 42;
    uint32_t symbols = 64;
    uint32_t max_live_orders = 1u << 16;   // per generator
    uint32_t spread_ticks = 2;
    uint32_t depth_ticks = 40;             // orders placed within [mid - depth, mid + depth]; 1 tick = 1 cent
  };

  explicit ItchGenerator(Config c) : cfg_(c), rng_(c.seed), syms_(c.symbols) {
    for (uint32_t i = 0; i < c.symbols; ++i) {
      syms_[i].name = "SYM" + std::to_string(i);
      syms_[i].name.resize(8, ' ');
      syms_[i].mid = 100 * (1000 + (rng_() % 20'000));   // whole cents, $10.00 .. $209.99 (4 implied decimals)
    }
    live_.reserve(c.max_live_orders);
  }

  // Emits the session preamble (system event + stock directory). Returns false if out of space.
  bool preamble(itch::Encoder& e) {
    if (!e.system_event(0, ts_, 'O')) return false;
    for (uint32_t i = 0; i < cfg_.symbols; ++i) if (!e.stock_directory(uint16_t(i + 1), ts_, syms_[i].name)) return false;
    return e.system_event(0, ts_, 'Q');
  }

  // Emits one message. Returns false if the encoder is full.
  bool next(itch::Encoder& e) {
    ts_ += 1 + (rng_() % 2000);  // ~1us between messages
    // At the cap, delete: an add that is not tracked could never be removed again.
    if (live_.size() >= cfg_.max_live_orders) return emit_delete(e);
    const uint32_t r = rng_() % 1000;
    if (live_.size() < 32 || r < 460 || live_.size() < cfg_.max_live_orders / 8) return emit_add(e);
    if (r < 830) return emit_delete(e);
    if (r < 920) return emit_replace(e);
    if (r < 960) return emit_execute(e);
    if (r < 980) return emit_cancel(e);
    return emit_trade(e);
  }
  uint64_t next_ref() const noexcept { return next_ref_; }
  size_t live_orders() const noexcept { return live_.size(); }

 private:
  struct Sym { std::string name; uint32_t mid; };
  struct Live { uint64_t ref; uint32_t sym; uint32_t qty; char side; };

  uint32_t pick_sym() { return rng_() % cfg_.symbols; }
  size_t pick_live() { return rng_() % live_.size(); }
  uint32_t lot() { static const uint32_t lots[] = {100, 100, 100, 200, 300, 500, 1000, 42, 42}; return lots[rng_() % 9]; }

  bool emit_add(itch::Encoder& e) {
    const uint32_t s = pick_sym();
    Sym& S = syms_[s];
    // The mid stays fixed so that bids and asks can never cross, as on a real exchange feed.
    const char side = (rng_() & 1) ? 'B' : 'S';
    const uint32_t off = rng_() % cfg_.depth_ticks;
    const uint32_t dist = 100 * (cfg_.spread_ticks + off);
    const uint32_t price = side == 'B' ? S.mid - dist : S.mid + dist;
    const uint32_t q = lot();
    if (!e.add(uint16_t(s + 1), ts_, next_ref_, side, q, S.name, price)) return false;
    if (live_.size() < cfg_.max_live_orders) live_.push_back({next_ref_, s, q, side});
    ++next_ref_;
    return true;
  }
  bool emit_delete(itch::Encoder& e) {
    const size_t i = pick_live(); const Live L = live_[i];
    if (!e.del(uint16_t(L.sym + 1), ts_, L.ref)) return false;
    live_[i] = live_.back(); live_.pop_back();
    return true;
  }
  bool emit_cancel(itch::Encoder& e) {
    const size_t i = pick_live(); Live& L = live_[i];
    const uint32_t q = L.qty > 100 ? 100 : L.qty;   // partial (or full when tiny)
    if (!e.cancel(uint16_t(L.sym + 1), ts_, L.ref, q)) return false;
    if (q >= L.qty) { live_[i] = live_.back(); live_.pop_back(); } else L.qty -= q;
    return true;
  }
  bool emit_execute(itch::Encoder& e) {
    const size_t i = pick_live(); Live& L = live_[i];
    const uint32_t q = (rng_() & 1) ? L.qty : (L.qty + 1) / 2;
    if (!e.execute(uint16_t(L.sym + 1), ts_, L.ref, q, ++match_)) return false;
    if (q >= L.qty) { live_[i] = live_.back(); live_.pop_back(); } else L.qty -= q;
    return true;
  }
  bool emit_replace(itch::Encoder& e) {
    const size_t i = pick_live(); Live& L = live_[i];
    const Sym& S = syms_[L.sym];
    const uint32_t dist = 100 * (cfg_.spread_ticks + rng_() % cfg_.depth_ticks);
    const uint32_t price = L.side == 'B' ? S.mid - dist : S.mid + dist;  // a replace keeps its side
    const uint32_t q = lot();
    if (!e.replace(uint16_t(L.sym + 1), ts_, L.ref, next_ref_, q, price)) return false;
    L.ref = next_ref_++; L.qty = q;
    return true;
  }
  bool emit_trade(itch::Encoder& e) {
    const uint32_t s = pick_sym(); const Sym& S = syms_[s];
    return e.trade(uint16_t(s + 1), ts_, (rng_() & 1) ? 'B' : 'S', lot(), S.name, S.mid, ++match_);
  }

  Config cfg_;
  std::mt19937_64 rng_;
  std::vector<Sym> syms_;
  std::vector<Live> live_;
  uint64_t next_ref_ = 1, match_ = 0;
  uint64_t ts_ = 4ULL * 3600 * 1'000'000'000;  // 04:00:00 ns since midnight
};

}  // namespace tc
