// Developer: YAO GUO, Institute of Automation, Chinese Academy of Sciences.

#include <Globalcfg.hpp>
#include <LocalSdfitsWriter.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <future>
#include <inttypes.h>
#include <iomanip>
#include <iostream>
#include <pthread.h>
#include <sstream>
#include <spdlog/spdlog.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
extern int dpdk();

static void report_rx_stats(const GlobalConfig &cfg, spdlog::logger &log) {
  using Stats = GlobalConfig::RxStats;
  using Row = std::array<std::string, 6>;
  const Row header{"Stream", "Received", "Lost", "Loss(%)", "Late/Dup", "QFull"};
  const auto make_row = [](std::string label, const Stats &s) {
    // Only aligned, forward-moving packets and gaps span the VDIF sequence.
    const double span = static_cast<double>(s.received - s.unaligned - s.late) + s.lost;
    std::ostringstream rate;
    if (span > 0)
      rate << std::fixed << std::setprecision(6) << 100.0 * s.lost / span;
    else
      rate << "N/A";
    return Row{label, std::to_string(s.received), std::to_string(s.lost),
               rate.str(), std::to_string(s.late), std::to_string(s.queue_full)};
  };
  Stats total;
  bool any_warning = false;
  std::array<size_t, 6> widths{};
  const auto measure = [&](const Row &row) {
    for (size_t i = 0; i < row.size(); ++i)
      widths[i] = std::max(widths[i], row[i].size());
  };
  measure(header);
  std::vector<std::pair<Row, bool>> rows;
  for (size_t i = 0; i < cfg.streams.size(); ++i) {
    if (!cfg.streams[i].enable) continue;
    const auto &s = cfg.streams[i].rx_stats;
    total.received += s.received;
    total.lost += s.lost;
    total.late += s.late;
    total.queue_full += s.queue_full;
    total.unaligned += s.unaligned;
    const bool warning = s.received == s.unaligned || s.lost || s.late || s.queue_full;
    any_warning |= warning;
    rows.emplace_back(make_row(std::to_string(i), s), warning);
    measure(rows.back().first);
  }
  if (rows.empty()) return;
  const Row totals = make_row("Total", total);
  measure(totals);
  const auto print = [&](const Row &row, bool warning) {
    std::ostringstream line;
    if (!warning) line << "   "; // Align [info] with [warning].
    for (size_t i = 0; i < row.size(); ++i)
      line << (i ? "  " : "") << std::setw(widths[i]) << row[i];
    log.log(warning ? spdlog::level::warn : spdlog::level::info, "{}", line.str());
  };
  log.info("VDIF RX Statistics");
  print(header, false);
  for (const auto &row : rows) print(row.first, row.second);
  print(totals, any_warning);
}

static void remove_stale_monitor_files(GlobalConfig &cfg) {
  size_t removed_files = 0;
  for (int stream_id = 0; stream_id < cfg.max_streams; ++stream_id) {
    const std::string path =
        "/dev/shm/server_" + std::to_string(cfg.ServerID) + "_stream_" +
        std::to_string(stream_id) + ".bin";

    if (unlink(path.c_str()) == 0) {
      removed_files++;
    } else if (errno != ENOENT) {
      cfg.logger_->warn("Cannot remove stale monitor file {}: {}", path,
                        std::strerror(errno));
    }
  }
  cfg.logger_->debug("Removed {} stale monitor file(s) for server {}",
                    removed_files, cfg.ServerID);
}

extern int init(std::vector<std::thread> &workers);
static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "Stop flag must be signal safe");
std::atomic<bool> stop_requested{false};
static void request_stop(int) {
  stop_requested.store(true, std::memory_order_relaxed);
}
int main() {
  ::umask(0022);
  auto &cfg = GlobalConfig::getInstance();
  cfg.initlog();
  struct sigaction action{};
  action.sa_handler = request_stop;
  action.sa_flags = SA_RESTART;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGTERM, &action, nullptr) || sigaction(SIGINT, &action, nullptr)) {
    cfg.logger_->critical("Cannot install stop handler: {}", std::strerror(errno));
    return 1;
  }
  std::vector<std::thread> workers;
  std::future<int> receiver;
  int status = 0;
  try {
    if (!cfg.initFromYaml("config.yaml")) {
      return 1;
    }
    if (cfg.skip_observation) {
      cfg.logger_->info("SKIPPED: no subbands enabled");
      spdlog::shutdown();
      return 0;
    }
    LocalSdfitsWriter::instance().configure(
        cfg.local_sdfits_enabled, cfg.local_sdfits_folder,
        cfg.local_sdfits_queue_bytes);
    remove_stale_monitor_files(cfg);
    init(workers);
    std::unique_lock<std::mutex> lock(cfg.init_mutex);
    cfg.init_cv.wait(lock, [&cfg] {
      return cfg.ready_threads == cfg.total_threads ||
             cfg.baseband_failed.load(std::memory_order_relaxed);
    });
    lock.unlock();
    if (!stop_requested.load(std::memory_order_relaxed)) {
      cfg.logger_->info("Subband initialization complete; starting DPDK");
      receiver = std::async(std::launch::async, dpdk);
      // Watch from main, never the RX or disk writer threads. A completed
      // receiver wakes wait_for immediately, including during SIGTERM.
      if (cfg.observation_mode == ObservationMode::BASEBAND) {
        while (receiver.wait_for(std::chrono::seconds(1)) == std::future_status::timeout &&
               !stop_requested.load(std::memory_order_relaxed)) {
          for (auto &disk : cfg.baseband_disks) disk.check();
        }
      }
      status = receiver.get();
    }
  } catch (const std::exception &e) {
    cfg.logger_->critical("Receiver stopped: {}", e.what());
    status = 1;
  }
  stop_requested.store(true, std::memory_order_relaxed);
  if (receiver.valid()) receiver.wait();
  for (auto &worker : workers) worker.join();
  if (cfg.baseband_failed.load(std::memory_order_relaxed)) status = 1;
  if (!LocalSdfitsWriter::instance().shutdown()) status = 1;
  if (cfg.observation_mode != ObservationMode::BASEBAND) {
    if (void *context = spectrum_zmq_context()) {
      while (zmq_ctx_term(context) != 0) {
        if (zmq_errno() != EINTR) return 1;
      }
    }
  }
  const auto overwritten = spdlog::thread_pool()->overrun_counter();
  spdlog::shutdown();
  // Report through the same sink without putting another entry in the queue.
  spdlog::logger summary("shutdown", cfg.logger_->sinks().front());
  report_rx_stats(cfg, summary);
  if (overwritten)
    summary.warn("Async log queue entries overwritten: {}", overwritten);
  return status;
}
