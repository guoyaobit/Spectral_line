#pragma once

#include "readerwritercircularbuffer.h"
#include "readerwriterqueue.h"
#include "spdlog/async.h"
#include "spdlog/sinks/stdout_sinks.h"
#include "spdlog/spdlog.h"
#include <ObservationId.hpp>
#include <BasebandDisk.hpp>
#include <SpectrumSender.hpp>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <condition_variable>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <timing.hpp>
#include <vdif.hpp>
#include <vector>
#include <yaml-cpp/yaml.h>
enum class ObservationMode : uint8_t {
  BASEBAND = 0, // Raw baseband recording
  SPECTRAL = 1, // Spectral-line observation
  CONTINUUM = 2 // Continuum observation
};
enum class BeamId : uint8_t {
  A = 0,
  B = 1,
};
struct Packet {
  uint8_t payload[8192]; // 4096*(Re + Im)
};
struct PacketBatch {
  int count;
  uint64_t batch_id = 0;          // packet_id / count
  uint32_t received_count = 0;    // unique packets actually received
  bool header_valid = false;      // hdrs[0] contains batch start time
  std::vector<uint64_t> pkt_id;
  std::vector<uint8_t> noise_state;
  bool valid = false;
  Packet *buffer; // Contiguous packet buffer
  std::vector<VDIF> hdrs;
  std::vector<Packet *> pkts; // Packets for one FFT interval
};

extern std::atomic<bool> stop_requested;

// Bound idle waits without consuming queued raw batches on shutdown.
inline bool next_batch(moodycamel::BlockingReaderWriterCircularBuffer<PacketBatch *> *queue,
                       PacketBatch *&batch) {
  while (!stop_requested.load(std::memory_order_relaxed)) {
    if (queue->wait_dequeue_timed(batch, 10000))
      return !stop_requested.load(std::memory_order_relaxed);
  }
  return false;
}

// Integrated result stored on the host.
struct StokesResult {
  size_t frame_id;         // Frame or integration interval
  std::vector<float> data; // One float4 (I, Q, U, V) per frequency bin
};
struct WindowConfig {
  // Actual FFT-bin-aligned frequency range. end_freq is exclusive.
  double start_freq;
  double end_freq;
  size_t start_idx;
  double center_freq;
  double BW;
  SpectrumSender sender;
  spectrum_header header;
  int port;
};
struct SubbandConfig {
  u_int8_t subband_id;
  bool enable = true;
  BeamId beam = BeamId::A;
  int gpu_id;
  double start_freq;
  double end_freq;
  static constexpr double BW = 256e6;
  int port;
  std::vector<WindowConfig *> windows;
};
struct NoiseSourceConfig {
  double period_ms = 1000.0;
  double duty_cycle = 50.0;
  double transition_blank_ms = 10.0;
  uint64_t period_ns = 1000000000ULL;
  uint64_t on_ns = 500000000ULL;
  uint64_t blank_ns = 10000000ULL;

  static uint64_t milliseconds_to_ns(double value, const char *name) {
    const double ns = value * 1000000.0;
    if (!std::isfinite(value) || value < 0.0 || !std::isfinite(ns) ||
        static_cast<long double>(ns) >=
            static_cast<long double>(std::numeric_limits<uint64_t>::max()))
      throw std::runtime_error(std::string(name) + " must be finite, non-negative and fit in nanoseconds");
    return static_cast<uint64_t>(ns);
  }

  void validate() {
    period_ns = milliseconds_to_ns(period_ms, "noise_source.period_ms");
    if (period_ns == 0)
      throw std::runtime_error("noise_source.period_ms must be at least 1 ns");
    if (!std::isfinite(duty_cycle) || duty_cycle <= 0.0 || duty_cycle >= 100.0)
      throw std::runtime_error("noise_source.duty_cycle must be finite and between 0 and 100");
    const long double duration = static_cast<long double>(period_ns) * duty_cycle / 100.0L;
    if (duration < 1.0L || duration >= static_cast<long double>(period_ns))
      throw std::runtime_error("Noise ON and OFF durations must each be at least 1 ns");
    on_ns = static_cast<uint64_t>(duration);
    blank_ns = milliseconds_to_ns(transition_blank_ms, "noise_source.transition_blank_ms");
  }
};
class GlobalConfig {
public:
  static GlobalConfig &getInstance() {
    static GlobalConfig instance;
    return instance;
  }
  GlobalConfig(const GlobalConfig &) = delete;
  GlobalConfig &operator=(const GlobalConfig &) = delete;
  std::shared_ptr<spdlog::logger> logger_;
  std::mutex init_mutex;
  std::condition_variable init_cv;
  std::string receiver_name = "7mm";

  size_t ready_threads = 0;
  size_t total_threads = 0;
  void initlog() {
    spdlog::init_thread_pool(1 << 16, 1); // 64K queue, one worker thread


    logger_ = std::make_shared<spdlog::async_logger>(
        "async_logger", std::make_shared<spdlog::sinks::stdout_sink_mt>(),
        spdlog::thread_pool(),
        spdlog::async_overflow_policy::overrun_oldest);

    spdlog::set_default_logger(logger_);
    // The journal already records the host time and process ID.
    spdlog::set_pattern(std::getenv("JOURNAL_STREAM")
                            ? "[%^%l%$] %v"
                            : "[%Y-%m-%d %H:%M:%S.%e] [thread %t] [%^%l%$] %v");
    spdlog::set_level(spdlog::level::debug);
    spdlog::flush_every(std::chrono::seconds(1));
  }
  // Runtime defaults.
  bool Debug_mode = false;
  int ServerID = 0;
  std::string Observation_ID;
  uint32_t Observation_numeric_id = 0;
  uint8_t max_streams = 16;        // Maximum number of receive streams
  uint8_t enabled_streams = 0;     // Number of enabled receive streams
  bool skip_observation = false;
  const int sampling_rate = 256e6; // samaping rate
  std::string Storage_node_ip;
  const int precision = 1 + 1;  // real 8bit ,image 8bit
  const int packet_size = 8192; // Payload bytes per packet
  int total_nfft = 65536;       // must be multipied by 4096
  const int Max_nfft = 65536 * 256;
  double win_bw = 256e6;
  int win_channels = 4096;
  double integration_t = 1;
  ObservationMode observation_mode = ObservationMode::SPECTRAL;
  bool cal_mode = false;
  NoiseSourceConfig noise_source;
  BasebandDisk baseband_disks[2];
  std::atomic<bool> baseband_failed{false};
  int Baseband_bits = 8;
  bool subband_monitor = false; // Publish recent frames for monitoring
  bool local_sdfits_enabled = false;
  YAML::Node sdfits_metadata;
  std::string local_sdfits_folder = "/data";
  std::string object;
  bool source_on = true;
  size_t local_sdfits_queue_bytes = 2048ULL * 1024ULL * 1024ULL;
  // Packets in one FFT interval.
  int batchsize() const { return total_nfft / 4096; }
  // Duration of one FFT interval.
  double fft_period() const {
    return static_cast<double>(total_nfft) / sampling_rate;
  }

  uint64_t integration_window_ns() const {
    (void)integration_fft_count(integration_t, total_nfft, sampling_rate);
    const uint64_t minimum = observation_mode == ObservationMode::CONTINUUM
        ? 1000000000ULL / VDIF::FRAMES_PER_SECOND : std::llround(fft_period() * 1e9);
    return std::max<uint64_t>(minimum, std::llround(integration_t * 1e9));
  }
  // Input queues and backing memory.
  size_t Memory_pool_per_stream = 64; // GB
  Packet *packet_pool = nullptr;
  std::size_t QUEUE_CAPACITY = 64; // key value about memory usage
  std::vector<SubbandConfig *> subbands;
  struct RxStats {
    uint64_t received = 0;
    uint64_t lost = 0;
    uint64_t late = 0;
    uint64_t queue_full = 0;
    uint64_t unaligned = 0;
  };
  struct StreamContext {
    bool enable = false;
    RxStats rx_stats;

    int subband_id = -1;

    int pool_index = -1;

    moodycamel::BlockingReaderWriterCircularBuffer<PacketBatch *> queue;

    std::vector<PacketBatch *> pool;

    StreamContext(size_t queue_capacity) : queue(queue_capacity) {}
  };
  std::vector<StreamContext> streams;
  ObservationMode parseObservationMode(const YAML::Node &node) {
    const int mode = node.as<int>();

    switch (mode) {
    case 0:
      return ObservationMode::BASEBAND;
    case 1:
      return ObservationMode::SPECTRAL;
    case 2:
      return ObservationMode::CONTINUUM;
    default:
      throw std::runtime_error(
          "Invalid observation_mode: " + std::to_string(mode) +
          " (valid values: 0, 1, 2)");
    }
  }
  // Load and validate the YAML configuration.
  bool initFromYaml(const std::string &filename) {
    try {
      YAML::Node config = YAML::LoadFile(filename);
      if (config["Debug"])
        Debug_mode = config["Debug"].as<bool>();
      logger_->set_level(Debug_mode ? spdlog::level::debug
                                   : spdlog::level::info);
      if (!config["ServerID"] || !config["ServerID"].IsScalar())
        throw std::runtime_error("Configuration is missing ServerID");
      ServerID = config["ServerID"].as<int>();
      if (ServerID < 0 || ServerID > 7)
        throw std::runtime_error("ServerID must be between 0 and 7");
      Observation_ID.clear();
      Observation_numeric_id = 0;
      const YAML::Node observation_id_node = config["Observation_ID"];
      if (observation_id_node && !observation_id_node.IsNull()) {
        if (!observation_id_node.IsScalar())
          throw std::runtime_error("Observation_ID must be a scalar");
        Observation_ID = observation_id_node.as<std::string>();
        if (!Observation_ID.empty() &&
            !observation_id_is_valid(Observation_ID))
          throw std::runtime_error(
              "Observation_ID must contain 1-64 ASCII letters, digits, '.', "
              "'_' or '-' and must not be '.' or '..'");
        if (!Observation_ID.empty())
          Observation_numeric_id = observation_id_numeric(Observation_ID);
      }
      if (!Observation_ID.empty()) {
        logger_->info("Observation_ID = {} (spectrum obs_id={})",
                      Observation_ID, Observation_numeric_id);
      } else {
        logger_->warn(
            "Observation_ID is not configured; using manual mode with "
            "spectrum obs_id=0");
      }
      if (config["observation_mode"])
        observation_mode = parseObservationMode(config["observation_mode"]);
      // A deliberately idle node needs no mode-specific resources or paths.
      const auto slots = config["subbands"];
      const size_t slot_count = max_streams / 2;
      if (!slots || !slots.IsSequence())
        throw std::runtime_error("Configuration is missing subbands");
      if (slots.size() == 0 || slots.size() > slot_count)
        throw std::runtime_error("Configure between 1 and 8 subband entries");
      skip_observation = true;
      for (const auto &slot : slots) {
        if (slot["enable"].as<bool>())
          skip_observation = false;
      }
      if (skip_observation)
        return true;

      const bool spectral = observation_mode == ObservationMode::SPECTRAL;
      const bool baseband = observation_mode == ObservationMode::BASEBAND;
      if (spectral && config["local_sdfits"]) {
        const YAML::Node local_sdfits = config["local_sdfits"];
        if (!local_sdfits.IsMap())
          throw std::runtime_error("local_sdfits must be a mapping");
        if (local_sdfits["enabled"])
          local_sdfits_enabled = local_sdfits["enabled"].as<bool>();
        if (local_sdfits_enabled) {
          sdfits_metadata = config["sdfits_metadata"];
          local_sdfits_folder = "/data";
          if (local_sdfits["storage_folder"]) {
            if (!local_sdfits["storage_folder"].IsScalar())
              throw std::runtime_error(
                  "local_sdfits.storage_folder must be a scalar");
            local_sdfits_folder =
                local_sdfits["storage_folder"].as<std::string>();
          }
          if (local_sdfits_folder.empty())
            throw std::runtime_error(
                "local_sdfits.storage_folder must not be empty");
          // Top-level scan keys match Recorder. Read old nested keys only
          // as a fallback for existing processing-node deployments.
          if (config["object"])
            object = config["object"].as<std::string>();
          else if (local_sdfits["object"])
            object = local_sdfits["object"].as<std::string>();
          if (config["source_on"])
            source_on = config["source_on"].as<bool>();
          else if (local_sdfits["source_on"])
            source_on = local_sdfits["source_on"].as<bool>();
          size_t queue_mb = 2048;
          if (local_sdfits["queue_mb"])
            queue_mb = local_sdfits["queue_mb"].as<size_t>();
          if (queue_mb == 0 || queue_mb > 16384)
            throw std::runtime_error(
                "local_sdfits.queue_mb must be between 1 and 16384");
          local_sdfits_queue_bytes = queue_mb * 1024ULL * 1024ULL;

          const std::string directory =
              Observation_ID.empty()
                  ? automatic_observation_directory_id(
                        object, source_on ? "ON" : "OFF")
                  : Observation_ID;
          local_sdfits_folder =
              (std::filesystem::path(local_sdfits_folder) / directory)
                  .string();
          std::filesystem::create_directories(local_sdfits_folder);
          logger_->info("Local SDFITS output directory: {}",
                        local_sdfits_folder);
        }
      }
      if (config["Memory_pool_per_stream"])
        Memory_pool_per_stream =
            config["Memory_pool_per_stream"].as<size_t>(); // GB
      if (baseband) {
        if (config["Baseband_bits"] && config["Baseband_bits"].IsScalar()) {
          Baseband_bits = config["Baseband_bits"].as<int>();
        } else {
          throw std::runtime_error("Configuration is missing Baseband_bits");
        }
        if (Baseband_bits != 8 && Baseband_bits != 4 && Baseband_bits != 2) {
          throw std::runtime_error("Baseband_bits must be one of 8, 4, or 2");
        }
        total_nfft = Baseband_bits == 2 ? 8192 * 512 : 8192 * 256;
      }
      if (config["subband_monitor"])
        subband_monitor = config["subband_monitor"].as<bool>();
      if (spectral) {
        if (config["win_bw"])
          win_bw = config["win_bw"].as<double>();
        if (!std::isfinite(win_bw) || win_bw <= 0.0)
          throw std::runtime_error("win_bw must be finite and > 0");
        if (config["win_channels"])
          win_channels = config["win_channels"].as<int>();
        if (win_channels <= 0)
          throw std::runtime_error("win_channels must be > 0");
        // Derive the FFT length from the requested window.
        const double requested_nfft =
            static_cast<double>(sampling_rate) / win_bw * win_channels;
        if (!std::isfinite(requested_nfft) || requested_nfft < 1.0 ||
            requested_nfft > static_cast<double>(Max_nfft)) {
          throw std::runtime_error("Calculated FFT length is out of range");
        }
        total_nfft = static_cast<int>(std::llround(requested_nfft));
      } else if (!baseband) {
        // Keep the legacy header geometry and 16-frame transfer batch.
        total_nfft = 65536;
        win_channels = total_nfft;
        win_bw = sampling_rate;
      }

      if (!baseband) {
        if (config["Storage_node_ip"] && config["Storage_node_ip"].IsScalar()) {
          Storage_node_ip = config["Storage_node_ip"].as<std::string>();
        } else {
          Storage_node_ip = "127.0.0.1"; // Default value
        }
        if (config["integration_t"])
          integration_t = config["integration_t"].as<double>();
        (void)integration_window_ns(); // Validate before creating windows/senders.
        if (config["cal_mode"])
          cal_mode = config["cal_mode"].as<bool>();
        if (cal_mode && config["noise_source"]) {
          const auto &ns = config["noise_source"];

          if (ns["period_ms"])
            noise_source.period_ms = ns["period_ms"].as<double>();

          if (ns["duty_cycle"])
            noise_source.duty_cycle = ns["duty_cycle"].as<double>();

          if (ns["transition_blank_ms"])
            noise_source.transition_blank_ms =
                ns["transition_blank_ms"].as<double>();
        }

        if (cal_mode)
          noise_source.validate();
      }

      uint64_t disk_streams[2]{};
      int subband_id = 0;
      for (const auto &sbNode : slots) {
        SubbandConfig *sb = new SubbandConfig();
        sb->subband_id = subband_id++;
        sb->enable = sbNode["enable"].as<bool>();
        std::string beam_name;
        if (!sbNode["beam"]) {
          throw std::runtime_error(
              "Every subband entry must specify beam A or B");
        } else if (!sbNode["beam"].IsScalar()) {
          throw std::runtime_error("Subband beam must be a scalar A or B");
        } else {
          beam_name = sbNode["beam"].as<std::string>();
          if (beam_name == "A") {
            sb->beam = BeamId::A;
          } else if (beam_name == "B") {
            sb->beam = BeamId::B;
          } else {
            throw std::runtime_error("Subband beam must be A or B");
          }
        }
        if (!sb->enable) {
          subbands.push_back(sb);
          continue;
        }
        // The Recorder uses beam_id to distinguish slots sharing a subband ID.
        if (sb->subband_id % 2 == 1 && subbands.back()->enable &&
            subbands.back()->beam == sb->beam) {
          sb->beam = sb->beam == BeamId::A ? BeamId::B : BeamId::A;
          const std::string configured_beam = beam_name;
          beam_name = sb->beam == BeamId::A ? "A" : "B";
          logger_->warn("Input slot {}: configured beam {} is shared by both enabled slots; using {} as the output label",
                        sb->subband_id, configured_beam, beam_name);
        }
        sb->start_freq = sbNode["start_freq"].as<double>();
        sb->end_freq = sbNode["end_freq"].as<double>();
        if (!std::isfinite(sb->start_freq) ||
            !std::isfinite(sb->end_freq) ||
            sb->end_freq <= sb->start_freq) {
          throw std::runtime_error("Invalid subband frequency range");
        }
        const double subband_bw = sb->end_freq - sb->start_freq;
        if (std::abs(subband_bw - sampling_rate) > 0.5) {
          throw std::runtime_error(
              "Subband bandwidth must equal the 256 MHz sampling rate");
        }

        if (baseband) {
          disk_streams[sb->subband_id / 4] += 2;
          subbands.push_back(sb);
          continue;
        }
        sb->gpu_id = sbNode["gpu_id"].as<int>();
        sb->port = sbNode["port"].as<int>();
        if (sb->port <= 0 || sb->port > 65535)
          throw std::runtime_error(
              "Subband result destination port must be between 1 and 65535");

        const auto windows = spectral ? sbNode["windows"] : YAML::Node{};
        if (spectral && (!windows || !windows.IsSequence() ||
                         windows.size() == 0 || windows.size() > 4))
          throw std::runtime_error(
              "Each enabled spectral subband requires between 1 and 4 windows");
        const size_t window_count = spectral ? windows.size() : 1;
        for (size_t win_id = 0; win_id < window_count; ++win_id) {
          WindowConfig *w = new WindowConfig();
          w->port = sb->port;
          w->center_freq = spectral ? windows[win_id]["center_freq"].as<double>()
                                    : sb->start_freq + sampling_rate / 2.0;
          if (!std::isfinite(w->center_freq))
            throw std::runtime_error("Window center frequency must be finite");

          const double requested_start_freq =
              w->center_freq - win_bw / 2.0;
          const double requested_end_freq =
              w->center_freq + win_bw / 2.0;

          if (spectral && requested_start_freq < sb->start_freq) {
            throw std::runtime_error("Window start fre < subband start fre!");
          }
          if (spectral && requested_end_freq > sb->end_freq) {
            throw std::runtime_error("Window end freq > subband end freq!");
          }

          const double channel_bw_hz =
              static_cast<double>(sampling_rate) / total_nfft;
          // The rounded FFT length can make the actual bandwidth differ from
          // win_bw. Align the midpoint of [start, end) on the actual FFT grid.
          const long long start_idx = std::llround(
              (w->center_freq - sb->start_freq) / channel_bw_hz -
              0.5 * win_channels);
          if (start_idx < 0 ||
              static_cast<unsigned long long>(start_idx) +
                      static_cast<unsigned long long>(win_channels) >
                  static_cast<unsigned long long>(total_nfft)) {
            throw std::runtime_error(
                "FFT-bin-aligned window exceeds subband bounds");
          }

          w->start_idx = static_cast<size_t>(start_idx);
          w->start_freq =
              sb->start_freq + w->start_idx * channel_bw_hz;
          w->BW = win_channels * channel_bw_hz;
          w->end_freq = w->start_freq + w->BW;
          w->sender.init(Storage_node_ip, w->port,
                         static_cast<uint16_t>(ServerID));
          w->header.exposure = 0; // Filled from the published per-state block count.
          w->header.obs_id = Observation_numeric_id;
          w->header.channel_bw_hz = channel_bw_hz;
          w->header.subband_start_freq = sb->start_freq;
          w->header.subband_end_freq = sb->end_freq;
          w->header.beam_id = static_cast<uint8_t>(sb->beam);
          // Every adjacent A/B pair represents one physical frequency
          // subband. beam_id distinguishes the two beams, while the global
          // subband ID spans 0-31 across GPU0-GPU7.
          w->header.subband_id =
              ServerID * 4 + sb->subband_id / 2;
          w->header.start_freq_hz = w->start_freq;
          w->header.n_channels = win_channels;
          w->header.stokes = 4;
          w->header.cal_mode = cal_mode ? 1 : 0;
          w->header.window_id = win_id;
          logger_->debug(
              "subband config {} -> global {} beam {} window {}: "
              "requested center {:.9f} MHz, center offset {:+.6f} Hz, "
              "output [{:.9f}, {:.9f}) MHz, channel width {:.9f} Hz, "
              "destination {}:{}",
              sb->subband_id, w->header.subband_id, beam_name,
              w->header.window_id, w->center_freq / 1e6,
              (w->start_freq - w->center_freq) + 0.5 * w->BW,
              w->start_freq / 1e6, w->end_freq / 1e6, channel_bw_hz,
              Storage_node_ip, w->port);
          sb->windows.push_back(w);
        }

        subbands.push_back(sb);
      }

      // DPDK indexes the fixed hardware slots. Unlisted trailing slots are
      // disabled so shorter configurations retain the original port mapping.
      while (subbands.size() < slot_count) {
        auto *slot = new SubbandConfig{};
        slot->subband_id = subbands.size();
        slot->enable = false;
        subbands.push_back(slot);
      }

      if (baseband) {
        const std::string observation_directory =
            Observation_ID.empty() ? automatic_observation_directory_id()
                                   : Observation_ID;
        if (Observation_ID.empty())
          logger_->warn("Manual baseband observation directory: {}",
                        observation_directory);

        const uint64_t frame_bytes = VDIF::HEADER_SIZE + sizeof(Packet) * Baseband_bits / 8;
        for (int i = 0; i < 2; ++i) {
          if (!disk_streams[i]) continue;
          const std::string key = "Baseband_Folder" + std::to_string(i);
          if (!config[key] || !config[key].IsScalar() || config[key].as<std::string>().empty())
            throw std::runtime_error("Configuration is missing " + key);
          baseband_disks[i].prepare(config[key].as<std::string>(),
              disk_streams[i] * VDIF::FRAMES_PER_SECOND * frame_bytes);
        }
        baseband_disks[0].account_for_shared_space(baseband_disks[1]);
        for (auto &disk : baseband_disks) disk.check(true);
        for (auto &disk : baseband_disks) disk.create_scan(observation_directory);
      }
    } catch (const std::exception &e) {
      logger_->error("Configuration parsing failed: {}", e.what());
      return false;
    }
    return checkConfig();
  }
  bool checkConfig() const {
    if (observation_mode == ObservationMode::BASEBAND)
      return true;
    bool ok = true;

    if (win_channels <= 0) {
      logger_->error(" win_channels must be > 0");
      ok = false;
    }
    if (total_nfft % 4096 != 0) {
      logger_->error(" win_channels* 256e6/bw must be a multiple of 4096 "
                     "(current value: {}",
                     total_nfft);
      ok = false;
    }
    if (total_nfft < 65536) {
      logger_->error(" win_channels* 256e6/bw must >= 65536 {}", win_channels);
      ok = false;
    }
    return ok;
  }

private:
  GlobalConfig() {}
  ~GlobalConfig() = default;
};
