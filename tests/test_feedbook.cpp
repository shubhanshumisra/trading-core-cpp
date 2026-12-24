#include <gtest/gtest.h>

#include <utility>
#include <vector>

#include "tc/feedbook.hpp"
#include "tc/gapfill.hpp"
#include "tc/gen.hpp"

using namespace tc;

namespace {
// Encodes one message with `fn` and applies it to the book.
template <class Fn>
bool feed(FeedBook& fb, Fn&& fn) {
  std::vector<uint8_t> buf(128);
  itch::Encoder e{buf.data(), buf.size()};
  fn(e);
  return fb.apply(buf.data() + 2, e.len - 2);
}
}  // namespace

TEST(FeedBook, AcceptsOrdinaryStockPrices) {
  FeedBook fb;
  feed(fb, [](itch::Encoder& e) { e.add(1, 1, 1, 'B', 100, "AAPL", 1'931'400); });  // $193.14
  ASSERT_TRUE(fb.book.has_bid());
  EXPECT_EQ(fb.book.best_bid(), 19'314u);
  EXPECT_EQ(fb.rejected, 0u);
}

TEST(FeedBook, IgnoresOtherSymbols) {
  FeedBook fb;
  EXPECT_FALSE(feed(fb, [](itch::Encoder& e) { e.add(2, 1, 1, 'B', 100, "MSFT", 500'000); }));
  EXPECT_EQ(fb.book.order_count(), 0u);
}

TEST(FeedBook, CountsPricesItCannotHold) {
  FeedBook fb;
  feed(fb, [](itch::Encoder& e) { e.add(1, 1, 1, 'B', 100, "SUB", 12'345); });          // not a whole cent
  feed(fb, [](itch::Encoder& e) { e.add(1, 2, 2, 'B', 100, "BIG", 30'000'000); });      // $3,000
  EXPECT_EQ(fb.rejected, 2u);
  EXPECT_EQ(fb.book.order_count(), 0u);
}

TEST(FeedBook, GeneratedStreamFillsAnUncrossedBook) {
  FeedBook fb;
  ItchGenerator::Config c; c.seed = 3; c.symbols = 1; c.max_live_orders = 1 << 13;
  ItchGenerator g(c);
  std::vector<uint8_t> buf(128);
  for (int i = 0; i < 100'000; ++i) {
    itch::Encoder e{buf.data(), buf.size()};
    g.next(e);
    fb.apply(buf.data() + 2, e.len - 2);
  }
  EXPECT_GT(fb.book.order_count(), 0u);
  EXPECT_EQ(fb.rejected, 0u);
  EXPECT_EQ(fb.book.check_invariants(), nullptr);
}

namespace {
// In-memory stand-in for the network side of feed_demo.
struct RecoverySink {
  FeedBook book;
  const FeedBook* source = nullptr;  // state the snapshot is copied from
  std::vector<std::pair<uint64_t, uint64_t>> retransmits;
  bool want_snapshot = false;

  void apply(uint64_t, const uint8_t* m, size_t len) { book.apply(m, len); }
  void request_retransmit(uint64_t from, uint64_t count) { retransmits.emplace_back(from, count); }
  void request_snapshot() { want_snapshot = true; }
  void apply_snapshot(uint64_t, const uint8_t*, size_t) { book.book = source->book; }
};
}  // namespace

TEST(FeedBook, RecoversAPopulatedBookAfterLoss) {
  ItchGenerator::Config c; c.seed = 3; c.symbols = 1; c.max_live_orders = 1 << 13;
  ItchGenerator g(c);
  std::vector<std::vector<uint8_t>> msgs;
  std::vector<uint8_t> buf(128);
  for (int i = 0; i < 20'000; ++i) {
    itch::Encoder e{buf.data(), buf.size()};
    g.next(e);
    msgs.emplace_back(buf.begin() + 2, buf.begin() + e.len);
  }

  FeedBook reference;
  RecoverySink sink;
  sink.source = &reference;
  SequenceTracker<RecoverySink> tracker(sink, /*max_gapfill=*/64);
  for (uint64_t seq = 1; seq <= msgs.size(); ++seq) {
    const auto& m = msgs[seq - 1];
    reference.apply(m.data(), m.size());
    const bool small_hole = seq % 500 < 5;                        // repaired by retransmit
    const bool big_hole = seq % 7000 >= 100 && seq % 7000 < 300;  // needs a snapshot
    const bool last = seq == msgs.size();  // a lost final message cannot be detected
    if (last || (!small_hole && !big_hole)) tracker.on_message(seq, m.data(), m.size());
    std::vector<std::pair<uint64_t, uint64_t>> pending;
    pending.swap(sink.retransmits);
    for (auto [from, count] : pending)
      for (uint64_t s = from; s < from + count; ++s) tracker.on_message(s, msgs[s - 1].data(), msgs[s - 1].size());
    if (sink.want_snapshot) {
      sink.want_snapshot = false;
      tracker.on_snapshot(seq, nullptr, 0);
    }
  }

  EXPECT_GT(tracker.stats().retransmit_requests, 0u);
  EXPECT_GT(tracker.stats().snapshots_applied, 0u);
  EXPECT_EQ(tracker.next_seq(), msgs.size() + 1);
  EXPECT_GT(reference.book.order_count(), 0u);
  EXPECT_EQ(sink.book.book.digest(), reference.book.digest());
}

TEST(FeedBook, LongGeneratedStreamStaysWithinTheLiveOrderCap) {
  FeedBook fb;
  ItchGenerator::Config c; c.seed = 3; c.symbols = 1; c.max_live_orders = 1 << 13;
  ItchGenerator g(c);
  std::vector<uint8_t> buf(128);
  for (int i = 0; i < 2'000'000; ++i) {
    itch::Encoder e{buf.data(), buf.size()};
    g.next(e);
    fb.apply(buf.data() + 2, e.len - 2);
  }
  EXPECT_EQ(fb.rejected, 0u);
  EXPECT_LE(fb.book.order_count(), c.max_live_orders);
}
