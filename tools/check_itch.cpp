// Builds one book per requested symbol from a real ITCH 5.0 file and checks them.
//   check_itch <file> [--symbols AAPL,MSFT,...]
// The file must start at the beginning of a trading day, so that every delete,
// cancel, execute and replace refers to an order seen earlier.
// Exits non-zero if a book is empty, inconsistent, or misses an order.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "tc/feedbook.hpp"

namespace {

struct Symbol {
  std::string name;
  std::unique_ptr<tc::FeedBook> feed;  // created when the stock directory names it
  uint64_t unknown_order = 0;          // messages referring to an order we do not hold
  uint64_t invariant_failures = 0;
  const char* why = "";
};

void check(Symbol& s) {
  if (const char* m = s.feed->book.check_invariants()) { ++s.invariant_failures; s.why = m; }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: check_itch <file> [--symbols A,B,C]\n"); return 2; }
  std::string list = "AAPL,MSFT,AMZN,FB,INTC,CSCO,AMD,NVDA,QQQ,SPY";
  if (argc == 4 && std::string(argv[2]) == "--symbols") list = argv[3];

  std::vector<Symbol> symbols;
  for (size_t a = 0; a <= list.size();) {
    size_t b = list.find(',', a);
    if (b == std::string::npos) b = list.size();
    if (b > a) { symbols.emplace_back(); symbols.back().name = list.substr(a, b - a); }
    a = b + 1;
  }

  std::ifstream in(argv[1], std::ios::binary);
  if (!in) { std::fprintf(stderr, "cannot open %s\n", argv[1]); return 2; }

  std::vector<Symbol*> by_locate(1u << 16, nullptr);
  uint64_t messages = 0;
  uint8_t len_bytes[2], msg[64];
  while (in.read(reinterpret_cast<char*>(len_bytes), 2)) {
    const size_t len = tc::itch::be16(len_bytes);
    if (len == 0 || len > sizeof msg) { std::fprintf(stderr, "bad length %zu at message %llu\n", len, (unsigned long long)messages); return 2; }
    if (!in.read(reinterpret_cast<char*>(msg), std::streamsize(len))) break;  // cut-off tail
    ++messages;
    if (len < tc::itch::length_of(msg[0]) || len < 11) continue;
    const uint16_t locate = tc::itch::be16(msg + 1);
    if (msg[0] == 'R') {
      std::string name(reinterpret_cast<const char*>(msg + 11), 8);
      name.erase(name.find_last_not_of(' ') + 1);
      for (Symbol& s : symbols)
        if (s.name == name && !s.feed) { s.feed = std::make_unique<tc::FeedBook>(1u << 17, locate); by_locate[locate] = &s; }
      continue;
    }
    Symbol* s = by_locate[locate];
    if (!s || !s->feed->apply(msg, len)) continue;
    if (s->feed->status == tc::Status::NotFound) ++s->unknown_order;
    if (messages % 500'000 == 0) check(*s);
  }

  bool ok = messages > 0;
  std::printf("messages=%llu\n", (unsigned long long)messages);
  std::printf("%-8s %10s %9s %9s %8s %8s %10s %10s %s\n", "symbol", "accepted", "rejected", "resting", "unknown", "invalid", "best_bid", "best_ask", "");
  for (Symbol& s : symbols) {
    if (!s.feed) { std::printf("%-8s not in the stock directory\n", s.name.c_str()); ok = false; continue; }
    check(s);
    const tc::Book& b = s.feed->book;
    const double bid = b.has_bid() ? b.best_bid() / 100.0 : 0.0, ask = b.has_ask() ? b.best_ask() / 100.0 : 0.0;
    std::printf("%-8s %10llu %9llu %9u %8llu %8llu %10.2f %10.2f %s\n", s.name.c_str(), (unsigned long long)s.feed->accepted,
                (unsigned long long)s.feed->rejected, b.order_count(), (unsigned long long)s.unknown_order,
                (unsigned long long)s.invariant_failures, bid, ask, s.why);
    ok = ok && s.feed->accepted > 0 && s.unknown_order == 0 && s.invariant_failures == 0;
  }
  std::printf("%s\n", ok ? "OK" : "FAILED");
  return ok ? 0 : 1;
}
