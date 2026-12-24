#include <gtest/gtest.h>

#include "tc/book.hpp"

using namespace tc;

TEST(IdMap, InsertFindEraseBackwardShift) {
  IdMap m(16);
  for (uint64_t k = 1; k <= 10; ++k) EXPECT_TRUE(m.insert(k * 7919, uint32_t(k)));
  for (uint64_t k = 1; k <= 10; ++k) EXPECT_EQ(m.find(k * 7919), uint32_t(k));
  EXPECT_FALSE(m.insert(7919, 99));
  for (uint64_t k = 1; k <= 10; k += 2) EXPECT_TRUE(m.erase(k * 7919));
  for (uint64_t k = 1; k <= 10; ++k) EXPECT_EQ(m.find(k * 7919), (k % 2) ? kNil : uint32_t(k));
  EXPECT_FALSE(m.erase(7919));
  EXPECT_EQ(m.size(), 5u);
}

TEST(PriceBitmap, HighestLowest) {
  PriceBitmap b; EXPECT_TRUE(b.empty());
  b.set(100); b.set(5); b.set(200000);
  EXPECT_EQ(b.lowest(), 5u); EXPECT_EQ(b.highest(), 200000u);
  b.clear(200000); EXPECT_EQ(b.highest(), 100u);
  b.clear(5); b.clear(100); EXPECT_TRUE(b.empty());
}

TEST(Book, PriceTimePriority) {
  Book b(1024);
  EXPECT_EQ(b.add_limit(1, Side::Sell, 101, 100), Status::Ok);
  EXPECT_EQ(b.add_limit(2, Side::Sell, 101, 50), Status::Ok);
  EXPECT_EQ(b.add_limit(3, Side::Sell, 100, 30), Status::Ok);
  EXPECT_EQ(b.best_ask(), 100u);
  EXPECT_EQ(b.add_limit(10, Side::Buy, 101, 120), Status::Ok);   // crosses: 30@100 (id3), 90@101 (id1 first)
  ASSERT_EQ(b.fills.size(), 2u);
  EXPECT_EQ(b.fills[0].maker, 3u); EXPECT_EQ(b.fills[0].price, 100u); EXPECT_EQ(b.fills[0].qty, 30u);
  EXPECT_EQ(b.fills[1].maker, 1u); EXPECT_EQ(b.fills[1].price, 101u); EXPECT_EQ(b.fills[1].qty, 90u);
  EXPECT_EQ(b.find(1)->qty, 10u); EXPECT_EQ(b.find(10), nullptr);
  EXPECT_EQ(b.level(Side::Sell, 101).qty, 60u); EXPECT_EQ(b.level(Side::Sell, 101).count, 2u);
  EXPECT_EQ(b.check_invariants(), nullptr);
}

TEST(Book, RestingAndMarket) {
  Book b(1024);
  b.add_limit(1, Side::Buy, 99, 100);
  EXPECT_EQ(b.add_limit(2, Side::Sell, 100, 100), Status::Ok);   // no cross
  EXPECT_TRUE(b.fills.empty()); EXPECT_EQ(b.best_bid(), 99u); EXPECT_EQ(b.best_ask(), 100u);
  EXPECT_EQ(b.add_market(3, Side::Buy, 150), Status::Ok);        // fills 100 @100, 50 cancelled
  ASSERT_EQ(b.fills.size(), 1u); EXPECT_EQ(b.fills[0].qty, 100u); EXPECT_FALSE(b.has_ask());
  EXPECT_EQ(b.add_market(4, Side::Sell, 10), Status::Ok); EXPECT_EQ(b.fills.size(), 2u); EXPECT_EQ(b.find(1)->qty, 90u);
  EXPECT_EQ(b.check_invariants(), nullptr);
}

TEST(Book, CancelDeleteReplace) {
  Book b(1024);
  b.add_limit(1, Side::Buy, 99, 100); b.add_limit(2, Side::Buy, 99, 100);
  EXPECT_EQ(b.cancel(1, 40), Status::Ok); EXPECT_EQ(b.find(1)->qty, 60u); EXPECT_EQ(b.level(Side::Buy, 99).qty, 160u);
  EXPECT_EQ(b.cancel(1, 1000), Status::Ok); EXPECT_EQ(b.find(1), nullptr);        // cancel more than remaining = delete
  EXPECT_EQ(b.cancel(1, 1), Status::NotFound);                                      // idempotent after removal
  EXPECT_EQ(b.replace(2, 3, 98, 50), Status::Ok); EXPECT_EQ(b.find(2), nullptr); EXPECT_EQ(b.find(3)->price, 98u);
  EXPECT_EQ(b.remove(3), Status::Ok); EXPECT_FALSE(b.has_bid());
  EXPECT_EQ(b.remove(3), Status::NotFound);
  EXPECT_EQ(b.add_limit(0, Side::Buy, 1, 1), Status::Rejected);
  EXPECT_EQ(b.add_limit(5, Side::Buy, 1, 1), Status::Ok); EXPECT_EQ(b.add_limit(5, Side::Buy, 1, 1), Status::Duplicate);
  EXPECT_EQ(b.check_invariants(), nullptr);
}

TEST(Book, RejectedReplaceKeepsOldOrder) {
  Book b(16);
  b.add_limit(1, Side::Buy, 100, 10);
  b.add_limit(2, Side::Buy, 99, 10);
  EXPECT_EQ(b.replace(1, 2, 101, 10), Status::Duplicate);
  EXPECT_EQ(b.replace(1, 3, PriceBitmap::kBits, 10), Status::Rejected);
  EXPECT_EQ(b.replace(1, 3, 101, 0), Status::Rejected);
  ASSERT_NE(b.find(1), nullptr);
  EXPECT_EQ(b.find(1)->price, 100u);
}

TEST(Book, CancelAfterFillIsIdempotent) {
  Book b(1024);
  b.add_limit(1, Side::Sell, 100, 100);
  b.add_limit(2, Side::Buy, 100, 100);  // full fill of 1
  EXPECT_EQ(b.cancel(1, 100), Status::NotFound);
  EXPECT_EQ(b.remove(1), Status::NotFound);
  EXPECT_EQ(b.order_count(), 0u);
}

TEST(Book, PoolFullAndRecycle) {
  Book b(4);
  for (uint64_t i = 1; i <= 4; ++i) EXPECT_EQ(b.add_limit(i, Side::Buy, 10, 1), Status::Ok);
  EXPECT_EQ(b.add_limit(5, Side::Buy, 10, 1), Status::PoolFull);
  b.remove(2);
  EXPECT_EQ(b.add_limit(5, Side::Buy, 10, 1), Status::Ok);
  EXPECT_EQ(b.check_invariants(), nullptr);
}

TEST(Book, InjectedBugBreaksInvariant) {
  Book b(64); b.set_bug_injection(true);
  b.add_limit(1, Side::Buy, 10, 100);
  b.cancel(1, Book::kBugQty);
  EXPECT_STREQ(b.check_invariants(), "level qty != sum(order qty)");
}

TEST(Book, DigestIsStateOnly) {
  Book a(64), b(64);
  a.add_limit(1, Side::Buy, 10, 100); a.add_limit(2, Side::Sell, 12, 100);
  b.add_limit(2, Side::Sell, 12, 100); b.add_limit(1, Side::Buy, 10, 100);
  EXPECT_EQ(a.digest(), b.digest());
  b.cancel(1, 1); EXPECT_NE(a.digest(), b.digest());
}
