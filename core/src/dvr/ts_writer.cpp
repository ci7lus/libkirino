// SPDX-License-Identifier: MPL-2.0
#include "ts_writer.hpp"
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace kirino::dvr {
FileOps FileOps::system() {
  return {
      nullptr,
      [](void *, const char *path, int flags, mode_t mode) { return ::open(path, flags, mode); },
      [](void *, int fd, const void *p, size_t n) { return ::write(fd, p, n); },
      [](void *, FILE *f) { return std::fflush(f); },
      [](void *, FILE *f) { return std::fclose(f); },
      [](void *, int fd) { return ::fsync(fd); }};
}

TSWriter::~TSWriter() {
  if (stream_)
    ops_.close(ops_.context, stream_);
}

int TSWriter::open(const char *path) {
  auto fd =
      ops_.open(ops_.context, path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR);
  if (fd < 0)
    return errno;
  created = true;
  stream_ = ::fdopen(fd, "wb");
  if (!stream_) {
    auto error = errno;
    ::close(fd);
    return error;
  }
  std::setvbuf(stream_, nullptr, _IONBF, 0);
  return 0;
}

int TSWriter::write(std::span<const uint8_t> bytes, const std::atomic<bool> &cancelled) {
  if (!stream_)
    return EBADF;
  while (!bytes.empty()) {
    if (cancelled.load())
      return ECANCELED;
    if (bytes.size() > UINT64_MAX - written)
      return EOVERFLOW;
    auto n = ops_.write(ops_.context, ::fileno(stream_), bytes.data(), bytes.size());
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return errno;
    }
    if (!n || size_t(n) > bytes.size())
      return EIO;
    if (tlv)
      tlv_end_.feed(bytes.first(size_t(n)));
    written += uint64_t(n);
    bytes = bytes.subspan(size_t(n));
  }
  return 0;
}

void TSWriter::finish(KirinoTSWriteResultView &view, bool synchronize) {
  view.destination_created = created;
  if (!stream_)
    return;
  auto promote = [&](KirinoTSWriteEnd end, int error) {
    if (view.end == KIRINO_TS_COMPLETED || view.end == KIRINO_TS_FINISHED ||
        view.end == KIRINO_TS_CANCELLED) {
      view.end = end;
      view.io_errno = error;
    }
  };
  if (ops_.flush(ops_.context, stream_) < 0) {
    view.flush_errno = errno;
    promote(KIRINO_TS_FLUSH_FAILED, errno);
  } else
    view.flush_completed = true;
  if (synchronize && view.flush_completed) {
    if (ops_.sync(ops_.context, ::fileno(stream_)) < 0) {
      view.sync_errno = errno;
      promote(KIRINO_TS_STORAGE_SYNC_FAILED, errno);
    } else
      view.storage_sync_completed = true;
  }
  struct stat status{};
  if (::fstat(::fileno(stream_), &status) == 0 && status.st_size >= 0)
    view.file_size = uint64_t(status.st_size);
  else
    promote(KIRINO_TS_WRITE_FAILED, errno);
  auto file = stream_;
  stream_ = nullptr;
  if (ops_.close(ops_.context, file) < 0) {
    view.close_errno = errno;
    promote(KIRINO_TS_CLOSE_FAILED, errno);
  } else
    view.close_completed = true;
  view.complete_packet_bytes = tlv ? tlv_end_.complete : written / 188 * 188;
}
} // namespace kirino::dvr
