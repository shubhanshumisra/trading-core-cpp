#pragma once
// The deterministic core: one matching book (gateway orders), one feed book
// (ITCH-driven), a logical clock fed only by Tick records, and a running
// digest of every output (fills, statuses, top-of-book at ticks). Apply the
// same records in the same order and the digest is identical, every time.
#include <cstdint>

#include "tc/book.hpp"
#include "tc/eventlog.hpp"
#include "tc/feedbook.hpp"

namespace tc {

class Engine {
 public:
  explicit Engine(uint32_t max_orders = 1u << 20) : book_(max_orders), feed_(max_orders) {}

  void set_bug_injection(bool on) noexcept { book_.set_bug_injection(on); feed_.book.set_bug_injection(on); }

  void apply(const Record& r) noexcept {
    ++events_;
    switch (r.type) {
      case EventType::Order: { OrderCmd c; std::memcpy(&c, r.payload, sizeof c); on_order(c); break; }
      case EventType::Feed: on_feed(r.payload, r.len); break;
      case EventType::Tick: on_tick(r.ts); break;
    }
  }
  void on_order(const OrderCmd& c) noexcept {
    Status st = Status::Rejected;
    switch (c.kind) {
      case OrderKind::Limit:   st = book_.add_limit(c.id, Side(c.side), c.price, c.qty); break;
      case OrderKind::Market:  st = book_.add_market(c.id, Side(c.side), c.qty); break;
      case OrderKind::Cancel:  st = book_.cancel(c.id, c.qty); break;
      case OrderKind::Delete:  st = book_.remove(c.id); break;
      case OrderKind::Replace: st = book_.replace(c.id, c.id2, c.price, c.qty); break;
    }
    mix(uint64_t(st));
    for (const Fill& f : book_.fills) { mix(f.taker); mix(f.maker); mix(f.price); mix(f.qty); mix(uint8_t(f.taker_side)); ++fills_; }
    book_.fills.clear();
  }
  void on_feed(const uint8_t* msg, size_t len) noexcept {
    if (feed_.apply(msg, len)) mix(uint64_t(feed_.status));
  }
  void on_tick(uint64_t ts) noexcept {
    now_ = ts; ++ticks_;
    mix(ts);
    mix(book_.has_bid() ? book_.best_bid() : 0); mix(book_.has_ask() ? book_.best_ask() : 0);
    mix(feed_.book.has_bid() ? feed_.book.best_bid() : 0); mix(feed_.book.has_ask() ? feed_.book.best_ask() : 0);
  }

  uint64_t digest() const noexcept { return h_ ^ book_.digest() ^ (feed_.book.digest() * 0x9E3779B97F4A7C15ULL); }
  uint64_t output_digest() const noexcept { return h_; }
  uint64_t events() const noexcept { return events_; }
  uint64_t fills() const noexcept { return fills_; }
  uint64_t now() const noexcept { return now_; }
  const char* check_invariants() const noexcept { const char* m = book_.check_invariants(); return m ? m : feed_.book.check_invariants(); }
  Book& book() noexcept { return book_; }
  Book& feed_book() noexcept { return feed_.book; }
  const FeedBook& feed() const noexcept { return feed_; }

 private:
  void mix(uint64_t v) noexcept { h_ ^= v; h_ *= 0x100000001b3ULL; h_ ^= h_ >> 29; }
  Book book_;
  FeedBook feed_;
  uint64_t h_ = 0xcbf29ce484222325ULL;
  uint64_t events_ = 0, fills_ = 0, ticks_ = 0, now_ = 0;
};

}  // namespace tc
