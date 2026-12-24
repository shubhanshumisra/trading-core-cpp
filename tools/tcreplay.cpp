// Deterministic record / replay.
//   tcreplay record --out run.log [--orders N] [--feed M] [--seed S] [--inject-bug] [--check-every K]
//   tcreplay replay --in  run.log [--inject-bug] [--check-every K]
// record: a single writer thread generates gateway orders, feed messages and
//         timer ticks, appends each to the log BEFORE applying it, and runs the
//         engine. Prints the output digest and, if an invariant check fails,
//         the exact event index where it did.
// replay: reads the log and applies the same records; must print the same
//         digest (and the same failing index when the same bug is injected).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "tc/engine.hpp"
#include "tc/eventlog.hpp"
#include "tc/gen.hpp"
#include "tc/ordergen.hpp"

struct Outcome { uint64_t events = 0, fills = 0, digest = 0; long long failed_at = -1; std::string why; uint64_t digest_at_failure = 0; };

static void print(const char* mode, const Outcome& o, bool bug) {
  std::printf("{\"mode\":\"%s\",\"inject_bug\":%s,\"events\":%llu,\"fills\":%llu,\"digest\":\"%016llx\",\"failed_at\":%lld,\"why\":\"%s\",\"digest_at_failure\":\"%016llx\"}\n",
              mode, bug ? "true" : "false", (unsigned long long)o.events, (unsigned long long)o.fills, (unsigned long long)o.digest,
              o.failed_at, o.why.c_str(), (unsigned long long)o.digest_at_failure);
}

static bool check(tc::Engine& e, uint64_t idx, uint64_t every, Outcome& o) {
  if (every == 0 || idx % every != 0 || o.failed_at >= 0) return true;
  if (const char* m = e.check_invariants()) { o.failed_at = (long long)idx; o.why = m; o.digest_at_failure = e.digest(); return false; }
  return true;
}

int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: tcreplay record|replay ...\n"); return 2; }
  const std::string mode = argv[1];
  std::string path; uint64_t orders = 200'000, feed = 100'000, seed = 11, every = 1000; bool bug = false;
  for (int i = 2; i < argc; ++i) {
    if ((!std::strcmp(argv[i], "--out") || !std::strcmp(argv[i], "--in")) && i + 1 < argc) path = argv[++i];
    else if (!std::strcmp(argv[i], "--orders") && i + 1 < argc) orders = std::strtoull(argv[++i], nullptr, 10);
    else if (!std::strcmp(argv[i], "--feed") && i + 1 < argc) feed = std::strtoull(argv[++i], nullptr, 10);
    else if (!std::strcmp(argv[i], "--seed") && i + 1 < argc) seed = std::strtoull(argv[++i], nullptr, 10);
    else if (!std::strcmp(argv[i], "--check-every") && i + 1 < argc) every = std::strtoull(argv[++i], nullptr, 10);
    else if (!std::strcmp(argv[i], "--inject-bug")) bug = true;
    else { std::fprintf(stderr, "unknown arg %s\n", argv[i]); return 2; }
  }
  if (path.empty()) { std::fprintf(stderr, "need --out/--in\n"); return 2; }
  tc::Engine engine(1u << 18);
  engine.set_bug_injection(bug);
  Outcome o;

  if (mode == "record") {
    tc::EventLogWriter log(path, seed, bug ? 1 : 0);
    tc::OrderGen::Config oc; oc.seed = seed; tc::OrderGen og(oc);
    tc::ItchGenerator::Config ic; ic.seed = seed ^ 0xfeed; ic.symbols = 1; tc::ItchGenerator ig(ic);
    std::mt19937_64 sched(seed * 31 + 7);   // interleaving schedule is part of the log, not re-derived
    std::vector<uint8_t> buf(256);
    uint64_t lts = 1'000'000, idx = 0, no = 0, nf = 0;
    const uint64_t total = orders + feed;
    while (no + nf < total) {
      lts += 1 + sched() % 500;
      const bool pick_feed = nf < feed && (no >= orders || (sched() % total) < feed);
      if (pick_feed) {
        tc::itch::Encoder enc{buf.data(), buf.size()};
        ig.next(enc);
        const uint8_t* msg = buf.data() + 2; const uint16_t len = tc::itch::be16(buf.data());
        log.append_feed(lts, msg, len);                       // write-ahead
        engine.apply(tc::Record{tc::EventType::Feed, lts, msg, len});
        ++nf;
      } else {
        const tc::OrderCmd c = og.next();
        log.append_order(lts, c);
        engine.apply(tc::Record{tc::EventType::Order, lts, reinterpret_cast<const uint8_t*>(&c), sizeof c});
        ++no;
      }
      ++idx;
      if (idx % 997 == 0) { lts += 1000; log.append_tick(lts); engine.apply(tc::Record{tc::EventType::Tick, lts, nullptr, 0}); ++idx; }
      check(engine, idx, every, o);
    }
    if (!log.flush()) { std::fprintf(stderr, "failed to write %s\n", path.c_str()); return 1; }
  } else if (mode == "replay") {
    tc::EventLogReader log(path);
    uint64_t idx = 0;
    log.for_each([&](const tc::Record& r) { engine.apply(r); ++idx; check(engine, idx, every, o); });
  } else { std::fprintf(stderr, "mode must be record|replay\n"); return 2; }

  o.events = engine.events(); o.fills = engine.fills(); o.digest = engine.digest();
  print(mode.c_str(), o, bug);
  std::printf("{\"feed_resting\":%u,\"feed_accepted\":%llu,\"feed_rejected\":%llu}\n", engine.feed().book.order_count(),
              (unsigned long long)engine.feed().accepted, (unsigned long long)engine.feed().rejected);
  return 0;
}
