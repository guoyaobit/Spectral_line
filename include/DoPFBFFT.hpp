#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cuda_runtime.h>
#include <cufft.h>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>
#include <atomic>
#include <cmath>
#include <thread>
#include <Globalcfg.hpp>
#include <LocalSdfitsWriter.hpp>
#include <timing.hpp>
#include <cuda_fp16.h>
#include <string>

#define CUDA_CHECK(call)                                                                                                                                       \
  do {                                                                                                                                                         \
    cudaError_t _e = (call);                                                                                                                                   \
    if (_e != cudaSuccess) {                                                                                                                                   \
      std::cerr << "CUDA error " << cudaGetErrorString(_e) << " at " << __FILE__ << ":" << __LINE__ << std::endl;                                              \
      throw std::runtime_error(cudaGetErrorString(_e));                                                                                                        \
    }                                                                                                                                                          \
  } while (0)

#define CUFFT_CHECK(call)                                                                                                                                      \
  do {                                                                                                                                                         \
    cufftResult _r = (call);                                                                                                                                   \
    if (_r != CUFFT_SUCCESS) {                                                                                                                                 \
      std::cerr << "cuFFT error " << _r << " at " << __FILE__ << ":" << __LINE__ << std::endl;                                                                 \
      throw std::runtime_error("cuFFT error");                                                                                                                 \
    }                                                                                                                                                          \
  } while (0)

// each VDIF packet bytes and samples
static constexpr size_t PKT_DATA_BYTES = 8192;
static constexpr size_t SAMPLES_PER_PACKET = PKT_DATA_BYTES / 2; // 4096 complex samples (int8 Re/Im)
// complex float type (cuFFT uses cufftComplex)
using complexf = cufftComplex;
extern "C" __global__ void stokes_IQUV_accumulate(complexf *__restrict__ A, //
                                                  complexf *__restrict__ B, //
                                                  size_t N,                 // m_Nfft
                                                  float4 *pf4SumStokes) {
  size_t idx = blockIdx.x * blockDim.x + threadIdx.x;
  if (idx >= N) return;
  // Read the unshifted FFT directly, preserving the existing output order.
  const size_t fft_idx = idx < N / 2 ? idx + N / 2 : idx - N / 2;
  cuFloatComplex x = A[fft_idx];
  cuFloatComplex y = B[fft_idx];

  float x_re = x.x;
  float x_im = x.y;
  float y_re = y.x;
  float y_im = y.y;

  // Compute polarization powers with fused multiply-add.
  float xx = fmaf(x_re, x_re, x_im * x_im);
  float yy = fmaf(y_re, y_re, y_im * y_im);

  float x_rey_im = x_re * y_im;
  float x_imy_re = x_im * y_re;
  // Each CUDA thread owns exactly one frequency bin, and launches using this
  // accumulator are serialized on sD2H. There are no concurrent writers to
  // this element, so atomics only add unnecessary GPU serialization.
  pf4SumStokes[idx].x += xx;
  pf4SumStokes[idx].y += yy;
  pf4SumStokes[idx].z += x_rey_im;
  pf4SumStokes[idx].w += x_imy_re;
}

extern "C" __global__ void kernel_pfb_sum(const complexf *__restrict__ ring, // Ring buffer [W = num_taps*m_Nfft]
                                          const float *__restrict__ taps,    // Real filter coefficients [num_taps*m_Nfft]
                                          complexf *__restrict__ output,     // PFB output [m_Nfft]
                                          size_t m_Nfft, size_t num_taps,
                                          size_t head // Current write position
) {
  size_t p = blockIdx.x * blockDim.x + threadIdx.x;
  cuFloatComplex acc = make_cuFloatComplex(0.0f, 0.0f);
  if (p >= m_Nfft) return;
  
  size_t W = num_taps * m_Nfft;
  #pragma unroll
  for (size_t t = 0; t < num_taps; ++t) {
    size_t idx = head + t * m_Nfft + p;
    if (idx >= W) idx -= W; // Avoid modulo in the inner loop.
    complexf vin = ring[idx];
    float ht = taps[t * m_Nfft + p];
    acc.x = fmaf(vin.x, ht, acc.x);
    acc.y = fmaf(vin.y, ht, acc.y);
  }

  output[p] = acc;
}
constexpr float scale = 1.0f / 127.0f;
extern "C" __global__ void uint8_offsetIQ_to_ring(const uint8_t *__restrict__ src, // Offset-binary I/Q
                                                  complexf *__restrict__ gpuRing,  // Device ring buffer
                                                  size_t N,    // Complex sample count
                                                  size_t head, // Host-provided write position
                                                  size_t W     // Ring capacity in complex samples
) {
  size_t idx = blockIdx.x * blockDim.x + threadIdx.x;
  if (idx >= N) return;

  const uchar2 *iq = reinterpret_cast<const uchar2 *>(src);
  uchar2 s = iq[idx];
  float re = __int2float_rn((int)s.y - 128) * scale;
  float im = __int2float_rn((int)s.x - 128) * scale;
  // Store the converted sample in the ring.
  size_t ring_idx = (head + idx) % W;
  gpuRing[ring_idx] = make_float2(re, im);
}
// One block per VDIF frame. Each thread sums 16 complex sample pairs.
// Even four -128 components give at most 2^28 counts per frame.
using PowerSum = unsigned long long;
extern "C" __global__ void continuum_power_accumulate(
    const uchar2 *x, const uchar2 *y, unsigned valid, unsigned on,
    PowerSum *totals) {
  const unsigned frame = blockIdx.x;
  const unsigned bit = 1u << frame;
  if (!(valid & bit)) return;
  const unsigned tid = threadIdx.x;
  unsigned sum = 0;
  for (unsigned i = tid; i < SAMPLES_PER_PACKET; i += blockDim.x) {
    const unsigned j = frame * SAMPLES_PER_PACKET + i;
    const uchar2 a = x[j], b = y[j];
    const int xi = int(a.x) - 128, xq = int(a.y) - 128;
    const int yi = int(b.x) - 128, yq = int(b.y) - 128;
    sum += xi * xi + xq * xq + yi * yi + yq * yq;
  }
  __shared__ unsigned partial[256];
  partial[tid] = sum;
  __syncthreads();
  for (unsigned stride = 128; stride; stride >>= 1) {
    if (tid < stride) partial[tid] += partial[tid + stride];
    __syncthreads();
  }
  if (!tid) atomicAdd(totals + ((on & bit) != 0), PowerSum(partial[0]));
}

enum class NoiseState : uint8_t { OFF = 0, ON = 1, BLANK = 2 };

inline bool uniform_noise_inputs(const std::vector<uint8_t> &a,
                                 const std::vector<uint8_t> &b, size_t count) {
  if (count == 0 || a.size() < count || b.size() < count || a[0] > 1)
    return false;
  for (size_t i = 0; i < count; ++i)
    if (a[i] != a[0] || b[i] != a[0]) return false;
  return true;
}

struct HostRingSlot {
  float4 *data = nullptr;
  PowerSum raw_power = 0;
  float sumPower = 0.0f;
  cudaEvent_t event = nullptr;
  std::atomic<bool> used{false};
  uint64_t first_timestamp_ns = 0;
  uint64_t first_packet_id = 0;
  float exposure = 0;
  NoiseState noise_state = NoiseState::OFF;
  uint32_t cycle_id = 0;
};

// ---------------------- Class ----------------------
class GpuPfbFft {
public:
  GpuPfbFft(int subband_id, const float *taps_host) : m_subband_id(subband_id) {
    auto &cfg = GlobalConfig::getInstance();
    m_config = cfg.subbands[m_subband_id];

    m_Nfft = cfg.total_nfft;
    m_queueA = &cfg.streams[m_subband_id * 2].queue;
    m_queueB = &cfg.streams[m_subband_id * 2 + 1].queue;

    // H2D streams
    CUDA_CHECK(cudaStreamCreateWithFlags(&sH2DA, cudaStreamNonBlocking));
    CUDA_CHECK(cudaStreamCreateWithFlags(&sH2DB, cudaStreamNonBlocking));

    // Stokes accumulation and device-to-host stream.
    CUDA_CHECK(cudaStreamCreateWithFlags(&sD2H, cudaStreamNonBlocking));

    // Raw inputs and FFT outputs alternate between two pipeline slots.
    for (size_t i = 0; i < PIPELINE_SLOTS; ++i) {
      CUDA_CHECK(cudaMalloc((void **)&m_rawA[i], m_Nfft * 2));
      CUDA_CHECK(cudaMalloc((void **)&m_rawB[i], m_Nfft * 2));
    }

    const bool spectral = cfg.observation_mode == ObservationMode::SPECTRAL;
    if (spectral) {
      CUDA_CHECK(cudaStreamCreateWithFlags(&sPFBA, cudaStreamNonBlocking));
      CUDA_CHECK(cudaStreamCreateWithFlags(&sPFBB, cudaStreamNonBlocking));
      size_t device_input_bytes = m_Nfft*m_num_taps * sizeof(complexf); // after conversion int8->float complex
      m_pfb_ringsize = m_Nfft * m_num_taps;

      CUDA_CHECK(cudaMalloc((void **)&m_d_inputA, device_input_bytes)); // size num_taps*m_Nfft complexf
      CUDA_CHECK(cudaMemset(m_d_inputA, 0, device_input_bytes));
      CUDA_CHECK(cudaMalloc((void **)&m_d_inputB, device_input_bytes)); // size num_taps*m_Nfft complexf
      CUDA_CHECK(cudaMemset(m_d_inputB, 0, device_input_bytes));
      //  PFB result
      size_t device_pfbed_bytes = m_Nfft * sizeof(complexf);
      CUDA_CHECK(cudaMalloc((void **)&m_d_pfbedA, device_pfbed_bytes)); // m_Nfft complexf
      CUDA_CHECK(cudaMemset(m_d_pfbedA, 0, device_pfbed_bytes));

      CUDA_CHECK(cudaMalloc((void **)&m_d_pfbedB, device_pfbed_bytes)); // m_Nfft complexf
      CUDA_CHECK(cudaMemset(m_d_pfbedB, 0, device_pfbed_bytes));

      // fft result
      for (size_t i = 0; i < PIPELINE_SLOTS; ++i) {
        CUDA_CHECK(cudaMalloc((void **)&m_ffted_bufsA[i], device_pfbed_bytes));
        CUDA_CHECK(cudaMalloc((void **)&m_ffted_bufsB[i], device_pfbed_bytes));
      }

      // stokes accumulate result
      CUDA_CHECK(cudaMalloc((void **)&m_acc_stokes_ON, m_Nfft * sizeof(float4)));
      CUDA_CHECK(cudaMalloc((void **)&m_acc_stokes_OFF, m_Nfft * sizeof(float4)));
      CUDA_CHECK(cudaMemset(m_acc_stokes_ON, 0, m_Nfft * sizeof(float4)));
      CUDA_CHECK(cudaMemset(m_acc_stokes_OFF, 0, m_Nfft * sizeof(float4)));

      // pfb filters
      size_t taps_bytes = m_Nfft * m_num_taps * sizeof(float);
      CUDA_CHECK(cudaMalloc((void **)&m_filters, taps_bytes));
      CUDA_CHECK(cudaMemcpy(m_filters, taps_host, taps_bytes, cudaMemcpyHostToDevice));

      // create cuFFT plan for m_Nfft complex->complex
      CUFFT_CHECK(cufftPlan1d(&m_planA, static_cast<int>(m_Nfft), CUFFT_C2C, 1));
      CUFFT_CHECK(cufftSetStream(m_planA, sPFBA));
      CUFFT_CHECK(cufftPlan1d(&m_planB, static_cast<int>(m_Nfft), CUFFT_C2C, 1));
      CUFFT_CHECK(cufftSetStream(m_planB, sPFBB));
    } else {
      if (cfg.batchsize() > 32)
        throw std::runtime_error("Continuum frame mask exceeds 32 bits");
      CUDA_CHECK(cudaMalloc((void **)&d_power, 2 * sizeof(PowerSum)));
      CUDA_CHECK(cudaMemsetAsync(d_power, 0, 2 * sizeof(PowerSum), sD2H));
    }
    // events for stream sync
    for (size_t i = 0; i < PIPELINE_SLOTS; ++i) {
      CUDA_CHECK(cudaEventCreateWithFlags(&evtH2DA_done[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtH2DB_done[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtRawA_consumed[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtRawB_consumed[i], cudaEventDisableTiming));
      if (!spectral) continue;
      CUDA_CHECK(cudaEventCreateWithFlags(&evtPFBA_done[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtPFBB_done[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtAccum_done[i], cudaEventDisableTiming));
    }

    m_block_ns = spectral ? std::llround(cfg.fft_period() * 1e9) : FRAME_NS;
    m_window_ns = cfg.integration_window_ns();
    // result on host ring buffer
    SLOT_SIZE = m_Nfft * sizeof(float4);
    for (auto &slot : m_hring) {
      if (spectral) {
        CUDA_CHECK(cudaMallocHost(reinterpret_cast<void **>(&slot.data), SLOT_SIZE));
        memset(slot.data, 0, SLOT_SIZE);
      }
      CUDA_CHECK(cudaEventCreateWithFlags(&slot.event, cudaEventBlockingSync));
    }
    sender_thread_ = std::thread(&GpuPfbFft::send_data, this);
  }
  void send_data() {
    int idx = 0;

    auto &cfg = GlobalConfig::getInstance();
    int channels = cfg.win_channels;

    // ZeroMQ sockets are thread-affine. Create and connect every window's
    // PUSH socket on the same GPU worker thread that performs later sends.
    // Linux routing selects the TCP output interface.
    for (auto *window : m_config->windows) {
      if (!window->sender.prepare()) {
        cfg.logger_->error(
            "Failed to initialize ZeroMQ sender {}: {}",
            window->sender.endpoint(), window->sender.last_failure());
      }
    }

    // zmq_connect() is asynchronous. All sockets above start connecting in
    // parallel; then this worker spends at most one shared 100 ms grace
    // period waiting for them. If Writer is offline, processing still starts
    // after the deadline and ZeroMQ continues reconnecting in the background.
    const auto connection_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    for (auto *window : m_config->windows) {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          connection_deadline - std::chrono::steady_clock::now());
      const long wait_ms =
          static_cast<long>(std::max<int64_t>(0, remaining.count()));
      window->sender.wait_until_writable(wait_ms);
    }

    const auto log_connection_events = [&cfg, this]() {
      for (auto *window : m_config->windows) {
        for (const auto event : window->sender.take_connection_events()) {
          if (event == SpectrumSender::ConnectionEvent::CONNECTED)
            cfg.logger_->info("ZeroMQ connected: {}",
                              window->sender.endpoint());
          else
            cfg.logger_->warn("ZeroMQ disconnected: {}",
                              window->sender.endpoint());
        }
      }
    };

    while (1) {
      log_connection_events();
      auto &slot = m_hring[idx];
      // Acquire producer completion before checking the last published slot.
      const bool done = producer_done_.load(std::memory_order_acquire);
      if (!slot.used.load(std::memory_order_acquire)) {
        if (done) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }

      {
        if (cfg.Debug_mode) {
          if(cfg.observation_mode == ObservationMode::SPECTRAL){
            float max = 0;
            int max_freq = 0;
            for (size_t i = 0; i < m_Nfft; i++) {
              if (slot.data[i].x > max) {
                max = m_hring[idx].data[i].x;
                max_freq = i;
              }
            }
            printf("%.2f Mhz+(%d)+%f Mhz\n", m_config->start_freq * 1e-6, max_freq, (float)max_freq * 256 / (float)m_Nfft);
          }
          if(cfg.observation_mode == ObservationMode::CONTINUUM) {
            printf("Subband %d Continuum sumPower: %f\n", m_subband_id, slot.sumPower);
          }
        }

        const uint64_t pfb_delay_ns = cfg.observation_mode == ObservationMode::SPECTRAL
            ? pfb_group_delay_ns(m_num_taps, m_Nfft, cfg.sampling_rate) : 0;
        const uint64_t integration_center_ns = slot.first_timestamp_ns + m_window_ns / 2;
        const uint64_t compensated_center_ns =
            compensate_delay_ns(integration_center_ns, pfb_delay_ns);
        if(cfg.observation_mode == ObservationMode::SPECTRAL) {
          for (size_t i = 0; i < m_config->windows.size(); i++) {
            size_t start_idx = m_config->windows[i]->start_idx;
            m_config->windows[i]->header.exposure = slot.exposure;
            m_config->windows[i]->header.timestamp_ns =
                compensated_center_ns;
            m_config->windows[i]->header.integration_start_ns =
                compensate_delay_ns(slot.first_timestamp_ns, pfb_delay_ns);
            m_config->windows[i]->header.noise_state = static_cast<uint32_t>(slot.noise_state);
            if (!LocalSdfitsWriter::instance().enqueue(
                    m_config->windows[i]->header, &slot.data[start_idx],
                    channels * sizeof(float4))) {
              cfg.logger_->error(
                  "Dropped local SDFITS row: subband={}, window={}, "
                  "first input (seconds {}, frame {}) (queue full or invalid payload)",
                  m_config->windows[i]->header.subband_id,
                  m_config->windows[i]->header.window_id,
                  slot.first_packet_id / VDIF::FRAMES_PER_SECOND,
                  slot.first_packet_id % VDIF::FRAMES_PER_SECOND);
            }
            if (!m_config->windows[i]->sender.send_spectrum(
                    m_config->windows[i]->header, &slot.data[start_idx],
                    channels * sizeof(float4))) {
              ++m_result_send_failures;
            }
            ++m_config->windows[i]->header.integration_id;
          }
      }
      if( cfg.observation_mode == ObservationMode::CONTINUUM) {
            m_config->windows[0]->header.exposure = slot.exposure;
            m_config->windows[0]->header.timestamp_ns =
                compensated_center_ns;
            m_config->windows[0]->header.integration_start_ns =
                compensate_delay_ns(slot.first_timestamp_ns, pfb_delay_ns);
            m_config->windows[0]->header.noise_state = static_cast<uint32_t>(slot.noise_state);
            if (!m_config->windows[0]->sender.send_spectrum(
                    m_config->windows[0]->header, &slot.sumPower,
                    sizeof(float))) {
              ++m_result_send_failures;
            }
            ++m_config->windows[0]->header.integration_id;
      }
        slot.used.store(false, std::memory_order_release);
        idx = (idx + 1) % NUM_SLOTS;
      }
    }
    for (auto *window : m_config->windows) window->sender.close();
    if (m_result_send_failures)
      cfg.logger_->warn("Subband {}: {} result sends failed", m_subband_id,
                        m_result_send_failures);
  }
  ~GpuPfbFft() {
    // No more host slots follow.
    producer_done_.store(true, std::memory_order_release);
    sender_thread_.join();
    const auto error = cudaStreamSynchronize(sD2H);
    if (error != cudaSuccess)
      GlobalConfig::getInstance().logger_->error("Subband {} shutdown: {}",
                                                 m_subband_id, cudaGetErrorString(error));
    if (d_power) {
      cudaFree(d_power);
      for (size_t i = 0; i < PIPELINE_SLOTS; ++i) {
        cudaFree(m_rawA[i]);
        cudaFree(m_rawB[i]);
        cudaEventDestroy(evtH2DA_done[i]);
        cudaEventDestroy(evtH2DB_done[i]);
        cudaEventDestroy(evtRawA_consumed[i]);
        cudaEventDestroy(evtRawB_consumed[i]);
      }
      for (auto &slot : m_hring) cudaEventDestroy(slot.event);
      cudaStreamDestroy(sH2DA);
      cudaStreamDestroy(sH2DB);
      cudaStreamDestroy(sD2H);
    }
  }
  void update_noise_state(NoiseState new_state)
{
    auto &cfg = GlobalConfig::getInstance();

    const uint64_t on_ns = cfg.noise_source.on_ns;


    if(new_state != m_noise_state)
    {
        /*
         * Establish the cycle reference on the first state transition.
         */
        if(m_noise_cycle_start_ns == 0)
        {
            if(new_state == NoiseState::ON)
            {
                /*
                 * The start of ON is the start of a cycle.
                 */
                m_noise_cycle_start_ns =
                    m_timestamp_ns;
            }
            else
            {
                /*
                 * Infer the cycle start from the beginning of OFF.
                 */
                m_noise_cycle_start_ns =
                    m_timestamp_ns - on_ns;
            }
        }
        else
        {
            /*
             * Correct drift only on the ON edge of the fixed cycle.
             */
            if(new_state == NoiseState::ON)
            {
                m_noise_cycle_start_ns =
                    m_timestamp_ns;
            }
        }


    }


    m_noise_state = new_state;
}
  bool is_noise_blank(uint64_t timestamp_ns)
  {
      if(m_noise_cycle_start_ns == 0)
          return false;
      auto &cfg = GlobalConfig::getInstance();

      const uint64_t period_ns = cfg.noise_source.period_ns;
      const uint64_t on_ns = cfg.noise_source.on_ns;
      const uint64_t blank_ns = cfg.noise_source.blank_ns;

      uint64_t phase =
          (timestamp_ns -
          m_noise_cycle_start_ns)
          % period_ns;

      if (cfg.observation_mode == ObservationMode::CONTINUUM) {
          // Half-open guard [edge - blank, edge + blank) at frame starts.
          const auto since = phase < on_ns ? phase : phase - on_ns;
          const auto until = phase < on_ns ? on_ns - phase : period_ns - phase;
          return since < blank_ns || until <= blank_ns;
      }

      // Distance from the OFF-to-ON transition.
      uint64_t dist_on =
          std::min(
              phase,
              period_ns - phase);

      // Distance from the ON-to-OFF transition.
      uint64_t dist_off =
          (phase >= on_ns) ?
          phase - on_ns :
          on_ns - phase;

      return std::min(dist_on, dist_off)
              <= blank_ns;
  }  
  bool accumulate_one_block() {
    auto &cfg = GlobalConfig::getInstance();
    PacketBatch *readblockA = nullptr;
    PacketBatch *readblockB = nullptr;

    if (!next_batch(m_queueA, readblockA) || !next_batch(m_queueB, readblockB))
      return false;
    bool alignment_gap = false;
    while (readblockA->batch_id != readblockB->batch_id) {
      alignment_gap = true;
      if (readblockA->batch_id < readblockB->batch_id) {
        if (!next_batch(m_queueA, readblockA)) return false;
      } else if (!next_batch(m_queueB, readblockB)) {
        return false;
      }
    }
    if (cfg.Debug_mode) {
      const auto queued = m_queueA->size_approx();
      if (queued > cfg.QUEUE_CAPACITY * 0.95) {
        ++m_input_queue_high_checks;
        if ((m_input_queue_high_checks & (m_input_queue_high_checks - 1)) == 0)
          cfg.logger_->debug("Subband {} input queue above 95%: {} batches, {} high-water checks",
                             m_subband_id, queued, m_input_queue_high_checks);
      }
    }
    // Both queues can reject the same batch. Matching polarizations alone
    // cannot detect this discontinuity in the PFB and integration history.
    if (m_next_batch_id != 0 && readblockA->batch_id != m_next_batch_id)
      alignment_gap = true;
    m_next_batch_id = readblockA->batch_id + 1;
    m_input_packet_id = readblockA->batch_id * readblockA->count;
    const bool input_valid = !alignment_gap && readblockA->header_valid &&
                             readblockB->header_valid;
    if (!input_valid || !readblockA->valid || !readblockB->valid) {
      // Offset binary 0x80 decodes to zero. Never erase the received
      // polarization or reuse a missing frame's previous pool contents.
      const auto pad_missing = [this, &cfg](PacketBatch &batch, const PacketBatch &peer) {
        if (batch.valid) return;
        for (int i = 0; i < batch.count; ++i) {
          const uint64_t id = m_input_packet_id + i;
          if (batch.pkt_id[i] == id) continue;
          memset(batch.buffer[i].payload, 0x80, sizeof(batch.buffer[i].payload));
          // A shared CAL state is known only with a matching VDIF frame.
          if (cfg.cal_mode)
            batch.noise_state[i] = peer.pkt_id[i] == id ? peer.noise_state[i] : 0xff;
        }
      };
      pad_missing(*readblockA, *readblockB);
      pad_missing(*readblockB, *readblockA);
      ++m_invalid_input_blocks;
      if ((m_invalid_input_blocks & (m_invalid_input_blocks - 1)) == 0) {
        cfg.logger_->warn(
            "Subband {} incomplete input batch: seconds {}, frame {}, "
            "A {}/{}, B {}/{}, alignment gap {}, total incomplete blocks {}",
            m_subband_id, m_input_packet_id / VDIF::FRAMES_PER_SECOND,
            m_input_packet_id % VDIF::FRAMES_PER_SECOND,
            readblockA->received_count, readblockA->count,
            readblockB->received_count, readblockB->count,
            alignment_gap, m_invalid_input_blocks);
      }
    }
    m_timestamp_ns = vdif_to_timestamp_ns(
        readblockA->hdrs[0].getReferenceEpoch(),
        readblockA->hdrs[0].getSecondsFromEpoch(),
        readblockA->hdrs[0].getFrameNumber()
    );
    if (cfg.observation_mode == ObservationMode::SPECTRAL) {
      if (cfg.cal_mode) {
        const size_t packets = static_cast<size_t>(cfg.batchsize());
        const bool uniform = input_valid &&
            uniform_noise_inputs(readblockA->noise_state, readblockB->noise_state, packets);
        if (uniform) {
          const auto state = static_cast<NoiseState>(readblockA->noise_state[0]);
          if (state != m_last_input_noise_state)
            m_noise_uniform_blocks = 0;
          m_last_input_noise_state = state;
          if (m_noise_uniform_blocks < m_num_taps) ++m_noise_uniform_blocks;
          update_noise_state(state);
        } else {
          m_noise_uniform_blocks = 0;
        }
        m_noise_output_valid = m_noise_uniform_blocks >= m_num_taps;
      }

      if (!input_valid)
        m_pfb_invalid_blocks_remaining = m_num_taps;
      m_current_pfb_output_valid = m_pfb_invalid_blocks_remaining == 0;
      if (m_pfb_invalid_blocks_remaining != 0)
        --m_pfb_invalid_blocks_remaining;
    }

    if (m_pipeline_used[m_pipeline_slot]) {
      CUDA_CHECK(cudaStreamWaitEvent(sH2DA, evtRawA_consumed[m_pipeline_slot], 0));
      CUDA_CHECK(cudaStreamWaitEvent(sH2DB, evtRawB_consumed[m_pipeline_slot], 0));
    }
    CUDA_CHECK(cudaMemcpyAsync(m_rawA[m_pipeline_slot], readblockA->buffer, m_Nfft * 2, cudaMemcpyHostToDevice, sH2DA));
    CUDA_CHECK(cudaEventRecord(evtH2DA_done[m_pipeline_slot], sH2DA));
    CUDA_CHECK(cudaMemcpyAsync(m_rawB[m_pipeline_slot], readblockB->buffer, m_Nfft * 2, cudaMemcpyHostToDevice, sH2DB));
    CUDA_CHECK(cudaEventRecord(evtH2DB_done[m_pipeline_slot], sH2DB));
    // The receive pool reserves one consumer-owned batch per stream. Finish
    // reading it before dequeuing another; only H2D is waited on, not compute.
    CUDA_CHECK(cudaEventSynchronize(evtH2DA_done[m_pipeline_slot]));
    CUDA_CHECK(cudaEventSynchronize(evtH2DB_done[m_pipeline_slot]));
    if (cfg.observation_mode == ObservationMode::CONTINUUM) {
      accumulate_continuum(*readblockA, *readblockB, cfg.cal_mode);
      // Both H2D copies completed above. Do not overwrite either GPU input
      // until the last reduction reading this slot has finished.
      CUDA_CHECK(cudaEventRecord(evtRawA_consumed[m_pipeline_slot], sD2H));
      CUDA_CHECK(cudaEventRecord(evtRawB_consumed[m_pipeline_slot], sD2H));
      m_pipeline_used[m_pipeline_slot] = true;
      m_pipeline_slot = (m_pipeline_slot + 1) % PIPELINE_SLOTS;
    }
    return true;
  }
  void submit_PFB_FFT() {
    // trans raw int8 block data to float and save to gpu ring
    int blockSize = 256;
    int gridSize = (m_Nfft + blockSize - 1) / blockSize;

    CUDA_CHECK(cudaStreamWaitEvent(sPFBA, evtH2DA_done[m_pipeline_slot], 0));
    CUDA_CHECK(cudaStreamWaitEvent(sPFBB, evtH2DB_done[m_pipeline_slot], 0));
    //int8 -> complexf input: m_rawA, m_rawB output: m_d_inputA, m_d_inputB
    // Each polarization's shared PFB history and scratch buffer are protected
    // by its compute stream: the previous PFB/FFT finishes before conversion.
    uint8_offsetIQ_to_ring<<<gridSize, blockSize, 0, sPFBA>>>(m_rawA[m_pipeline_slot], m_d_inputA, m_Nfft, m_pfb_head, m_pfb_ringsize);
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaEventRecord(evtRawA_consumed[m_pipeline_slot], sPFBA));
    uint8_offsetIQ_to_ring<<<gridSize, blockSize, 0, sPFBB>>>(m_rawB[m_pipeline_slot], m_d_inputB, m_Nfft, m_pfb_head, m_pfb_ringsize);
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaEventRecord(evtRawB_consumed[m_pipeline_slot], sPFBB));
    m_pfb_head = (m_pfb_head + m_Nfft) % m_pfb_ringsize;
    // Same-stream ordering makes conversion visible to the 4-tap PFB.
    kernel_pfb_sum<<<gridSize, blockSize, 0, sPFBA>>>(m_d_inputA, m_filters, m_d_pfbedA, m_Nfft, m_num_taps, m_pfb_head);
    CUDA_CHECK(cudaGetLastError());
    kernel_pfb_sum<<<gridSize, blockSize, 0, sPFBB>>>(m_d_inputB, m_filters, m_d_pfbedB, m_Nfft, m_num_taps, m_pfb_head);
    CUDA_CHECK(cudaGetLastError());
    // Reuse an FFT output only after the previous accumulation read it.
    if (m_pipeline_used[m_pipeline_slot]) {
      CUDA_CHECK(cudaStreamWaitEvent(sPFBA, evtAccum_done[m_pipeline_slot], 0));
      CUDA_CHECK(cudaStreamWaitEvent(sPFBB, evtAccum_done[m_pipeline_slot], 0));
    }
    CUFFT_CHECK(cufftExecC2C(m_planA, m_d_pfbedA, m_ffted_bufsA[m_pipeline_slot], CUFFT_FORWARD));
    CUDA_CHECK(cudaEventRecord(evtPFBA_done[m_pipeline_slot], sPFBA));
    CUFFT_CHECK(cufftExecC2C(m_planB, m_d_pfbedB, m_ffted_bufsB[m_pipeline_slot], CUFFT_FORWARD));
    CUDA_CHECK(cudaEventRecord(evtPFBB_done[m_pipeline_slot], sPFBB));
  }

  // Single GPU producer: a used slot belongs to the sender until it releases it.
  // Drop the new integration without touching that slot or advancing m_hhead.
  bool discard_if_result_ring_full(bool noise_on) {
    if (!m_hring[m_hhead].used.load(std::memory_order_acquire))
      return false;
    auto &cfg = GlobalConfig::getInstance();
    ++m_result_ring_drops;
    if ((m_result_ring_drops & (m_result_ring_drops - 1)) == 0)
      cfg.logger_->warn(
          "Result ring full: subband {} GPU {} (noise={}), last input block "
          "(seconds {}, frame {}), {} integrations dropped",
          m_subband_id, m_config->gpu_id, noise_on ? "ON" : "OFF",
          m_input_packet_id / VDIF::FRAMES_PER_SECOND,
          m_input_packet_id % VDIF::FRAMES_PER_SECOND,
          m_result_ring_drops);
    if (cfg.observation_mode == ObservationMode::SPECTRAL) {
      CUDA_CHECK(cudaMemsetAsync(noise_on ? m_acc_stokes_ON : m_acc_stokes_OFF,
                                0, m_Nfft * sizeof(float4), sD2H));
    } else {
      CUDA_CHECK(cudaMemsetAsync(d_power + noise_on, 0, sizeof(PowerSum), sD2H));
    }
    return true;
  }

  void StokesAcc() {
    accumulate_current_fft();
    // Record completion on every path, including invalid/blank/full-ring
    // returns, before this slot can be reused two blocks later.
    CUDA_CHECK(cudaEventRecord(evtAccum_done[m_pipeline_slot], sD2H));
    m_pipeline_used[m_pipeline_slot] = true;
    m_pipeline_slot = (m_pipeline_slot + 1) % PIPELINE_SLOTS;
  }

private:
  void publish_state(bool on) {
    auto &count = m_counts[on];
    if (!count) return;
    const float exposure = static_cast<float>(count * m_block_ns / 1e9);
    count = 0;
    if (discard_if_result_ring_full(on)) return;

    auto &slot = m_hring[m_hhead];
    slot.first_timestamp_ns = m_window_start_ns;
    slot.first_packet_id = m_first_packet[on];
    slot.exposure = exposure;
    slot.noise_state = on ? NoiseState::ON : NoiseState::OFF;
    const bool spectral = GlobalConfig::getInstance().observation_mode == ObservationMode::SPECTRAL;
    if (spectral) {
      auto *acc = on ? m_acc_stokes_ON : m_acc_stokes_OFF;
      CUDA_CHECK(cudaMemcpyAsync(slot.data, acc, SLOT_SIZE, cudaMemcpyDeviceToHost, sD2H));
      CUDA_CHECK(cudaMemsetAsync(acc, 0, SLOT_SIZE, sD2H));
    } else {
      CUDA_CHECK(cudaMemcpyAsync(&slot.raw_power, d_power + on, sizeof(PowerSum),
                                 cudaMemcpyDeviceToHost, sD2H));
      CUDA_CHECK(cudaMemsetAsync(d_power + on, 0, sizeof(PowerSum), sD2H));
    }
    CUDA_CHECK(cudaEventRecord(slot.event, sD2H));
    CUDA_CHECK(cudaEventSynchronize(slot.event));
    if (!spectral) {
      slot.sumPower = static_cast<float>(slot.raw_power);
    }
    slot.used.store(true, std::memory_order_release);
    m_hhead = (m_hhead + 1) % NUM_SLOTS;
  }

  void finish_window() {
    publish_state(true);
    publish_state(false);
  }

  static constexpr uint64_t FRAME_NS = 1000000000ULL / VDIF::FRAMES_PER_SECOND;

  void accumulate_continuum(const PacketBatch &a, const PacketBatch &b, bool cal) {
    if (!a.header_valid || !b.header_valid) return;
    unsigned valid = 0, on = 0;
    const auto flush = [&]() {
      if (!valid) return;
      continuum_power_accumulate<<<a.count, 256, 0, sD2H>>>(
          reinterpret_cast<const uchar2 *>(m_rawA[m_pipeline_slot]),
          reinterpret_cast<const uchar2 *>(m_rawB[m_pipeline_slot]), valid, on, d_power);
      CUDA_CHECK(cudaGetLastError());
      valid = on = 0;
    };
    const uint64_t base = m_timestamp_ns;
    for (int i = 0; i < a.count; ++i) {
      const uint64_t id = m_input_packet_id + i;
      m_timestamp_ns = base + i * FRAME_NS;
      const uint64_t phase = (id * FRAME_NS) % m_window_ns;
      const uint64_t start = m_timestamp_ns - phase;
      bool usable = a.pkt_id[i] == id && b.pkt_id[i] == id;
      if (cal && usable) {
        const auto state = a.noise_state[i];
        usable = state <= 1 && state == b.noise_state[i];
        if (usable) {
          update_noise_state(static_cast<NoiseState>(state));
          usable = !is_noise_blank(m_timestamp_ns);
        }
      }
      if (!m_started) {
        if (phase >= FRAME_NS) continue;
        m_started = true;
        m_window_start_ns = start;
      }
      if (start < m_window_start_ns) continue;
      if (start > m_window_start_ns) {
        flush();
        finish_window();
        m_window_start_ns = start;
      }
      if (usable) {
        const bool is_on = cal && m_noise_state == NoiseState::ON;
        if (m_counts[is_on]++ == 0) m_first_packet[is_on] = id;
        valid |= 1u << i;
        if (is_on) on |= 1u << i;
      }
      if (phase + FRAME_NS >= m_window_ns) {
        flush();
        finish_window();
        m_window_start_ns += m_window_ns;
      }
    }
    flush();
  }

  void accumulate_current_fft() {
    auto &cfg = GlobalConfig::getInstance();
    CUDA_CHECK(cudaStreamWaitEvent(sD2H, evtPFBA_done[m_pipeline_slot], 0));
    CUDA_CHECK(cudaStreamWaitEvent(sD2H, evtPFBB_done[m_pipeline_slot], 0));

    // Assign whole FFTs by their VDIF start. Never round the window period
    // to a block count: e.g. four 1 s windows contain 15625 blocks.
    const uint64_t elapsed = m_input_packet_id * (1000000000ULL / VDIF::FRAMES_PER_SECOND);
    const uint64_t phase = elapsed % m_window_ns;
    const uint64_t start = m_timestamp_ns - phase;
    if (!m_started) {
      if (!m_current_pfb_output_valid || phase >= m_block_ns) return;
      m_started = true;
      m_window_start_ns = start;
    }
    if (start < m_window_start_ns) return;
    if (start > m_window_start_ns) {
      // A queue gap can skip the closing block, even across several windows.
      finish_window();
      m_window_start_ns = start;
    }

    if (m_current_pfb_output_valid &&
        (!cfg.cal_mode || (m_noise_output_valid && !is_noise_blank(m_timestamp_ns)))) {
      const bool on = cfg.cal_mode && m_noise_state == NoiseState::ON;
      if (m_counts[on]++ == 0) m_first_packet[on] = m_input_packet_id;
      constexpr int threads = 256;
      const int grid = (m_Nfft + threads - 1) / threads;
      auto *a = m_ffted_bufsA[m_pipeline_slot];
      auto *b = m_ffted_bufsB[m_pipeline_slot];
      stokes_IQUV_accumulate<<<grid, threads, 0, sD2H>>>(
          a, b, m_Nfft, on ? m_acc_stokes_ON : m_acc_stokes_OFF);
      CUDA_CHECK(cudaGetLastError());
    }
    // Close even if the last block was blanked or invalid.
    if (phase + m_block_ns >= m_window_ns) {
      finish_window();
      m_window_start_ns += m_window_ns;
    }
  }

private:
  std::thread sender_thread_;
  std::atomic<bool> producer_done_{false};
  moodycamel::BlockingReaderWriterCircularBuffer<PacketBatch *> *m_queueA;
  moodycamel::BlockingReaderWriterCircularBuffer<PacketBatch *> *m_queueB;
  int m_subband_id;
  size_t m_Nfft = 0;// FFT size
  size_t m_num_taps = 4;// PFB taps

  // device buffers
  static constexpr size_t PIPELINE_SLOTS = 2;
  size_t m_pipeline_slot = 0;
  std::array<bool, PIPELINE_SLOTS> m_pipeline_used{};
  std::array<uint8_t *, PIPELINE_SLOTS> m_rawA{};
  std::array<uint8_t *, PIPELINE_SLOTS> m_rawB{};
  // input
  complexf *m_d_inputA = nullptr; // num_taps*m_Nfft complexf (after int8->float conversion)
  complexf *m_d_inputB = nullptr;
  size_t m_pfb_ringsize = 0;
  size_t m_pfb_head = 0; // head points to the oldest sample of current PFB window
  // PFB
  float *m_filters = nullptr;     // num_taps*m_Nfft complexf, point to pbf window coefficients
  complexf *m_d_pfbedA = nullptr; // Shared PFB scratch; FFT output is double-buffered.
  complexf *m_d_pfbedB = nullptr;

  // sum power for continuum
  PowerSum *d_power = nullptr;
  // cuFFT plan
  cufftHandle m_planA = 0;
  cufftHandle m_planB = 0;
  // CUDA streams

  cudaStream_t sH2DA, sH2DB;
  cudaStream_t sPFBA, sPFBB;

  cudaStream_t sD2H;

  std::array<cudaEvent_t, PIPELINE_SLOTS> evtH2DA_done{}, evtH2DB_done{};
  std::array<cudaEvent_t, PIPELINE_SLOTS> evtRawA_consumed{}, evtRawB_consumed{};
  std::array<cudaEvent_t, PIPELINE_SLOTS> evtPFBA_done{}, evtPFBB_done{};
  std::array<cudaEvent_t, PIPELINE_SLOTS> evtAccum_done{};

  // FFT results
  std::array<cufftComplex *, PIPELINE_SLOTS> m_ffted_bufsA{};
  std::array<cufftComplex *, PIPELINE_SLOTS> m_ffted_bufsB{};
  // stockes and ACC
  float4 *m_acc_stokes_ON;
  float4 *m_acc_stokes_OFF;
  uint64_t m_block_ns = 0;
  uint64_t m_window_ns = 0;
  uint64_t m_window_start_ns = 0;
  bool m_started = false;
  std::array<uint64_t, 2> m_counts{};
  std::array<uint64_t, 2> m_first_packet{};
  // result buffer
  static constexpr int NUM_SLOTS = 16;
  size_t SLOT_SIZE = 0; // Bytes per host result slot
  std::array<HostRingSlot, NUM_SLOTS> m_hring;
  int m_hhead = 0;
  SubbandConfig *m_config;
  uint64_t m_timestamp_ns = 0;
  uint64_t m_input_packet_id = 0;
  uint64_t m_next_batch_id = 0;
  NoiseState m_noise_state = NoiseState::OFF;
  uint64_t m_noise_cycle_start_ns = 0;
  NoiseState m_last_input_noise_state = NoiseState::OFF;
  size_t m_noise_uniform_blocks = 0;
  bool m_noise_output_valid = false;
  size_t m_pfb_invalid_blocks_remaining = m_num_taps - 1;
  bool m_current_pfb_output_valid = false;
  uint64_t m_invalid_input_blocks = 0;
  uint64_t m_input_queue_high_checks = 0;
  uint64_t m_result_ring_drops = 0;
  uint64_t m_result_send_failures = 0;
};
