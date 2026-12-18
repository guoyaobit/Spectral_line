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
extern "C" __global__
void continuum_power_accumulate(
    const complexf* __restrict__ A,
    const complexf* __restrict__ B,
    size_t N,
    float* __restrict__ sumPower)
{
    __shared__ float sdata[256];

    const unsigned int tid = threadIdx.x;
    const size_t idx =
        blockIdx.x * blockDim.x + tid;

    float power = 0.0f;

    if (idx < N)
    {
        // Keep the previous shifted-bin reduction order as well.
        const size_t fft_idx = idx < N / 2 ? idx + N / 2 : idx - N / 2;
        const float ax = A[fft_idx].x;
        const float ay = A[fft_idx].y;

        const float bx = B[fft_idx].x;
        const float by = B[fft_idx].y;

        power =
            fmaf(ax, ax, ay * ay) +
            fmaf(bx, bx, by * by);
    }

    sdata[tid] = power;
    __syncthreads();

    for (unsigned int s = blockDim.x / 2; s > 32; s >>= 1)
    {
        if (tid < s)
            sdata[tid] += sdata[tid + s];

        __syncthreads();
    }

    if (tid < 32)
    {
        float sum = sdata[tid] + sdata[tid + 32];
        for (int offset = 16; offset > 0; offset /= 2)
            sum += __shfl_down_sync(0xffffffffU, sum, offset);
        if (tid == 0)
            atomicAdd(sumPower, sum);
    }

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
  float sumPower = 0.0f;
  cudaEvent_t event = nullptr;
  std::atomic<bool> used{false};
  uint64_t first_timestamp_ns = 0;
  uint64_t first_packet_id = 0;
  uint64_t last_timestamp_ns = 0;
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

    // Per-polarization conversion + PFB + FFT streams.
    CUDA_CHECK(cudaStreamCreateWithFlags(&sPFBA, cudaStreamNonBlocking));
    CUDA_CHECK(cudaStreamCreateWithFlags(&sPFBB, cudaStreamNonBlocking));

    // Stokes accumulation and device-to-host stream.
    CUDA_CHECK(cudaStreamCreateWithFlags(&sD2H, cudaStreamNonBlocking));

    // Raw inputs and FFT outputs alternate between two pipeline slots.
    for (size_t i = 0; i < PIPELINE_SLOTS; ++i) {
      CUDA_CHECK(cudaMalloc((void **)&m_rawA[i], m_Nfft * 2));
      CUDA_CHECK(cudaMalloc((void **)&m_rawB[i], m_Nfft * 2));
    }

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

    // allocate sum power for continuum

    CUDA_CHECK(cudaMalloc((void **)&d_sumPower_ON, sizeof(float)));
    CUDA_CHECK(cudaMemset(d_sumPower_ON, 0, sizeof(float)));
    CUDA_CHECK(cudaMalloc((void **)&d_sumPower_OFF, sizeof(float)));
    CUDA_CHECK(cudaMemset(d_sumPower_OFF, 0, sizeof(float)));

    // create cuFFT plan for m_Nfft complex->complex
    CUFFT_CHECK(cufftPlan1d(&m_planA, static_cast<int>(m_Nfft), CUFFT_C2C, 1));
    CUFFT_CHECK(cufftSetStream(m_planA, sPFBA));
    CUFFT_CHECK(cufftPlan1d(&m_planB, static_cast<int>(m_Nfft), CUFFT_C2C, 1));
    CUFFT_CHECK(cufftSetStream(m_planB, sPFBB));
    // events for stream sync
    for (size_t i = 0; i < PIPELINE_SLOTS; ++i) {
      CUDA_CHECK(cudaEventCreateWithFlags(&evtH2DA_done[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtH2DB_done[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtRawA_consumed[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtRawB_consumed[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtPFBA_done[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtPFBB_done[i], cudaEventDisableTiming));
      CUDA_CHECK(cudaEventCreateWithFlags(&evtAccum_done[i], cudaEventDisableTiming));
    }

    m_acc_len = cfg.integration_blocks();
    m_continuum_block_ns = std::llround(cfg.fft_period() * 1e9);
    // result on host ring buffer
    SLOT_SIZE = m_Nfft * sizeof(float4);
    for (auto &slot : m_hring) {
      CUDA_CHECK(cudaMallocHost(reinterpret_cast<void **>(&slot.data), SLOT_SIZE));
      memset(slot.data, 0, SLOT_SIZE);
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

        const uint64_t fft_period_ns = static_cast<uint64_t>(
            std::llround(cfg.fft_period() * 1e9));
        const uint64_t pfb_delay_ns = pfb_group_delay_ns(
            m_num_taps, m_Nfft, cfg.sampling_rate);
        const uint64_t integration_center_ns =
            slot.first_timestamp_ns +
            (slot.last_timestamp_ns - slot.first_timestamp_ns +
             fft_period_ns) / 2;
        const uint64_t compensated_center_ns =
            compensate_delay_ns(integration_center_ns, pfb_delay_ns);
        if(cfg.observation_mode == ObservationMode::SPECTRAL) {
          for (size_t i = 0; i < m_config->windows.size(); i++) {
            size_t start_idx = m_config->windows[i]->start_idx;
            // Use the midpoint of the accumulated FFT intervals.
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
    // sD2H depends on both PFB/FFT streams. No more host slots follow.
    producer_done_.store(true, std::memory_order_release);
    sender_thread_.join();
    const auto error = cudaStreamSynchronize(sD2H);
    if (error != cudaSuccess)
      GlobalConfig::getInstance().logger_->error("Subband {} shutdown: {}",
                                                 m_subband_id, cudaGetErrorString(error));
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
            "Subband {} incomplete FFT input: seconds {}, frame {}, "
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
      CUDA_CHECK(cudaMemsetAsync(noise_on ? d_sumPower_ON : d_sumPower_OFF,
                                0, sizeof(float), sD2H));
    }
    if (noise_on) {
      m_acc_on_id = 0;
      m_acc_on_first_timestamp_ns = 0;
    } else {
      m_acc_off_id = 0;
      m_acc_off_first_timestamp_ns = 0;
    }
    if (!cfg.cal_mode) m_acc_id = 0;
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
  // The VDIF grid advances even when a batch never reaches the GPU.
  // m_acc_id counts PFB outputs, including those with zero-padded inputs.
  void accumulate_continuum(int grid, int threads) {
    const uint64_t block = m_next_batch_id - 1;
    const uint64_t window = block / m_acc_len;
    const uint64_t offset = block % m_acc_len;
    if (!m_continuum_started) {
      if (!m_current_pfb_output_valid || offset != 0) return;
      m_continuum_started = true;
      m_continuum_window = window;
    }
    if (window < m_continuum_window) return;
    if (window > m_continuum_window) {
      // A dropped batch may have contained the final block of a window.
      finish_continuum();
      if (window > m_continuum_window) {
        m_incomplete_windows += window - m_continuum_window;
        m_empty_windows += window - m_continuum_window;
        m_continuum_window = window;
      }
    }
    if (m_current_pfb_output_valid) {
      if (m_acc_id == 0) {
        const auto &cfg = GlobalConfig::getInstance();
        m_acc_off_first_timestamp_ns = m_timestamp_ns - offset * m_continuum_block_ns;
        m_acc_off_first_packet_id = m_input_packet_id - offset * cfg.batchsize();
      }
      continuum_power_accumulate<<<grid, threads, 0, sD2H>>>(
          m_ffted_bufsA[m_pipeline_slot], m_ffted_bufsB[m_pipeline_slot], m_Nfft, d_sumPower_OFF);
      CUDA_CHECK(cudaGetLastError());
      ++m_acc_id;
    }
    if (offset + 1 == m_acc_len) finish_continuum();
  }

  void finish_continuum() {
    const uint64_t window = m_continuum_window++;
    if (m_acc_id != m_acc_len) {
      if (m_acc_id == 0) ++m_empty_windows;
      ++m_incomplete_windows;
      if ((m_incomplete_windows & (m_incomplete_windows - 1)) == 0)
        GlobalConfig::getInstance().logger_->warn(
            "Subband {} continuum window {} valid={}/{} incomplete={} empty={}",
            m_subband_id, window, m_acc_id, m_acc_len, m_incomplete_windows, m_empty_windows);
    }
    if (m_acc_id == 0 || discard_if_result_ring_full(false)) return;
    auto &slot = m_hring[m_hhead];
    slot.first_timestamp_ns = m_acc_off_first_timestamp_ns;
    slot.first_packet_id = m_acc_off_first_packet_id;
    slot.last_timestamp_ns = slot.first_timestamp_ns + (m_acc_len - 1) * m_continuum_block_ns;
    slot.noise_state = NoiseState::OFF;
    CUDA_CHECK(cudaMemcpyAsync(&slot.sumPower, d_sumPower_OFF, sizeof(float), cudaMemcpyDeviceToHost, sD2H));
    CUDA_CHECK(cudaEventRecord(slot.event, sD2H));
    CUDA_CHECK(cudaMemsetAsync(d_sumPower_OFF, 0, sizeof(float), sD2H));
    CUDA_CHECK(cudaEventSynchronize(slot.event));
    m_acc_id = 0;
    slot.used.store(true, std::memory_order_release);
    m_hhead = (m_hhead + 1) % NUM_SLOTS;
  }

  void accumulate_current_fft() {
    auto &cfg = GlobalConfig::getInstance();

    int blockSize = 256;
    int gridSize = (m_Nfft + blockSize - 1) / blockSize;

    CUDA_CHECK(cudaStreamWaitEvent(sD2H, evtPFBA_done[m_pipeline_slot], 0));
    CUDA_CHECK(cudaStreamWaitEvent(sD2H, evtPFBB_done[m_pipeline_slot], 0));
    if (!cfg.cal_mode && cfg.observation_mode == ObservationMode::CONTINUUM) {
      accumulate_continuum(gridSize, blockSize);
      return;
    }
    if (!m_current_pfb_output_valid) {
      if (!m_accumulators_reset_for_gap) {
        if (cfg.observation_mode == ObservationMode::SPECTRAL) {
          CUDA_CHECK(cudaMemsetAsync(m_acc_stokes_ON, 0,
                          m_Nfft * sizeof(float4), sD2H));
          CUDA_CHECK(cudaMemsetAsync(m_acc_stokes_OFF, 0,
                          m_Nfft * sizeof(float4), sD2H));
        } else {
          CUDA_CHECK(cudaMemsetAsync(d_sumPower_ON, 0, sizeof(float), sD2H));
          CUDA_CHECK(cudaMemsetAsync(d_sumPower_OFF, 0, sizeof(float), sD2H));
        }
        m_acc_id = 0;
        m_acc_on_id = 0;
        m_acc_off_id = 0;
        m_acc_on_first_timestamp_ns = 0;
        m_acc_off_first_timestamp_ns = 0;
        m_accumulators_reset_for_gap = true;
      }
      return;
    }
    m_accumulators_reset_for_gap = false;
    if (cfg.cal_mode) {
      if (!m_noise_output_valid) return;
      if( is_noise_blank(m_timestamp_ns)) return;
      /*
       * Accumulate noise-source ON samples.
       */
      if (m_noise_state == NoiseState::ON) {
        if(m_acc_on_id == 0)
        {
          m_acc_on_first_timestamp_ns = m_timestamp_ns;
          m_acc_on_first_packet_id = m_input_packet_id;
        }
        m_acc_on_id++;
        if (cfg.observation_mode == ObservationMode::SPECTRAL) {
          stokes_IQUV_accumulate<<<gridSize, blockSize, 0, sD2H>>>(m_ffted_bufsA[m_pipeline_slot], m_ffted_bufsB[m_pipeline_slot], m_Nfft, m_acc_stokes_ON);
          CUDA_CHECK(cudaGetLastError());
        }
        if (cfg.observation_mode == ObservationMode::CONTINUUM) {
          continuum_power_accumulate<<<gridSize, blockSize, 0, sD2H>>>(m_ffted_bufsA[m_pipeline_slot], m_ffted_bufsB[m_pipeline_slot], m_Nfft, d_sumPower_ON);
          CUDA_CHECK(cudaGetLastError());
        }

        /*
         * Publish after one full ON integration.
         */
        if (m_acc_on_id >= m_acc_len) {
          if (discard_if_result_ring_full(true)) return;
          m_hring[m_hhead].first_timestamp_ns =
              m_acc_on_first_timestamp_ns;
          m_hring[m_hhead].first_packet_id = m_acc_on_first_packet_id;
          m_hring[m_hhead].last_timestamp_ns = m_timestamp_ns;
          if(cfg.observation_mode == ObservationMode::SPECTRAL)
          CUDA_CHECK(cudaMemcpyAsync(m_hring[m_hhead].data, m_acc_stokes_ON, m_Nfft * sizeof(float4), cudaMemcpyDeviceToHost, sD2H));
          if(cfg.observation_mode == ObservationMode::CONTINUUM)
          CUDA_CHECK(cudaMemcpyAsync(&m_hring[m_hhead].sumPower, d_sumPower_ON, sizeof(float), cudaMemcpyDeviceToHost, sD2H));
          m_hring[m_hhead].noise_state = NoiseState::ON;

          // Publish the host slot only after its asynchronous D2H copy has
          // completed. The result sender therefore never needs a CUDA
          // context and only consumes immutable host memory.
          CUDA_CHECK(cudaEventRecord(m_hring[m_hhead].event, sD2H));
          CUDA_CHECK(cudaEventSynchronize(m_hring[m_hhead].event));
          m_hring[m_hhead].used.store(true, std::memory_order_release);

          CUDA_CHECK(cudaMemsetAsync(m_acc_stokes_ON, 0, m_Nfft * sizeof(float4), sD2H));
          CUDA_CHECK(cudaMemsetAsync(d_sumPower_ON, 0, sizeof(float), sD2H));

          m_acc_on_id = 0;
          m_acc_on_first_timestamp_ns = 0;

          m_hhead = (m_hhead + 1) % NUM_SLOTS;
        }
      }

      /*
       * Accumulate noise-source OFF samples.
       */
      else {
        if(m_acc_off_id == 0)
        {
          m_acc_off_first_timestamp_ns = m_timestamp_ns;
          m_acc_off_first_packet_id = m_input_packet_id;
        }
        m_acc_off_id++;
        if (cfg.observation_mode == ObservationMode::SPECTRAL) {
          stokes_IQUV_accumulate<<<gridSize, blockSize, 0, sD2H>>>(m_ffted_bufsA[m_pipeline_slot], m_ffted_bufsB[m_pipeline_slot], m_Nfft, m_acc_stokes_OFF);
          CUDA_CHECK(cudaGetLastError());
        }
        if (cfg.observation_mode == ObservationMode::CONTINUUM) {
          continuum_power_accumulate<<<gridSize, blockSize, 0, sD2H>>>(m_ffted_bufsA[m_pipeline_slot], m_ffted_bufsB[m_pipeline_slot], m_Nfft, d_sumPower_OFF);
          CUDA_CHECK(cudaGetLastError());
        }
        
        /*
         * Publish after one full OFF integration.
         */
        if (m_acc_off_id >= m_acc_len) {
          if (discard_if_result_ring_full(false)) return;
          m_hring[m_hhead].first_timestamp_ns =
              m_acc_off_first_timestamp_ns;
          m_hring[m_hhead].first_packet_id = m_acc_off_first_packet_id;
          m_hring[m_hhead].last_timestamp_ns = m_timestamp_ns;

          if(cfg.observation_mode == ObservationMode::SPECTRAL)
          CUDA_CHECK(cudaMemcpyAsync(m_hring[m_hhead].data, m_acc_stokes_OFF, m_Nfft * sizeof(float4), cudaMemcpyDeviceToHost, sD2H));
          if(cfg.observation_mode == ObservationMode::CONTINUUM)
          CUDA_CHECK(cudaMemcpyAsync(&m_hring[m_hhead].sumPower, d_sumPower_OFF, sizeof(float), cudaMemcpyDeviceToHost, sD2H));

          m_hring[m_hhead].noise_state = NoiseState::OFF;

          // See the ON path above: CUDA completion belongs to this GPU worker.
          CUDA_CHECK(cudaEventRecord(m_hring[m_hhead].event, sD2H));
          CUDA_CHECK(cudaEventSynchronize(m_hring[m_hhead].event));
          m_hring[m_hhead].used.store(true, std::memory_order_release);

          CUDA_CHECK(cudaMemsetAsync(m_acc_stokes_OFF, 0, m_Nfft * sizeof(float4), sD2H));
          CUDA_CHECK(cudaMemsetAsync(d_sumPower_OFF, 0, sizeof(float), sD2H));

          m_acc_off_id = 0;
          m_acc_off_first_timestamp_ns = 0;

          m_hhead = (m_hhead + 1) % NUM_SLOTS;
        }
      }
    } else {
      if (m_acc_id == 0) {
        m_acc_off_first_timestamp_ns = m_timestamp_ns;
        m_acc_off_first_packet_id = m_input_packet_id;
      }
      m_acc_id++;
      if (cfg.observation_mode == ObservationMode::SPECTRAL) {
        stokes_IQUV_accumulate<<<gridSize, blockSize, 0, sD2H>>>(m_ffted_bufsA[m_pipeline_slot], m_ffted_bufsB[m_pipeline_slot], m_Nfft, m_acc_stokes_OFF);
        CUDA_CHECK(cudaGetLastError());
      }
      if (m_acc_id >= m_acc_len) {
        if (discard_if_result_ring_full(false)) return;
        m_hring[m_hhead].first_timestamp_ns = m_acc_off_first_timestamp_ns;
        m_hring[m_hhead].first_packet_id = m_acc_off_first_packet_id;
        m_hring[m_hhead].last_timestamp_ns = m_timestamp_ns;
        CUDA_CHECK(cudaMemcpyAsync(m_hring[m_hhead].data, m_acc_stokes_OFF, m_Nfft * sizeof(float4), cudaMemcpyDeviceToHost, sD2H));
        m_hring[m_hhead].noise_state = NoiseState::OFF;

        // Complete D2H on the GPU worker before exposing this host slot.
        CUDA_CHECK(cudaEventRecord(m_hring[m_hhead].event, sD2H));
        CUDA_CHECK(cudaEventSynchronize(m_hring[m_hhead].event));
        m_acc_id = 0;
        m_hring[m_hhead].used.store(true, std::memory_order_release);
        CUDA_CHECK(cudaMemsetAsync(d_sumPower_OFF,0,sizeof(float),sD2H));
        CUDA_CHECK(cudaMemsetAsync(m_acc_stokes_OFF, 0, m_Nfft * sizeof(float4), sD2H));
        m_hhead = (m_hhead + 1) % NUM_SLOTS;
      }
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
  float *d_sumPower_ON;
  float *d_sumPower_OFF;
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
  u_int m_acc_len;
  u_int m_acc_id = 0;
  bool m_continuum_started = false;
  uint64_t m_continuum_window = 0;
  uint64_t m_continuum_block_ns = 0;
  uint64_t m_incomplete_windows = 0;
  uint64_t m_empty_windows = 0;
  // result buffer
  static constexpr int NUM_SLOTS = 16;
  size_t SLOT_SIZE = 0; // Bytes per host result slot
  std::array<HostRingSlot, NUM_SLOTS> m_hring;
  int m_hhead = 0;
  SubbandConfig *m_config;
  uint64_t m_timestamp_ns = 0;
  uint64_t m_input_packet_id = 0;
  uint64_t m_next_batch_id = 0;
  uint64_t m_acc_on_first_packet_id = 0;
  uint64_t m_acc_off_first_packet_id = 0;
  NoiseState m_noise_state = NoiseState::OFF;
  uint64_t m_noise_cycle_start_ns = 0;
  NoiseState m_last_input_noise_state = NoiseState::OFF;
  size_t m_noise_uniform_blocks = 0;
  bool m_noise_output_valid = false;
  uint32_t m_acc_on_id = 0;
  uint32_t m_acc_off_id = 0;
  uint64_t m_acc_on_first_timestamp_ns = 0;
  uint64_t m_acc_off_first_timestamp_ns = 0;
  size_t m_pfb_invalid_blocks_remaining = m_num_taps - 1;
  bool m_current_pfb_output_valid = false;
  bool m_accumulators_reset_for_gap = false;
  uint64_t m_invalid_input_blocks = 0;
  uint64_t m_input_queue_high_checks = 0;
  uint64_t m_result_ring_drops = 0;
  uint64_t m_result_send_failures = 0;
};
