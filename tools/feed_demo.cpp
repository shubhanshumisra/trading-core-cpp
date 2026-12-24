// End-to-end feed path on loopback UDP, three threads:
//   sender  : MoldUDP64 packets of a seeded ITCH stream, drops a seeded subset
//             of packets (some as bursts), answers retransmit requests over UDP
//             and snapshot requests over an out-of-band channel (in-process
//             here; TCP in production), tracking a live book to snapshot from
//   receiver: UdpReceiver backend -> MoldUDP64 framing -> SequenceTracker
//             (gap-fill / snapshot recovery) -> SPSC ring (one 64 B slot per msg)
//   book    : pops from the ring, builds the order book
// At the end the receiver-side book digest must equal the sender's reference
// book digest even though packets were lost.
//   feed_demo [--msgs 2000000] [--rate 1000000] [--drop-permille 5] [--seed 3] [--big-gap-every 50]
// --rate paces the sender (msgs/s) the way a real market does; unpaced, the
// sender overruns the loopback socket buffer and everything degenerates into
// snapshot recovery (still correct, but not the path we want to show).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "tc/affinity.hpp"
#include "tc/book.hpp"
#include "tc/clock.hpp"
#include "tc/feedbook.hpp"
#include "tc/gapfill.hpp"
#include "tc/gen.hpp"
#include "tc/itch.hpp"
#include "tc/receiver.hpp"
#include "tc/ring.hpp"

namespace {

struct Slot { uint64_t seq; uint16_t len; uint8_t msg[54]; };   // 64 B: two per Apple cache line
static_assert(sizeof(Slot) == 64);
constexpr size_t kChunk = sizeof(Slot::msg);

using tc::FeedBook;

// Snapshot = flat list of resting orders.
std::vector<uint8_t> serialize(const tc::Book& b) {
  std::vector<uint8_t> out; out.reserve(b.order_count() * 17 + 4);
  auto put = [&](const void* p, size_t n) { const auto* c = static_cast<const uint8_t*>(p); out.insert(out.end(), c, c + n); };
  const uint32_t n = b.order_count(); put(&n, 4);
  for (int s = 0; s < 2; ++s)
    for (uint32_t p = 0; p < tc::PriceBitmap::kBits; ++p) {
      const tc::Level& L = b.level(tc::Side(s), p);
      for (uint32_t ix = L.head; ix != tc::kNil; ix = b.at(ix).next) { const tc::Order& o = b.at(ix); put(&o.id, 8); put(&o.price, 4); put(&o.qty, 4); put(&o.side, 1); }
    }
  return out;
}
void deserialize(tc::Book& b, const uint8_t* d, size_t len) {
  b = tc::Book(1u << 16);
  if (len < 4) return;
  uint32_t n; std::memcpy(&n, d, 4); size_t off = 4;
  for (uint32_t i = 0; i < n && off + 17 <= len; ++i) {
    uint64_t id; uint32_t p, q; std::memcpy(&id, d + off, 8); std::memcpy(&p, d + off + 8, 4); std::memcpy(&q, d + off + 12, 4);
    b.insert(id, tc::Side(d[off + 16]), p, q); off += 17;
  }
}

struct Msg { std::vector<uint8_t> bytes; };

// Sender-side recovery services (what a retransmit server + snapshot server do).
struct Services {
  std::vector<Msg> all;                                   // by seq-1
  std::mutex mu;
  std::vector<std::pair<uint64_t, uint64_t>> retransmit_q;  // (from, count)
  int snapshot_requests = 0;
  std::vector<std::pair<uint64_t, std::vector<uint8_t>>> snapshot_replies;  // (last_seq, payload)
};

}  // namespace

int main(int argc, char** argv) {
  uint64_t msgs = 2'000'000, seed = 3, rate = 1'000'000; uint32_t drop_permille = 5, big_gap_every = 50;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--msgs") && i + 1 < argc) msgs = std::strtoull(argv[++i], nullptr, 10);
    else if (!std::strcmp(argv[i], "--seed") && i + 1 < argc) seed = std::strtoull(argv[++i], nullptr, 10);
    else if (!std::strcmp(argv[i], "--rate") && i + 1 < argc) rate = std::strtoull(argv[++i], nullptr, 10);
    else if (!std::strcmp(argv[i], "--drop-permille") && i + 1 < argc) drop_permille = uint32_t(std::atoi(argv[++i]));
    else if (!std::strcmp(argv[i], "--big-gap-every") && i + 1 < argc) big_gap_every = uint32_t(std::atoi(argv[++i]));
  }
  // ---- generate the stream ----------------------------------------------------
  Services S; S.all.reserve(msgs);
  {
    tc::ItchGenerator::Config gc; gc.seed = seed; gc.symbols = 1; gc.max_live_orders = 1 << 13; tc::ItchGenerator gen(gc);
    std::vector<uint8_t> buf(256);
    for (uint64_t i = 0; i < msgs; ++i) {
      tc::itch::Encoder enc{buf.data(), buf.size()}; gen.next(enc);
      const uint16_t len = tc::itch::be16(buf.data());
      S.all.push_back(Msg{std::vector<uint8_t>(buf.data() + 2, buf.data() + 2 + len)});
    }
  }

  // ---- receiver + book threads ------------------------------------------------
  tc::ReceiverConfig rc; auto rx = tc::UdpReceiver::create(rc);
  const uint16_t port = rx->bound_port();
  using Ring = tc::SpscRing<Slot, 4096, true>;
  auto ring = std::make_unique<Ring>();
  std::atomic<bool> done{false}; std::atomic<uint64_t> rx_next{1};
  uint64_t rx_digest = 0, book_applied = 0; tc::GapStats stats; std::string backend;

  struct Sink {
    Ring* ring; Services* S; bool want_snapshot = false;
    void apply(uint64_t seq, const uint8_t* m, size_t len) { Slot s{}; s.seq = seq; s.len = uint16_t(len); std::memcpy(s.msg, m, len); while (!ring->try_push(s)) {} }
    void request_retransmit(uint64_t from, uint64_t count) { std::lock_guard<std::mutex> g(S->mu); S->retransmit_q.emplace_back(from, count); }
    void request_snapshot() { std::lock_guard<std::mutex> g(S->mu); ++S->snapshot_requests; want_snapshot = true; }
    void apply_snapshot(uint64_t, const uint8_t* d, size_t len) {   // forward to the book thread: marker slot + chunks
      Slot s{}; s.seq = 0; s.len = 0; std::memcpy(s.msg, &len, 8); while (!ring->try_push(s)) {}
      for (size_t off = 0; off < len; off += kChunk) { Slot c{}; c.seq = 0; c.len = uint16_t(std::min(kChunk, len - off)); std::memcpy(c.msg, d + off, c.len); while (!ring->try_push(c)) {} }
    }
  } sink{ring.get(), &S};
  tc::SequenceTracker<Sink> tracker(sink, /*max_gapfill=*/64);

  std::thread book_thread([&] {
    tc::pin_this_thread(2);
    FeedBook fb; Slot s; std::vector<uint8_t> snap; size_t snap_need = 0;
    for (;;) {
      if (!ring->try_pop(s)) { if (done.load(std::memory_order_acquire) && !ring->try_pop(s)) break; else continue; }
      if (s.seq == 0 && s.len == 0) { std::memcpy(&snap_need, s.msg, 8); snap.clear(); if (snap_need == 0) deserialize(fb.book, nullptr, 0); continue; }
      if (s.seq == 0) { snap.insert(snap.end(), s.msg, s.msg + s.len); if (snap.size() >= snap_need) deserialize(fb.book, snap.data(), snap.size()); continue; }
      fb.apply(s.msg, s.len); ++book_applied;
    }
    rx_digest = fb.book.digest();
  });

  std::thread rx_thread([&] {
    tc::pin_this_thread(1);
    backend = rx->backend_name();
    auto handler = [&](tc::PacketView p) {
      tc::itch::for_each_mold_message(p.data, p.len, [&](uint64_t seq, const uint8_t* m, size_t len) { tracker.on_message(seq, m, len); });
    };
    auto pump_snapshots = [&] {
      if (!sink.want_snapshot) return;
      std::pair<uint64_t, std::vector<uint8_t>> reply; bool have = false;
      { std::lock_guard<std::mutex> g(S.mu); if (!S.snapshot_replies.empty()) { reply = std::move(S.snapshot_replies.back()); S.snapshot_replies.clear(); have = true; } }
      if (!have) return;
      sink.want_snapshot = false;
      tracker.on_snapshot(reply.first, reply.second.data(), reply.second.size());
    };
    while (!done.load(std::memory_order_acquire)) { rx->poll(handler, 5); pump_snapshots(); rx_next.store(tracker.next_seq(), std::memory_order_release); }
    for (int i = 0; i < 10; ++i) { rx->poll(handler, 5); pump_snapshots(); }
    rx_next.store(tracker.next_seq(), std::memory_order_release);
    stats = tracker.stats();
  });

  // ---- sender (this thread) ---------------------------------------------------
  tc::pin_this_thread(0);
  tc::UdpSender tx("127.0.0.1", port);
  std::mt19937_64 drop_rng(seed ^ 0xd20b);
  std::vector<uint8_t> pkt(1400);
  FeedBook live;   // the snapshot server's view: every message produced so far (sent or dropped)
  uint64_t seq = 1, packets = 0, dropped = 0, bursts = 0, retransmitted = 0, snapshots_served = 0;
  auto frame = [&](uint64_t first, size_t* out_len) -> uint16_t {   // packs messages from `seq` into pkt; advances seq and the live book
    size_t off = 20; uint16_t cnt = 0;
    while (seq <= msgs && cnt < 200) {
      const Msg& m = S.all[seq - 1];
      if (off + 2 + m.bytes.size() > pkt.size()) break;
      tc::itch::put16(pkt.data() + off, uint16_t(m.bytes.size())); std::memcpy(pkt.data() + off + 2, m.bytes.data(), m.bytes.size());
      live.apply(m.bytes.data(), m.bytes.size());
      off += 2 + m.bytes.size(); ++cnt; ++seq;
    }
    tc::itch::write_mold_header(pkt.data(), "DEMO", first, cnt);
    *out_len = off; return cnt;
  };
  auto serve_recovery = [&]() {
    std::vector<std::pair<uint64_t, uint64_t>> q; int snaps = 0;
    { std::lock_guard<std::mutex> g(S.mu); q.swap(S.retransmit_q); snaps = S.snapshot_requests; S.snapshot_requests = 0; }
    std::vector<uint8_t> rp(1400);
    for (auto [from, count] : q)
      for (uint64_t s = from; s < from + count && s <= msgs; ++s) {
        const Msg& m = S.all[s - 1];
        tc::itch::write_mold_header(rp.data(), "DEMO", s, 1);
        tc::itch::put16(rp.data() + 20, uint16_t(m.bytes.size())); std::memcpy(rp.data() + 22, m.bytes.data(), m.bytes.size());
        tx.send(rp.data(), 22 + m.bytes.size()); ++retransmitted;
      }
    if (snaps > 0) {   // one snapshot answers all pending requests: state as of the last message produced (seq-1)
      auto payload = serialize(live.book);
      std::lock_guard<std::mutex> g(S.mu); S.snapshot_replies.emplace_back(seq - 1, std::move(payload)); ++snapshots_served;
    }
  };
  const uint64_t t0 = tc::wall_ns();
  while (seq <= msgs) {
    if (rate) { const uint64_t due = t0 + seq * 1'000'000'000ULL / rate; while (tc::wall_ns() < due) {} }   // pace like a real feed
    size_t len; const uint64_t first = seq; frame(first, &len); ++packets;
    const bool drop = (drop_rng() % 1000) < drop_permille;
    if (drop) {
      ++dropped;
      if (big_gap_every && (++bursts % big_gap_every) == 0)          // burst: lose 3 more packets -> hole > max_gapfill -> snapshot path
        for (int k = 0; k < 3 && seq <= msgs; ++k) { size_t l2; frame(seq, &l2); ++packets; ++dropped; }
    } else {
      tx.send(pkt.data(), len);
    }
    if ((packets & 31) == 0) serve_recovery();
  }
  for (int i = 0; i < 2000 && rx_next.load(std::memory_order_acquire) <= msgs; ++i) { serve_recovery(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  done.store(true, std::memory_order_release); rx_thread.join(); book_thread.join();
  const double secs = double(tc::wall_ns() - t0) / 1e9;

  const uint64_t ref_digest = live.book.digest();
  // Two empty books also have equal digests, so require a populated, clean one.
  const bool populated = live.book.order_count() > 0 && live.rejected == 0;
  const bool good = populated && rx_digest == ref_digest && rx_next.load() == msgs + 1;
  std::printf("reference book: resting=%u accepted=%llu rejected=%llu\n", live.book.order_count(),
              (unsigned long long)live.accepted, (unsigned long long)live.rejected);
  std::printf("backend=%s msgs=%llu rate=%llu/s packets=%llu dropped_packets=%llu (%u permille, burst every %u drops) secs=%.2f (%.2f M msgs/s end-to-end incl. recovery)\n",
              backend.c_str(), (unsigned long long)msgs, (unsigned long long)rate, (unsigned long long)packets, (unsigned long long)dropped, drop_permille, big_gap_every, secs, double(msgs) / secs / 1e6);
  std::printf("tracker: applied=%llu dups=%llu gaps=%llu retransmit_req=%llu snapshot_req=%llu snapshots_applied=%llu dropped_by_snapshot=%llu buffered_peak=%llu next_seq=%llu\n",
              (unsigned long long)stats.applied, (unsigned long long)stats.duplicates, (unsigned long long)stats.gaps, (unsigned long long)stats.retransmit_requests,
              (unsigned long long)stats.snapshot_requests, (unsigned long long)stats.snapshots_applied, (unsigned long long)stats.dropped_by_snapshot,
              (unsigned long long)stats.buffered_peak, (unsigned long long)rx_next.load());
  std::printf("sender: retransmitted=%llu snapshots_served=%llu | book thread applied=%llu msgs\n", (unsigned long long)retransmitted, (unsigned long long)snapshots_served, (unsigned long long)book_applied);
  std::printf("reference digest=%016llx receiver digest=%016llx => %s\n", (unsigned long long)ref_digest, (unsigned long long)rx_digest, good ? "RECOVERED, IDENTICAL" : "MISMATCH");
  return good ? 0 : 1;
}
