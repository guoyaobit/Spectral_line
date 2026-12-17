#pragma once

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <spdlog/spdlog.h>

// Keep the checked directory open across rotations. A detached mount must
// never redirect new VDIF volumes to the filesystem underneath it.
class BasebandDisk {
  using Clock = std::chrono::steady_clock;
  int fd = -1;
  dev_t device{};
  ino_t inode{};
  std::filesystem::path path;
  uint64_t rate = 0;
  Clock::time_point next_warning{};
  bool urgent = false;
  bool read_only = false;

  void fail(const char *operation) const {
    throw std::system_error(errno, std::generic_category(),
                            std::string(operation) + " " + path.string());
  }

public:
  BasebandDisk() = default;
  BasebandDisk(const BasebandDisk &) = delete;
  BasebandDisk &operator=(const BasebandDisk &) = delete;
  ~BasebandDisk() { if (fd >= 0) ::close(fd); }

  void prepare(const std::string &root, uint64_t bytes_per_second) {
    if (!std::filesystem::exists(root)) {
      spdlog::warn("Baseband path {} missing; creating directory on the available filesystem", root);
      std::filesystem::create_directories(root);
    }
    path = std::filesystem::canonical(root);
    rate = bytes_per_second;
    fd = ::open(path.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) fail("Cannot open baseband mount");
    struct stat mount{}, parent{}, system{};
    if (::fstat(fd, &mount) || ::stat(path.parent_path().c_str(), &parent) ||
        ::stat("/", &system)) fail("Cannot inspect baseband mount");
    if (mount.st_dev == parent.st_dev)
      spdlog::warn("{} is not on a separate filesystem from its parent; check mount", directory());
    if (mount.st_dev == system.st_dev)
      spdlog::warn("{} uses the root filesystem; recording may fill the system disk", directory());
    device = mount.st_dev;
    inode = mount.st_ino;
  }

  void account_for_shared_space(BasebandDisk &other) {
    if (fd < 0 || other.fd < 0 || device != other.device) return;
    rate += other.rate;
    other.rate = rate;
    spdlog::warn("{} and {} share a filesystem; combined rate={:.3f} GB/s",
                 directory(), other.directory(), rate / 1e9);
  }

  void create_scan(const std::string &name) {
    if (fd < 0) return;
    if (::mkdirat(fd, name.c_str(), 0755) && errno != EEXIST)
      fail("Cannot create observation directory on");
    path /= name;
    int scan = ::openat(fd, name.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (scan < 0) fail("Cannot open observation directory");
    ::close(fd);
    fd = scan;
    struct stat info{};
    if (::fstat(fd, &info)) fail("Cannot inspect observation directory");
    if (info.st_dev != device)
      throw std::runtime_error("Unexpected filesystem at " + path.string());
    inode = info.st_ino;
  }

  int open_volume(const char *name) const {
    return ::openat(fd, name, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
  }
  std::string directory() const { return path.string(); }

  void check(bool startup = false) {
    if (fd < 0) return;
    struct stat info{};
    struct statvfs space{};
    if (::stat(path.c_str(), &info) || ::fstatvfs(fd, &space))
      fail("Cannot check baseband storage");
    if (info.st_dev != device || info.st_ino != inode)
      throw std::runtime_error("Baseband mount changed: " + path.string());
    const bool now_read_only = (space.f_flag & ST_RDONLY) != 0;
    if (now_read_only && !read_only)
      spdlog::warn("{} is read-only; baseband writes may fail", directory());
    read_only = now_read_only;
    const uint64_t available = uint64_t(space.f_bavail) * space.f_frsize;
    const double seconds = double(available) / rate;
    if (seconds <= 10) {
      spdlog::error("{} available={} bytes remaining={:.1f}s", directory(), available, seconds);
      throw std::runtime_error("Insufficient baseband space on " + directory());
    }
    const auto now = Clock::now();
    const bool low = seconds <= 60;
    if (seconds <= 300 && (now >= next_warning || (low && !urgent))) {
      spdlog::warn("{} available={:.2f} GB rate={:.3f} GB/s remaining={:.1f}s",
                   directory(), available / 1e9, rate / 1e9, seconds);
      next_warning = now + std::chrono::seconds(low ? 10 : 60);
    } else if (startup) {
      spdlog::info("{} available={:.2f} GB rate={:.3f} GB/s remaining={:.1f}s",
                   directory(), available / 1e9, rate / 1e9, seconds);
    }
    urgent = low;
  }
};
