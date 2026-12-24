#pragma once
// Price-time priority limit order book / matching engine.
//
// Hot-path design (no malloc, no pointer chasing beyond one order node):
//  * Orders live in a preallocated pool; links are 32-bit pool indices, so an
//    Order is 32 bytes (two per 64 B line, four per Apple 128 B line).
//  * Each price level is an intrusive doubly-linked FIFO of orders (head/tail
//    indices + aggregate qty/count). Levels are a dense array indexed by price
//    tick, one array per side: O(1) level lookup, no tree.
//  * Non-empty levels are tracked in a 3-level 64-ary bitmap, so best bid/ask
//    after a level empties is O(1) (three clz/ctz).
//  * order id -> pool index is an open-addressing hash (linear probing,
//    backward-shift deletion, so no tombstones and no rehash on the hot path).
//  * Fills are appended to a caller-drained vector (reserved up front).
#include <cstdint>
#include <cstring>
#include <vector>

namespace tc {

enum class Side : uint8_t { Buy = 0, Sell = 1 };
inline Side other(Side s) noexcept { return Side(uint8_t(s) ^ 1); }

using OrderId = uint64_t;
using Price = uint32_t;   // ticks
using Qty = uint32_t;
constexpr uint32_t kNil = 0xFFFFFFFFu;

struct Order {
  OrderId id;
  Qty qty;        // remaining
  Price price;
  uint32_t prev;  // pool index, kNil at head
  uint32_t next;  // pool index, kNil at tail
  Side side;
  uint8_t _pad[7];
};
static_assert(sizeof(Order) == 32, "Order should be 32 bytes");

struct Level {
  uint32_t head = kNil, tail = kNil;
  uint32_t count = 0;
  uint64_t qty = 0;
};

struct Fill {
  OrderId taker;
  OrderId maker;
  Price price;
  Qty qty;
  Side taker_side;
};

enum class Status : uint8_t { Ok, NotFound, Rejected, PoolFull, Duplicate };

// 3-level 64-ary bitmap over [0, 2^18) prices: O(1) highest/lowest set bit.
class PriceBitmap {
 public:
  static constexpr uint32_t kBits = 1u << 18;
  void set(uint32_t p) noexcept {
    l0_[p >> 6] |= 1ULL << (p & 63);
    l1_[p >> 12] |= 1ULL << ((p >> 6) & 63);
    l2_ |= 1ULL << (p >> 12);
  }
  void clear(uint32_t p) noexcept {
    if ((l0_[p >> 6] &= ~(1ULL << (p & 63))) == 0) {
      if ((l1_[p >> 12] &= ~(1ULL << ((p >> 6) & 63))) == 0) l2_ &= ~(1ULL << (p >> 12));
    }
  }
  bool empty() const noexcept { return l2_ == 0; }
  uint32_t highest() const noexcept {  // precondition: !empty()
    uint32_t i2 = 63 - __builtin_clzll(l2_);
    uint32_t i1 = 63 - __builtin_clzll(l1_[i2]);
    uint32_t w = (i2 << 6) | i1;
    return (w << 6) | (63 - __builtin_clzll(l0_[w]));
  }
  uint32_t lowest() const noexcept {
    uint32_t i2 = __builtin_ctzll(l2_);
    uint32_t i1 = __builtin_ctzll(l1_[i2]);
    uint32_t w = (i2 << 6) | i1;
    return (w << 6) | __builtin_ctzll(l0_[w]);
  }
 private:
  uint64_t l2_ = 0;
  uint64_t l1_[64] = {};
  uint64_t l0_[4096] = {};
};

// Open-addressing u64 -> u32 map; key 0 is reserved (empty slot).
class IdMap {
 public:
  explicit IdMap(uint32_t capacity_pow2) : mask_(capacity_pow2 - 1), keys_(capacity_pow2, 0), vals_(capacity_pow2, 0) {}
  uint32_t find(uint64_t k) const noexcept {
    uint32_t i = hash(k);
    for (;;) {
      const uint64_t kk = keys_[i];
      if (kk == k) return vals_[i];
      if (kk == 0) return kNil;
      i = (i + 1) & mask_;
    }
  }
  bool insert(uint64_t k, uint32_t v) noexcept {  // false if present or full
    if (size_ > (mask_ >> 1) + (mask_ >> 2)) return false;  // keep load <= 0.75
    uint32_t i = hash(k);
    for (;;) {
      const uint64_t kk = keys_[i];
      if (kk == 0) { keys_[i] = k; vals_[i] = v; ++size_; return true; }
      if (kk == k) return false;
      i = (i + 1) & mask_;
    }
  }
  bool erase(uint64_t k) noexcept {
    uint32_t i = hash(k);
    for (;;) {
      const uint64_t kk = keys_[i];
      if (kk == 0) return false;
      if (kk == k) break;
      i = (i + 1) & mask_;
    }
    // backward-shift deletion
    uint32_t j = i;
    for (;;) {
      j = (j + 1) & mask_;
      const uint64_t kj = keys_[j];
      if (kj == 0) break;
      const uint32_t h = hash(kj);
      // can slot j move to i? yes iff h is not in (i, j] cyclically
      const bool between = (i <= j) ? (h > i && h <= j) : (h > i || h <= j);
      if (!between) { keys_[i] = kj; vals_[i] = vals_[j]; i = j; }
    }
    keys_[i] = 0; --size_;
    return true;
  }
  uint32_t size() const noexcept { return size_; }
 private:
  uint32_t hash(uint64_t k) const noexcept {
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL; k ^= k >> 33;
    return uint32_t(k) & mask_;
  }
  uint32_t mask_, size_ = 0;
  std::vector<uint64_t> keys_;
  std::vector<uint32_t> vals_;
};

class Book {
 public:
  // max_orders: live-order capacity (pool). Prices must be < PriceBitmap::kBits.
  explicit Book(uint32_t max_orders = 1u << 20)
      : pool_(max_orders), ids_(next_pow2(max_orders * 2)) {
    for (uint32_t i = 0; i < max_orders; ++i) pool_[i].next = i + 1 < max_orders ? i + 1 : kNil;
    free_head_ = 0;
    levels_[0].resize(PriceBitmap::kBits);
    levels_[1].resize(PriceBitmap::kBits);
    fills.reserve(1024);
  }

  std::vector<Fill> fills;  // caller drains (fills.clear())

  // ---- commands -----------------------------------------------------------
  Status add_limit(OrderId id, Side side, Price price, Qty qty) noexcept {
    if (qty == 0 || price >= PriceBitmap::kBits || id == 0) return Status::Rejected;
    if (ids_.find(id) != kNil) return Status::Duplicate;
    qty = match(id, side, price, qty, /*limit=*/true);
    if (qty == 0) return Status::Ok;
    return rest(id, side, price, qty);
  }
  // Feed-driven add: rest without matching (the exchange already matched).
  Status insert(OrderId id, Side side, Price price, Qty qty) noexcept {
    if (qty == 0 || price >= PriceBitmap::kBits || id == 0) return Status::Rejected;
    if (ids_.find(id) != kNil) return Status::Duplicate;
    return rest(id, side, price, qty);
  }
  Status add_market(OrderId id, Side side, Qty qty) noexcept {
    if (qty == 0 || id == 0) return Status::Rejected;
    match(id, side, 0, qty, /*limit=*/false);  // unfilled remainder is cancelled
    return Status::Ok;
  }
  // Reduce by `qty` (ITCH 'X'); removes when it reaches zero. Idempotent after fill.
  Status cancel(OrderId id, Qty qty) noexcept {
    const uint32_t ix = ids_.find(id);
    if (ix == kNil) return Status::NotFound;
    Order& o = pool_[ix];
    if (qty >= o.qty) { unlink(ix); return Status::Ok; }
    o.qty -= qty;
    Level& L = levels_[uint8_t(o.side)][o.price];
    if (!(bug_ && qty == kBugQty)) L.qty -= qty;   // <- injectable bug (see set_bug_injection)
    return Status::Ok;
  }
  Status remove(OrderId id) noexcept {
    const uint32_t ix = ids_.find(id);
    if (ix == kNil) return Status::NotFound;
    unlink(ix);
    return Status::Ok;
  }
  // ITCH 'U' semantics: old order leaves, new order joins the back (may cross).
  Status replace(OrderId old_id, OrderId new_id, Price price, Qty qty) noexcept {
    const uint32_t ix = ids_.find(old_id);
    if (ix == kNil) return Status::NotFound;
    // Validate the new order first: a bad replace must leave the old one in place.
    if (qty == 0 || price >= PriceBitmap::kBits || new_id == 0) return Status::Rejected;
    if (new_id != old_id && ids_.find(new_id) != kNil) return Status::Duplicate;
    const Side side = pool_[ix].side;
    unlink(ix);
    return add_limit(new_id, side, price, qty);
  }
  // Feed-driven execution against a resting order (ITCH 'E'): no matching.
  Status execute(OrderId id, Qty qty, Price* price_out = nullptr) noexcept {
    const uint32_t ix = ids_.find(id);
    if (ix == kNil) return Status::NotFound;
    Order& o = pool_[ix];
    if (price_out) *price_out = o.price;
    if (qty >= o.qty) { unlink(ix); return Status::Ok; }
    o.qty -= qty; levels_[uint8_t(o.side)][o.price].qty -= qty;
    return Status::Ok;
  }

  // ---- queries --------------------------------------------------------------
  bool has_bid() const noexcept { return !bm_[0].empty(); }
  bool has_ask() const noexcept { return !bm_[1].empty(); }
  Price best_bid() const noexcept { return bm_[0].highest(); }
  Price best_ask() const noexcept { return bm_[1].lowest(); }
  const Level& level(Side s, Price p) const noexcept { return levels_[uint8_t(s)][p]; }
  const Order* find(OrderId id) const noexcept { uint32_t ix = ids_.find(id); return ix == kNil ? nullptr : &pool_[ix]; }
  uint32_t order_count() const noexcept { return ids_.size(); }
  const Order& at(uint32_t ix) const noexcept { return pool_[ix]; }

  // Deterministic digest of the whole book (used by replay).
  uint64_t digest() const noexcept {
    uint64_t h = 0xcbf29ce484222325ULL;
    auto mix = [&](uint64_t v) { h ^= v; h *= 0x100000001b3ULL; };
    for (int s = 0; s < 2; ++s) {
      if (bm_[s].empty()) { mix(0); continue; }
      // walk levels from best outward
      Price p = s == 0 ? bm_[s].highest() : bm_[s].lowest();
      for (;;) {
        const Level& L = levels_[s][p];
        mix(p); mix(L.qty); mix(L.count);
        for (uint32_t ix = L.head; ix != kNil; ix = pool_[ix].next) { mix(pool_[ix].id); mix(pool_[ix].qty); }
        // next non-empty level
        bool found = false;
        if (s == 0) { for (uint32_t q = p; q-- > 0;) if (levels_[s][q].count) { p = q; found = true; break; } }
        else { for (uint32_t q = p + 1; q < PriceBitmap::kBits; ++q) if (levels_[s][q].count) { p = q; found = true; break; } }
        if (!found) break;
      }
    }
    return h;
  }

  // Full invariant check (O(orders)); returns nullptr if all good else a message.
  const char* check_invariants() const noexcept {
    if (has_bid() && has_ask() && best_bid() >= best_ask()) return "crossed book: best_bid >= best_ask";
    uint64_t total_orders = 0;
    for (int s = 0; s < 2; ++s) {
      for (uint32_t p = 0; p < PriceBitmap::kBits; ++p) {
        const Level& L = levels_[s][p];
        if (L.count == 0) {
          if (L.qty != 0 || L.head != kNil || L.tail != kNil) return "empty level with residue";
          continue;
        }
        uint64_t q = 0; uint32_t n = 0, prev = kNil;
        for (uint32_t ix = L.head; ix != kNil; ix = pool_[ix].next) {
          const Order& o = pool_[ix];
          if (o.qty == 0) return "zero-qty resting order";
          if (o.price != p || uint8_t(o.side) != s) return "order on wrong level";
          if (o.prev != prev) return "broken prev link";
          if (ids_.find(o.id) != ix) return "id map disagrees with list";
          q += o.qty; ++n; prev = ix;
        }
        if (prev != L.tail) return "tail mismatch";
        if (q != L.qty) return "level qty != sum(order qty)";
        if (n != L.count) return "level count != list length";
        total_orders += n;
      }
    }
    if (total_orders != ids_.size()) return "id map size != resting orders";
    return nullptr;
  }

  // Bug-injection hook for the replay demo: when enabled, a partial cancel of
  // exactly kBugQty shares forgets to update the level aggregate.
  static constexpr Qty kBugQty = 42;
  void set_bug_injection(bool on) noexcept { bug_ = on; }

 private:
  static uint32_t next_pow2(uint32_t v) noexcept { uint32_t p = 1; while (p < v) p <<= 1; return p; }

  // Returns remaining qty after matching.
  Qty match(OrderId taker, Side side, Price limit, Qty qty, bool is_limit) noexcept {
    const int os = uint8_t(other(side));
    while (qty > 0 && !bm_[os].empty()) {
      const Price p = side == Side::Buy ? bm_[os].lowest() : bm_[os].highest();
      if (is_limit && (side == Side::Buy ? p > limit : p < limit)) break;
      Level& L = levels_[os][p];
      while (qty > 0 && L.head != kNil) {
        const uint32_t ix = L.head;
        Order& m = pool_[ix];
        const Qty traded = m.qty < qty ? m.qty : qty;
        fills.push_back(Fill{taker, m.id, p, traded, side});
        qty -= traded;
        if (traded == m.qty) { unlink(ix); }
        else { m.qty -= traded; L.qty -= traded; }
      }
    }
    return qty;
  }
  Status rest(OrderId id, Side side, Price price, Qty qty) noexcept {
    if (free_head_ == kNil) return Status::PoolFull;
    const uint32_t ix = free_head_;
    free_head_ = pool_[ix].next;
    Order& o = pool_[ix];
    o.id = id; o.qty = qty; o.price = price; o.side = side; o.next = kNil;
    Level& L = levels_[uint8_t(side)][price];
    o.prev = L.tail;
    if (L.tail != kNil) pool_[L.tail].next = ix; else { L.head = ix; bm_[uint8_t(side)].set(price); }
    L.tail = ix; L.qty += qty; ++L.count;
    ids_.insert(id, ix);
    return Status::Ok;
  }
  void unlink(uint32_t ix) noexcept {
    Order& o = pool_[ix];
    Level& L = levels_[uint8_t(o.side)][o.price];
    if (o.prev != kNil) pool_[o.prev].next = o.next; else L.head = o.next;
    if (o.next != kNil) pool_[o.next].prev = o.prev; else L.tail = o.prev;
    L.qty -= o.qty; --L.count;
    if (L.count == 0) bm_[uint8_t(o.side)].clear(o.price);
    ids_.erase(o.id);
    o.next = free_head_; free_head_ = ix;
  }

  std::vector<Order> pool_;
  uint32_t free_head_ = kNil;
  IdMap ids_;
  std::vector<Level> levels_[2];
  PriceBitmap bm_[2];
  bool bug_ = false;
};

}  // namespace tc
