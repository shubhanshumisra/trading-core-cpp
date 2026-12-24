#include "tc/receiver.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <vector>

#if defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/event.h>
#define TC_HAVE_KQUEUE 1
#endif
#if defined(__linux__)
#include <poll.h>
#if TC_HAVE_LIBURING
#include <liburing.h>
#endif
#endif

namespace tc {

namespace {

int open_udp_socket(const ReceiverConfig& cfg, uint16_t* port_out) {
  int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) throw std::runtime_error(std::string("socket: ") + std::strerror(errno));
  int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  int rcv = int(cfg.rcvbuf_bytes);
  ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(cfg.port);
  ::inet_pton(AF_INET, cfg.bind_ip.c_str(), &a.sin_addr);
  if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) { ::close(fd); throw std::runtime_error(std::string("bind: ") + std::strerror(errno)); }
  socklen_t alen = sizeof a;
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &alen);
  *port_out = ntohs(a.sin_port);
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
  return fd;
}

// ---------------------------------------------------------------------------
#if TC_HAVE_KQUEUE
class KqueueReceiver final : public UdpReceiver {
 public:
  explicit KqueueReceiver(const ReceiverConfig& cfg) : cfg_(cfg), arena_(size_t(cfg.buffer_count) * cfg.buffer_size) {
    fd_ = open_udp_socket(cfg, &port_);
    kq_ = ::kqueue();
    struct kevent ev; EV_SET(&ev, fd_, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    ::kevent(kq_, &ev, 1, nullptr, 0, nullptr);
  }
  ~KqueueReceiver() override { ::close(kq_); ::close(fd_); }

  int poll(const PacketHandler& h, int timeout_ms) override {
    struct kevent ev;
    timespec ts{timeout_ms / 1000, (timeout_ms % 1000) * 1000000L};
    const int n = ::kevent(kq_, nullptr, 0, &ev, 1, timeout_ms < 0 ? nullptr : &ts);
    if (n <= 0) return 0;
    // Drain: fill arena slots until EAGAIN or the arena is full, then hand out.
    int got = 0;
    for (uint32_t i = 0; i < cfg_.buffer_count; ++i) {
      uint8_t* slot = arena_.data() + size_t(i) * cfg_.buffer_size;
      const ssize_t r = ::recvfrom(fd_, slot, cfg_.buffer_size, 0, nullptr, nullptr);
      if (r < 0) break;  // EAGAIN
      h(PacketView{slot, size_t(r)}); ++got;
    }
    packets_ += uint64_t(got);
    return got;
  }
  uint16_t bound_port() const override { return port_; }
  const char* backend_name() const override { return "kqueue+recvfrom"; }
  uint64_t packets() const override { return packets_; }

 private:
  ReceiverConfig cfg_;
  std::vector<uint8_t> arena_;
  int fd_ = -1, kq_ = -1;
  uint16_t port_ = 0;
  uint64_t packets_ = 0;
};
#endif

// ---------------------------------------------------------------------------
#if defined(__linux__) && TC_HAVE_LIBURING
// Multishot recv + provided buffer ring.
class IoUringReceiver final : public UdpReceiver {
 public:
  explicit IoUringReceiver(const ReceiverConfig& cfg) : cfg_(cfg) {
    fd_ = open_udp_socket(cfg, &port_);
    io_uring_params p{};
    // No SINGLE_ISSUER / DEFER_TASKRUN: the receiver is created on one thread and
    // polled on another, which those flags forbid (every submit fails).
    if (io_uring_queue_init_params(cfg.buffer_count * 2, &ring_, &p) < 0) throw std::runtime_error("io_uring_queue_init");
    // provided-buffer ring: the kernel picks a free buffer per datagram
    int ret = 0;
    buf_ring_ = io_uring_setup_buf_ring(&ring_, cfg.buffer_count, kBgid, 0, &ret);
    if (!buf_ring_) throw std::runtime_error("io_uring_setup_buf_ring");
    arena_.resize(size_t(cfg.buffer_count) * cfg.buffer_size);
    for (uint32_t i = 0; i < cfg.buffer_count; ++i)
      io_uring_buf_ring_add(buf_ring_, arena_.data() + size_t(i) * cfg.buffer_size, cfg.buffer_size, i,
                            io_uring_buf_ring_mask(cfg.buffer_count), int(i));
    io_uring_buf_ring_advance(buf_ring_, int(cfg.buffer_count));
  }
  ~IoUringReceiver() override { io_uring_queue_exit(&ring_); ::close(fd_); }

  int poll(const PacketHandler& h, int timeout_ms) override {
    __kernel_timespec ts{timeout_ms / 1000, (timeout_ms % 1000) * 1000000LL};
    io_uring_cqe* cqe;
    if (rearm_) { rearm_ = false; arm(); }  // first arm happens on the polling thread
    if (io_uring_submit_and_wait_timeout(&ring_, &cqe, 1, timeout_ms < 0 ? nullptr : &ts, nullptr) < 0) return 0;
    int got = 0; unsigned head; unsigned seen = 0;
    io_uring_for_each_cqe(&ring_, head, cqe) {
      ++seen;
      if (!(cqe->flags & IORING_CQE_F_MORE)) rearm_ = true;  // multishot ended, for any reason
      if (cqe->res < 0) continue;
      if (!(cqe->flags & IORING_CQE_F_BUFFER)) continue;
      const uint32_t bid = cqe->flags >> IORING_CQE_BUFFER_SHIFT;
      uint8_t* slot = arena_.data() + size_t(bid) * cfg_.buffer_size;
      h(PacketView{slot, size_t(cqe->res)}); ++got;
      // give the buffer back
      io_uring_buf_ring_add(buf_ring_, slot, cfg_.buffer_size, bid, io_uring_buf_ring_mask(cfg_.buffer_count), 0);
      io_uring_buf_ring_advance(buf_ring_, 1);
    }
    io_uring_cq_advance(&ring_, seen);
    if (rearm_) { rearm_ = false; arm(); }
    packets_ += uint64_t(got);
    return got;
  }
  uint16_t bound_port() const override { return port_; }
  const char* backend_name() const override { return "io_uring multishot recv"; }
  uint64_t packets() const override { return packets_; }

 private:
  static constexpr int kBgid = 7;
  void arm() {
    io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    io_uring_prep_recv_multishot(sqe, fd_, nullptr, 0, 0);
    sqe->flags |= IOSQE_BUFFER_SELECT; sqe->buf_group = kBgid;
    io_uring_submit(&ring_);
  }
  ReceiverConfig cfg_;
  io_uring ring_{};
  io_uring_buf_ring* buf_ring_ = nullptr;
  std::vector<uint8_t> arena_;
  int fd_ = -1; uint16_t port_ = 0; uint64_t packets_ = 0; bool rearm_ = true;
};
#endif

#if defined(__linux__)
// Portable Linux fallback: poll() + recvmmsg() batches. UNTESTED here.
class RecvmmsgReceiver final : public UdpReceiver {
 public:
  explicit RecvmmsgReceiver(const ReceiverConfig& cfg) : cfg_(cfg), arena_(size_t(cfg.buffer_count) * cfg.buffer_size),
      iov_(cfg.buffer_count), msgs_(cfg.buffer_count) {
    fd_ = open_udp_socket(cfg, &port_);
    for (uint32_t i = 0; i < cfg.buffer_count; ++i) {
      iov_[i] = {arena_.data() + size_t(i) * cfg.buffer_size, cfg.buffer_size};
      msgs_[i].msg_hdr.msg_iov = &iov_[i]; msgs_[i].msg_hdr.msg_iovlen = 1;
    }
  }
  ~RecvmmsgReceiver() override { ::close(fd_); }
  int poll(const PacketHandler& h, int timeout_ms) override {
    pollfd p{fd_, POLLIN, 0};
    if (::poll(&p, 1, timeout_ms) <= 0) return 0;
    const int n = ::recvmmsg(fd_, msgs_.data(), cfg_.buffer_count, MSG_DONTWAIT, nullptr);
    for (int i = 0; i < n; ++i) h(PacketView{static_cast<uint8_t*>(iov_[i].iov_base), msgs_[i].msg_len});
    if (n > 0) packets_ += uint64_t(n);
    return n > 0 ? n : 0;
  }
  uint16_t bound_port() const override { return port_; }
  const char* backend_name() const override { return "poll+recvmmsg"; }
  uint64_t packets() const override { return packets_; }
 private:
  ReceiverConfig cfg_; std::vector<uint8_t> arena_; std::vector<iovec> iov_; std::vector<mmsghdr> msgs_;
  int fd_ = -1; uint16_t port_ = 0; uint64_t packets_ = 0;
};
#endif

}  // namespace

std::unique_ptr<UdpReceiver> UdpReceiver::create(const ReceiverConfig& cfg) {
#if defined(__linux__) && TC_HAVE_LIBURING
  try { return std::make_unique<IoUringReceiver>(cfg); } catch (const std::exception&) { /* fall through */ }
#endif
#if defined(__linux__)
  return std::make_unique<RecvmmsgReceiver>(cfg);
#elif TC_HAVE_KQUEUE
  return std::make_unique<KqueueReceiver>(cfg);
#else
#error "no UDP receiver backend for this platform"
#endif
}

UdpSender::UdpSender(const std::string& ip, uint16_t port) {
  fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port);
  ::inet_pton(AF_INET, ip.c_str(), &a.sin_addr);
  ::connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a);
  int snd = 8 << 20; ::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
}
UdpSender::~UdpSender() { if (fd_ >= 0) ::close(fd_); }
bool UdpSender::send(const uint8_t* data, size_t len) noexcept {
  for (;;) {
    const ssize_t r = ::send(fd_, data, len, 0);
    if (r == ssize_t(len)) return true;
    if (r < 0 && (errno == ENOBUFS || errno == EAGAIN)) { ::usleep(50); continue; }
    return false;
  }
}

}  // namespace tc
