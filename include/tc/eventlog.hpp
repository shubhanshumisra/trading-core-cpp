#pragma once
// Single-writer, append-only binary event log.
//
// Every inbound event the engine reacts to (feed message, gateway order
// command, timer tick) is written here *before* it is applied, with the
// logical timestamp the engine will see. Nothing the engine does reads a wall
// clock, so the log is the complete input and a replay is bit-for-bit.
//
//   file  = Header | Record*
//   Header= magic[8]="TCLOG\0\0\1" seed:u64 flags:u64 reserved:u64       (32 B)
//   Record= type:u8 len:u16 ts:u64 payload[len]                           (11 B + len)
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace tc {

enum class EventType : uint8_t { Feed = 1, Order = 2, Tick = 3 };

enum class OrderKind : uint8_t { Limit = 0, Market = 1, Cancel = 2, Delete = 3, Replace = 4 };

struct OrderCmd {              // 32 bytes, stored verbatim (host endian; log is per-machine)
  uint64_t id;                 // order id (Limit/Market/Cancel/Delete: the order; Replace: the OLD id)
  uint64_t id2;                // Replace: NEW id
  uint32_t price;
  uint32_t qty;
  OrderKind kind;
  uint8_t side;                // 0 buy, 1 sell
  uint8_t _pad[6];
};
static_assert(sizeof(OrderCmd) == 32);

struct LogHeader {
  char magic[8];
  uint64_t seed;
  uint64_t flags;
  uint64_t reserved;
};
static_assert(sizeof(LogHeader) == 32);

struct Record {
  EventType type;
  uint64_t ts;
  const uint8_t* payload;
  uint16_t len;
};

class EventLogWriter {
 public:
  EventLogWriter(const std::string& path, uint64_t seed, uint64_t flags = 0);
  ~EventLogWriter();
  void append(EventType t, uint64_t ts, const void* payload, uint16_t len) noexcept;
  void append_order(uint64_t ts, const OrderCmd& c) noexcept { append(EventType::Order, ts, &c, sizeof c); }
  void append_feed(uint64_t ts, const uint8_t* msg, uint16_t len) noexcept { append(EventType::Feed, ts, msg, len); }
  void append_tick(uint64_t ts) noexcept { append(EventType::Tick, ts, nullptr, 0); }
  // Hands buffered records to the OS. Does not fsync, so it is not power-cut safe.
  // Returns false if any write since opening has failed.
  bool flush();
  uint64_t records() const noexcept { return records_; }
 private:
  std::FILE* f_ = nullptr;
  std::vector<char> iobuf_;
  uint64_t records_ = 0;
  bool ok_ = true;
};

class EventLogReader {
 public:
  explicit EventLogReader(const std::string& path);   // throws on bad magic
  const LogHeader& header() const noexcept { return hdr_; }
  // Iterates records in order; fn(const Record&). Returns records visited.
  template <class Fn> uint64_t for_each(Fn&& fn) const {
    const uint8_t* p = data_.data() + sizeof(LogHeader);
    const uint8_t* end = data_.data() + data_.size();
    uint64_t n = 0;
    while (p + 11 <= end) {
      Record r; r.type = EventType(p[0]);
      uint16_t len; std::memcpy(&len, p + 1, 2);
      std::memcpy(&r.ts, p + 3, 8);
      r.len = len; r.payload = p + 11;
      if (p + 11 + len > end) break;
      fn(r); ++n; p += 11 + len;
    }
    return n;
  }
 private:
  LogHeader hdr_{};
  std::vector<uint8_t> data_;
};

}  // namespace tc
