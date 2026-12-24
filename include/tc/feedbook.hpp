#pragma once
// Builds the order book for ONE symbol from ITCH messages.
//
//  * ITCH prices have 4 implied decimals; Book indexes levels by tick. Here one
//    tick is one cent, so the book covers prices up to $2,621.43.
//  * Messages for other symbols (stock locate) are ignored.
//  * Prices that are not a whole cent, or out of range, are rejected and
//    counted, so a caller can tell an empty book from a healthy one.
#include <cstddef>
#include <cstdint>

#include "tc/book.hpp"
#include "tc/itch.hpp"

namespace tc {

constexpr uint32_t kItchUnitsPerTick = 100;

struct FeedBook : itch::NullVisitor {
  explicit FeedBook(uint32_t max_orders = 1u << 16, uint16_t stock_locate = 1)
      : book(max_orders), locate(stock_locate) {}

  Book book;
  uint16_t locate;
  uint64_t accepted = 0;  // adds and replaces that rested
  uint64_t rejected = 0;  // adds and replaces the book refused
  Status status = Status::Ok;
  bool handled = false;

  // Returns true if the message changed, or tried to change, this book.
  bool apply(const uint8_t* msg, size_t len) noexcept {
    handled = false;
    itch::decode_one(msg, len, *this);
    return handled;
  }

  void on_add(itch::AddView m) noexcept {
    if (!mine(m)) return;
    rest(m.order_ref(), m.side() == 'B' ? Side::Buy : Side::Sell, m.price(), m.shares());
  }
  void on_delete(itch::DeleteView m) noexcept { if (mine(m)) status = book.remove(m.order_ref()); }
  void on_cancel(itch::CancelView m) noexcept { if (mine(m)) status = book.cancel(m.order_ref(), m.shares()); }
  void on_execute(itch::ExecuteView m) noexcept { if (mine(m)) status = book.execute(m.order_ref(), m.shares()); }
  void on_execute_price(itch::ExecutePriceView m) noexcept { if (mine(m)) status = book.execute(m.order_ref(), m.shares()); }
  void on_replace(itch::ReplaceView m) noexcept {
    if (!mine(m)) return;
    const Order* o = book.find(m.old_order_ref());
    if (!o) { status = Status::NotFound; return; }
    const Side side = o->side;
    book.remove(m.old_order_ref());  // the exchange has removed it, whatever happens next
    rest(m.new_order_ref(), side, m.price(), m.shares());
  }

 private:
  bool mine(itch::Header m) noexcept {
    if (m.stock_locate() != locate) return false;
    handled = true;
    return true;
  }
  void rest(OrderId id, Side side, uint32_t itch_price, Qty qty) noexcept {
    status = itch_price % kItchUnitsPerTick == 0 ? book.insert(id, side, itch_price / kItchUnitsPerTick, qty)
                                                 : Status::Rejected;
    if (status == Status::Ok) ++accepted; else ++rejected;
  }
};

}  // namespace tc
