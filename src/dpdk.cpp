#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

#include <Globalcfg.hpp>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <rte_common.h>
#include <rte_cycles.h>
#include <rte_eal.h>
#include <rte_ether.h>
#include <rte_ethdev.h>
#include <rte_ip.h>
#include <rte_lcore.h>
#include <rte_mbuf.h>
#include <rte_pause.h>
#include <rte_udp.h>
#include <sched.h>
#include <sstream>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>
#include <vdif.hpp>
#include <vector>
#define nb_rxd_SIZE 8192
#define NUM_MBUFS 524288
#define MBUF_CACHE_SIZE 512
#define BURST_SIZE 256

auto &cfg = GlobalConfig::getInstance();
constexpr size_t EXPECTED_PKT_LEN = 8266;
constexpr size_t ETHER_HEADER_LEN = sizeof(rte_ether_hdr);
constexpr size_t IPV4_HEADER_LEN = sizeof(rte_ipv4_hdr);
constexpr size_t UDP_HEADER_OFFSET = ETHER_HEADER_LEN + IPV4_HEADER_LEN;
constexpr size_t VDIF_HEADER_OFFSET = UDP_HEADER_OFFSET + sizeof(rte_udp_hdr);
constexpr size_t VDIF_HEADER_LEN = VDIF::HEADER_SIZE;
constexpr size_t VDIF_PAYLOAD_LEN = 8192;
static_assert(VDIF_HEADER_OFFSET == 42,
              "The FPGA packet layout requires Ethernet/IPv4/UDP headers");
static_assert(EXPECTED_PKT_LEN ==
                  VDIF_HEADER_OFFSET + VDIF_HEADER_LEN + VDIF_PAYLOAD_LEN,
              "FPGA packet length and fixed offsets must agree");
struct lcore_param {
  uint16_t port_id;
  uint16_t queue_id;
  uint16_t lcore_id;
  uint16_t dest_port;
  uint16_t ring_id;
  std::atomic<size_t> *ready_count = nullptr;
};

static struct rte_flow *create_udp_dst_flow(uint16_t port_id, uint16_t dst_port,
                                            uint16_t queue_id) {
  struct rte_flow_attr attr;
  struct rte_flow_item pattern[4];
  struct rte_flow_action action[2];
  struct rte_flow_item_udp udp_spec, udp_mask;
  struct rte_flow_action_queue queue = {.index = queue_id};
  struct rte_flow_error error;
  struct rte_flow *flow = NULL;

  memset(&attr, 0, sizeof(attr));
  attr.ingress = 1;
  attr.priority = 0; // Highest priority

  // Match Ethernet/IPv4/UDP packets by destination port.
  memset(pattern, 0, sizeof(pattern));
  pattern[0].type = RTE_FLOW_ITEM_TYPE_ETH;
  pattern[1].type = RTE_FLOW_ITEM_TYPE_IPV4;

  memset(&udp_spec, 0, sizeof(udp_spec));
  memset(&udp_mask, 0, sizeof(udp_mask));
  udp_spec.hdr.dst_port = rte_cpu_to_be_16(dst_port);
  udp_mask.hdr.dst_port = 0xFFFF; // Exact destination-port match

  pattern[2].type = RTE_FLOW_ITEM_TYPE_UDP;
  pattern[2].spec = &udp_spec;
  pattern[2].mask = &udp_mask;

  pattern[3].type = RTE_FLOW_ITEM_TYPE_END;

  // Redirect matching packets to the selected receive queue.
  memset(action, 0, sizeof(action));
  action[0].type = RTE_FLOW_ACTION_TYPE_QUEUE;
  action[0].conf = &queue;
  action[1].type = RTE_FLOW_ACTION_TYPE_END;

  flow = rte_flow_create(port_id, &attr, pattern, action, &error);
  if (!flow) {
    cfg.logger_->error(
        "❌ Failed to create flow for UDP dport{} -> queue {}: {}\n", dst_port,
        queue_id, error.message ? error.message : "(no msg)");
  } else {
    cfg.logger_->debug("✅ Flow created: UDP dport {} -> queue {}\n", dst_port,
                       queue_id);
  }

  return flow;
}

static struct rte_flow *create_catch_all_drop(uint16_t port_id) {
  struct rte_flow_attr attr;
  struct rte_flow_item pattern[2];
  struct rte_flow_action action[2];
  struct rte_flow_error error;
  struct rte_flow *flow = NULL;

  memset(&attr, 0, sizeof(attr));
  attr.ingress = 1;
  attr.priority = 2; // Lower priority than destination-port rules

  // Match all remaining Ethernet traffic.
  memset(pattern, 0, sizeof(pattern));
  pattern[0].type = RTE_FLOW_ITEM_TYPE_ETH;
  pattern[1].type = RTE_FLOW_ITEM_TYPE_END;

  // Drop unmatched traffic.
  memset(action, 0, sizeof(action));
  action[0].type = RTE_FLOW_ACTION_TYPE_DROP;
  action[1].type = RTE_FLOW_ACTION_TYPE_END;

  flow = rte_flow_create(port_id, &attr, pattern, action, &error);
  if (!flow) {
    cfg.logger_->debug("❌ Failed to create catch-all DROP flow: {}\n",
                       error.message ? error.message : "(no msg)");
  } else {
    cfg.logger_->debug(
        "✅ Catch-all DROP flow created (all other packets dropped)\n");
  }

  return flow;
}

static int port_init(uint16_t port, struct rte_mempool *mbuf_pool,
                     uint16_t nb_rx_queues) {

  uint16_t nb_rxd = nb_rxd_SIZE;
  int retval;
  struct rte_eth_conf port_conf{};
  port_conf.rxmode.mq_mode = RTE_ETH_MQ_RX_NONE;
  port_conf.rxmode.mtu = 9000;

  // MLX5 requires flow isolation to be enabled before device configure. The
  // actual queue rules are still created after rte_eth_dev_start(), as
  // required by the deployed driver. Isolation prevents packets received in
  // that short interval from falling through to the default queue 0.
  struct rte_flow_error isolate_error{};
  const bool flow_isolated =
      rte_flow_isolate(port, 1, &isolate_error) == 0;
  if (flow_isolated) {
    cfg.logger_->info("Flow isolation enabled on port {}", port);
  } else {
    cfg.logger_->warn(
        "Flow isolation is unavailable on port {}: {}; UDP destination "
        "validation will protect receive queues",
        port, isolate_error.message ? isolate_error.message : "(no message)");
  }

  retval = rte_eth_dev_configure(port, nb_rx_queues, 1, &port_conf);
  if (retval < 0)
    return retval;

  for (uint16_t q = 0; q < nb_rx_queues; q++) {

    retval = rte_eth_rx_queue_setup(
        port, q, nb_rxd, rte_eth_dev_socket_id(port), NULL, mbuf_pool);
    if (retval < 0)
      return retval;
  }

  rte_eth_promiscuous_disable(port);
  rte_eth_allmulticast_disable(port);
  retval = rte_eth_dev_start(port);
  if (retval < 0)
    return retval;
  for (uint16_t i = 0; i < nb_rx_queues; i++) {
    if (create_udp_dst_flow(port, 60000 + i, i) == nullptr)
      return -1;
  }
  if (!flow_isolated && create_catch_all_drop(port) == nullptr)
    return -1;

  return 0;
}
static int locre_drop(void *arg) {
  struct lcore_param *param = (struct lcore_param *)arg;
  unsigned lcore_id = rte_lcore_id();
  uint16_t port = param->port_id;
  uint16_t queue_id = param->queue_id;
  struct rte_mbuf *bufs[BURST_SIZE];
  uint16_t nb_rx;
  auto &cfg = GlobalConfig::getInstance();
  cfg.logger_->debug(
      "Running locre_drop thread on port {} ,queue {} ,on core {}", port,
      queue_id, lcore_id);

  while (!stop_requested.load(std::memory_order_relaxed)) {
    nb_rx = rte_eth_rx_burst(port, queue_id, bufs, BURST_SIZE);
    if (nb_rx == 0)
      continue;

    for (int i = 0; i < nb_rx; i++) {
      struct rte_mbuf *mbuf = bufs[i];
      rte_pktmbuf_free(mbuf);
    }
  }
  return 0;
}
static int recv2mem(void *args) {
  struct lcore_param *param = (struct lcore_param *)args;

  const int stream_id = param->ring_id;
  const uint16_t port = param->port_id;
  const uint16_t queue_id = param->queue_id;
  const rte_be16_t expected_udp_dst_port =
      rte_cpu_to_be_16(param->dest_port);
  const bool baseband_mode =
      cfg.observation_mode == ObservationMode::BASEBAND;
  const bool cal_mode = cfg.cal_mode;
  const bool monitor_enabled = cfg.subband_monitor;
  auto &stream_cfg = cfg.streams[stream_id];
  auto &queue = stream_cfg.queue;
  auto &pool = stream_cfg.pool;

  size_t pool_idx = 0;
  uint64_t prebatchid = 0;

  cfg.logger_->debug("Running recv2mem thread: stream id :{}, core id: {}",
                     stream_id, rte_lcore_id());

  cfg.logger_->debug("Batchsize is {}", pool[0]->pkts.size());

  // Packets returned by one receive burst.
  rte_mbuf *bufs[BURST_SIZE];

  // Packets to release after processing the burst.
  rte_mbuf *free_bufs[BURST_SIZE];

  uint64_t expected_pkt_id = 0;
  uint64_t total_lost_packets = 0;
  uint64_t total_pkts = 0;
  uint64_t unaligned = 0;
  uint64_t late_or_duplicate_packets = 0;
  uint64_t queue_full_events = 0;
  // Local to this RX worker. Only format details on onset and at window end.
  struct Events {
    uint64_t count = 0, first = 0, last = 0;
    void add(uint64_t id) {
      if (count++ == 0) first = id;
      last = id;
    }
  };
  struct Window {
    Events gaps, late, full;
    uint64_t dropped_received = 0;
    uint64_t missing = 0, max_gap = 0;
  } window;
  struct Gap {
    uint64_t first, last;
  };
  // Reserve a full two seconds at the nominal input rate, plus one RX burst.
  constexpr size_t gap_capacity = 2 * VDIF::FRAMES_PER_SECOND + BURST_SIZE;
  std::vector<Gap> positions;
  positions.reserve(gap_capacity);
  uint64_t window_id = 1, emitted = 0;
  const auto write_ranges = [&](std::vector<Gap> &ranges, uint64_t &offset,
                                const char *kind) {
    // Bound each log message even when every gap crosses a second boundary.
    constexpr size_t per_line = 64;
    for (size_t i = 0; i < ranges.size(); i += per_line) {
      const size_t end = std::min(i + per_line, ranges.size());
      std::ostringstream line;
      const auto stamp = [&](uint64_t id) {
        line << id / VDIF::FRAMES_PER_SECOND << ':' << id % VDIF::FRAMES_PER_SECOND;
      };
      for (size_t j = i; j < end; ++j) {
        if (j != i) line << ' ';
        stamp(ranges[j].first);
        if (ranges[j].last != ranges[j].first) {
          line << "..";
          stamp(ranges[j].last);
        }
      }
      cfg.logger_->warn("Stream {} window={} {} #{}-{} lost={}", stream_id,
                        window_id, kind, offset + i + 1, offset + end, line.str());
    }
    offset += ranges.size();
    ranges.clear();
  };
  // Consecutive rejected batches share one inclusive VDIF range.
  std::vector<Gap> drops;
  drops.reserve(4096);
  uint64_t drop_ranges = 0;
  const uint64_t interval = 2 * rte_get_timer_hz();
  uint64_t started = 0, previous_expected = 0;
  bool reporting = false;
  const auto record = [&](Events &events, uint64_t id) {
    events.add(id);
    if (reporting) return false;
    reporting = true;
    started = rte_get_timer_cycles();
    return true;
  };
  const auto report = [&](bool stopping) {
    const auto now = rte_get_timer_cycles();
    if (!stopping && now - started < interval) return;
    if (!window.gaps.count && !window.late.count && !window.full.count) {
      // Silence alone does not demonstrate recovery.
      if (!stopping && expected_pkt_id != previous_expected) {
        cfg.logger_->info("Stream {} recovered", stream_id);
        reporting = false;
      }
    } else {
      std::ostringstream out;
      const auto stamp = [&](uint64_t id) {
        out << id / VDIF::FRAMES_PER_SECOND << ':' << id % VDIF::FRAMES_PER_SECOND;
      };
      const auto append = [&](const char *name, const Events &events) {
        if (!events.count) return;
        out << ' ' << name << '=' << events.count << '@';
        stamp(events.first);
        if (events.count > 1) {
          out << "..";
          stamp(events.last);
        }
      };
      if (window.gaps.count)
        out << " gaps=" << window.gaps.count << " missing=" << window.missing
            << " max_gap=" << window.max_gap;
      append("late/duplicate", window.late);
      if (window.full.count)
        out << " queue_full=" << window.full.count
            << " dropped_received=" << window.dropped_received;
      cfg.logger_->warn("Stream {} {} window={}{}", stream_id,
                        stopping ? "final" : "2s", window_id, out.str());
      write_ranges(positions, emitted, "gaps");
      write_ranges(drops, drop_ranges, "queue_drop_ranges");
      drop_ranges = 0;
      ++window_id;
      emitted = 0;
      window = {};
    }
    previous_expected = expected_pkt_id;
    started = now;
  };
  const uint32_t batchsize = pool[0]->count;
  VDIF last_header_template;
  bool have_header_template = false;
  uint8_t last_noise_source_state = 0;

  const auto prepare_batch = [&](PacketBatch *batch, uint64_t batch_id) {
    batch->batch_id = batch_id;
    batch->received_count = 0;
    batch->valid = false;
    batch->header_valid = have_header_template;
    if (have_header_template) {
      batch->hdrs[0] = last_header_template;
      batch->hdrs[0].setPacketId(batch_id * batchsize);
      batch->noise_state[0] = last_noise_source_state;
    }
  };

  const auto finalize_batch = [&](PacketBatch *batch) {
    batch->valid = batch->header_valid &&
                   batch->received_count == batchsize;
    if (!baseband_mode || batch->valid || !batch->header_valid)
      return;

    // Baseband files keep a fixed frame cadence. Fill only missing frames
    // with zero payload and synthesize their VDIF times from the batch start.
    const uint64_t batch_start_id = batch->batch_id * batchsize;
    for (uint32_t i = 0; i < batchsize; ++i) {
      const uint64_t expected_id = batch_start_id + i;
      if (batch->pkt_id[i] == expected_id)
        continue;
      // FPGA samples are offset binary, where 0x80 represents zero voltage.
      std::memset(batch->buffer[i].payload, 0x80, VDIF_PAYLOAD_LEN);
      batch->hdrs[i] = batch->hdrs[0];
      batch->hdrs[i].setPacketId(expected_id);
      batch->hdrs[i].setInvalid(true);
    }
  };

  std::string monitor_data_path = "/dev/shm/server_" +
                                  std::to_string(cfg.ServerID) + "_stream_" +
                                  std::to_string(stream_id) + ".bin";

  constexpr size_t MONITOR_SIZE = 32 + 8192;
  int monitor_fd = -1;
  uint8_t *monitor_ptr = nullptr;
  uint32_t latest_monitor_second = 0;
  // Publish RX initialization once, before polling even if the FPGA is idle.
  param->ready_count->fetch_add(1, std::memory_order_release);
  while (!stop_requested.load(std::memory_order_relaxed)) {
    /*
     * =========================================================
     * Receive one packet burst.
     * =========================================================
     */
    const uint16_t nb_rx = rte_eth_rx_burst(port, queue_id, bufs, BURST_SIZE);

    if (unlikely(reporting)) report(false);
    if (unlikely(nb_rx == 0))
      continue;
    unsigned int nb_free = 0;

    /*
     * =========================================================
     * Process the packet burst.
     * =========================================================
     */
    for (unsigned int i = 0; i < nb_rx; ++i) {
      rte_mbuf *mbuf = bufs[i];
      size_t datalen = rte_pktmbuf_pkt_len(mbuf);
      if (datalen != EXPECTED_PKT_LEN) {
        rte_pktmbuf_free(mbuf);
        continue;
      }

      /*
       * Prefetch four packets ahead into the CPU cache.
       */
      if (i + 4 < nb_rx) {
        rte_prefetch0(rte_pktmbuf_mtod(bufs[i + 4], void *));
      }

      uint8_t *data = rte_pktmbuf_mtod(mbuf, uint8_t *);
      const auto *udp = reinterpret_cast<const rte_udp_hdr *>(
          data + UDP_HEADER_OFFSET);
      if (unlikely(udp->dst_port != expected_udp_dst_port)) {
        free_bufs[nb_free++] = mbuf;
        continue;
      }

      ++total_pkts;

      const uint8_t *vdif_ptr = data + VDIF_HEADER_OFFSET;
      /*
       * =====================================================
       * VDIF metadata
       * =====================================================
       */
      const VDIF::Metadata metadata =
          VDIF::readMetadata(vdif_ptr, cal_mode);
      if (unlikely(total_pkts == 1)) {
        cfg.logger_->info(
            "Stream {} first packet matching length and UDP port: seconds {}, frame {}",
            stream_id, metadata.seconds_from_epoch, metadata.frame_number);
      }

      // Track odd seconds too so a late even second cannot rewind the monitor.
      // Publish immediately on startup, then on the first frame of each new
      // even VDIF second, even if frame zero was lost.
      bool monitor_due = false;
      if (unlikely(monitor_enabled &&
                   (!monitor_ptr ||
                    metadata.seconds_from_epoch > latest_monitor_second))) {
        latest_monitor_second = metadata.seconds_from_epoch;
        monitor_due = !monitor_ptr || (latest_monitor_second & 1U) == 0;
      }
      if (unlikely(monitor_due)) {
        if (!monitor_ptr) {
          monitor_fd =
              open(monitor_data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);
          if (monitor_fd < 0) {
            cfg.logger_->error("Cannot create monitor file {}: {}",
                               monitor_data_path, std::strerror(errno));
            return -1;
          }

          if (ftruncate(monitor_fd, MONITOR_SIZE) != 0) {
            cfg.logger_->error("Cannot resize monitor file {}: {}",
                               monitor_data_path, std::strerror(errno));
            close(monitor_fd);
            unlink(monitor_data_path.c_str());
            return -1;
          }

          void *monitor_map = mmap(nullptr, MONITOR_SIZE,
                                   PROT_READ | PROT_WRITE, MAP_SHARED,
                                   monitor_fd, 0);
          if (monitor_map == MAP_FAILED) {
            cfg.logger_->error("Cannot map monitor file {}: {}",
                               monitor_data_path, std::strerror(errno));
            close(monitor_fd);
            unlink(monitor_data_path.c_str());
            return -1;
          }
          monitor_ptr = static_cast<uint8_t *>(monitor_map);
        }
        rte_memcpy(monitor_ptr, vdif_ptr, MONITOR_SIZE);
      }

      /*
       * =====================================================
       * packet ID
       * =====================================================
       */
      const uint64_t recv_packet_id = metadata.packet_id();

      /*
       * =====================================================
       * batch ID
       * =====================================================
       */
      const uint64_t batchid = recv_packet_id / batchsize;

      const uint32_t pkt_idx_inbatch = recv_packet_id % batchsize;

      /*
       * =====================================================
       * packet sequence check
       * =====================================================
       *
       * A zero expected ID accepts the first complete batch. Forward gaps are
       * loss; IDs behind the expected value are discarded as late/duplicate.
       */
      if (expected_pkt_id == 0) {
        if (unlikely(pkt_idx_inbatch != 0)) {
          ++unaligned;
          free_bufs[nb_free++] = mbuf;
          continue;
        }
        expected_pkt_id = recv_packet_id;
        cfg.logger_->info(
            "Stream {} first batch-aligned packet: seconds {}, frame {}",
            stream_id, metadata.seconds_from_epoch, metadata.frame_number);

        expected_pkt_id++;
        prebatchid = batchid;
        prepare_batch(pool[pool_idx], batchid);
      } else {
        if (unlikely(recv_packet_id > expected_pkt_id)) {
          const uint64_t gap = recv_packet_id - expected_pkt_id;
          total_lost_packets += gap;
          window.missing += gap;
          window.max_gap = std::max(window.max_gap, gap);
          // Drain early on faster-than-real-time replay without dropping ranges.
          if (unlikely(positions.size() == gap_capacity)) write_ranges(positions, emitted, "gaps");
          positions.push_back({expected_pkt_id, recv_packet_id - 1});
          if (record(window.gaps, expected_pkt_id)) {
            cfg.logger_->warn(
                "Stream {} gap={} expected={}:{} recv={}:{}",
                stream_id, gap, expected_pkt_id / VDIF::FRAMES_PER_SECOND,
                expected_pkt_id % VDIF::FRAMES_PER_SECOND,
                metadata.seconds_from_epoch, metadata.frame_number);
          }
          expected_pkt_id = recv_packet_id + 1;
        } else if (likely(recv_packet_id == expected_pkt_id)) {
          expected_pkt_id++;
        } else {
          ++late_or_duplicate_packets;
          if (record(window.late, recv_packet_id)) {
            cfg.logger_->warn(
                "Stream {} late/duplicate expected={}:{} recv={}:{}",
                stream_id, expected_pkt_id / VDIF::FRAMES_PER_SECOND,
                expected_pkt_id % VDIF::FRAMES_PER_SECOND,
                metadata.seconds_from_epoch, metadata.frame_number);
          }
          free_bufs[nb_free++] = mbuf;
          continue;
        }
      }
      /*
       * =====================================================
       * Select the current batch.
       * =====================================================
       */
      PacketBatch *batch = pool[pool_idx];
      /*
       * =====================================================
       * Advance across completed batches.
       * =====================================================
       */
      if (unlikely(batchid != prebatchid)) {
        while (prebatchid < batchid) {
          /*
           * Enqueue the completed batch.
           */
          batch = pool[pool_idx];
          finalize_batch(batch);

          const bool queued = queue.try_enqueue(batch);
          if (unlikely(!queued)) {
            ++queue_full_events;
            const uint64_t first = prebatchid * batchsize;
            const uint64_t last = first + batchsize - 1;
            window.dropped_received += batch->received_count;
            if (!drops.empty() && drops.back().last + 1 == first) {
              drops.back().last = last;
            } else {
              if (drops.size() == drops.capacity())
                write_ranges(drops, drop_ranges, "queue_drop_ranges");
              drops.push_back({first, last});
            }
            if (record(window.full, first)) {
              cfg.logger_->warn("Stream {} queue_full dropping batch={}:{}",
                                stream_id, first / VDIF::FRAMES_PER_SECOND,
                                first % VDIF::FRAMES_PER_SECOND);
            }
          }

          if (unlikely(stop_requested.load(std::memory_order_relaxed))) {
            // Only the current packet and burst tail are still unaccounted for.
            rte_pktmbuf_free_bulk(bufs + i, nb_rx - i);
            if (nb_free) rte_pktmbuf_free_bulk(free_bufs, nb_free);
            goto stopped;
          }
          prebatchid++;

          // Only publication transfers ownership. On rejection reuse the RX
          // slot, never a queued slot or one still held by the consumer.
          if (queued && ++pool_idx == pool.size())
            pool_idx = 0;

          batch = pool[pool_idx];
          prepare_batch(batch, prebatchid);
        }
      }

      /*
       * =====================================================
       * Store the packet metadata and payload.
       * =====================================================
       */
      Packet *pkt = &batch->buffer[pkt_idx_inbatch];
      batch->pkt_id[pkt_idx_inbatch] = recv_packet_id;
      batch->noise_state[pkt_idx_inbatch] =
          metadata.noise_source_state;

      // Spectral/continuum processing only reads the first VDIF header in a
      // batch. Baseband output requires every header and its rewritten fields.
      if (unlikely(baseband_mode)) {
        VDIF &header = batch->hdrs[pkt_idx_inbatch];
        rte_memcpy(header.headerPtr(), vdif_ptr, VDIF_HEADER_LEN);
        header.configureBaseband(
            cfg.Baseband_bits, cfg.ServerID * 16 + stream_id,
            VDIF_PAYLOAD_LEN);
      }

      if (unlikely(batch->received_count == 0)) {
        rte_memcpy(batch->hdrs[0].headerPtr(), vdif_ptr, VDIF_HEADER_LEN);
        if (baseband_mode)
          batch->hdrs[0].configureBaseband(
              cfg.Baseband_bits, cfg.ServerID * 16 + stream_id,
              VDIF_PAYLOAD_LEN);
        batch->hdrs[0].setPacketId(batchid * batchsize);
        batch->header_valid = true;
        batch->noise_state[0] = metadata.noise_source_state;
        last_header_template = batch->hdrs[0];
        have_header_template = true;
        last_noise_source_state = metadata.noise_source_state;
      }
      ++batch->received_count;

      /*
       * VDIF payload
       *
       * mbuf:
       *
       * 42 bytes Ethernet/IP/UDP
       * 32 bytes VDIF header
       * 8192 bytes payload
       */
      rte_memcpy(pkt->payload, vdif_ptr + VDIF_HEADER_LEN,
                 VDIF_PAYLOAD_LEN);

      /*
       * Defer release so the entire burst can be freed at once.
       */
      free_bufs[nb_free++] = mbuf;
    }

    /*
     * =========================================================
     * Release processed packets in one bulk operation.
     * =========================================================
     */
    if (nb_free != 0) {
      rte_pktmbuf_free_bulk(free_bufs, nb_free);
    }
  }

stopped:
  if (reporting) report(true);
  // Publish once per stream. Main reads only after the DPDK workers join.
  stream_cfg.rx_stats = {total_pkts, total_lost_packets, late_or_duplicate_packets,
                         queue_full_events, unaligned};
  if (monitor_ptr) munmap(monitor_ptr, MONITOR_SIZE);
  if (monitor_fd >= 0) close(monitor_fd);
  return 0;
}
// Resolve a DPDK port identifier by device name.
inline int get_port_by_name(const std::string &name) {
  uint16_t nb_ports = rte_eth_dev_count_avail();
  for (uint16_t port = 0; port < nb_ports; ++port) {
    char port_name[RTE_ETH_NAME_MAX_LEN];
    if (rte_eth_dev_get_name_by_port(port, port_name) == 0) {
      if (name == port_name)
        return port;
    }
  }
  return -1;
}
std::vector<lcore_param>
generate_lcore_params(const std::vector<uint16_t> &port_ids,
                      uint16_t queues_per_port, uint16_t start_dest_port) {
  std::vector<lcore_param> params;
  std::vector<unsigned> worker_lcores;
  std::vector<bool> assigned_lcores(RTE_MAX_LCORE, false);
  const unsigned main_lcore = rte_get_main_lcore();

  unsigned lcore_id;
  RTE_LCORE_FOREACH(lcore_id) {
    if (lcore_id != main_lcore)
      worker_lcores.push_back(lcore_id);
  }

  const size_t required_lcores = port_ids.size() * queues_per_port;
  if (worker_lcores.size() < required_lcores) {
    throw std::runtime_error(
        "Not enough DPDK worker lcores: need " +
        std::to_string(required_lcores) + ", found " +
        std::to_string(worker_lcores.size()));
  }

  int m_ring_id = 0;
  for (auto port : port_ids) {
    uint16_t nb_ports = rte_eth_dev_count_avail();
    if (port >= nb_ports) {
      throw std::runtime_error("Invalid port_id: " + std::to_string(port));
    }

    for (uint16_t q = 0; q < queues_per_port; ++q) {
      unsigned assigned_lcore = RTE_MAX_LCORE;
      const int port_socket = rte_eth_dev_socket_id(port);

      // Prefer an unused worker on the port's NUMA node.
      for (auto lc : worker_lcores) {
        if (!assigned_lcores[lc] && port_socket >= 0 &&
            rte_lcore_to_socket_id(lc) ==
                static_cast<unsigned>(port_socket)) {
          assigned_lcore = lc;
          break;
        }
      }

      // Fall back to any unused worker lcore.
      if (assigned_lcore == RTE_MAX_LCORE) {
        for (auto lc : worker_lcores) {
          if (!assigned_lcores[lc]) {
            assigned_lcore = lc;
            break;
          }
        }
      }

      if (assigned_lcore == RTE_MAX_LCORE) {
        throw std::runtime_error("Not enough lcores for port " +
                                 std::to_string(port) + ", queue " +
                                 std::to_string(q));
      }
      assigned_lcores[assigned_lcore] = true;

      lcore_param p;
      p.port_id = port;
      p.queue_id = q;
      p.ring_id = m_ring_id;
      m_ring_id++;
      p.lcore_id = assigned_lcore;
      p.dest_port = start_dest_port + q;
      params.push_back(p);
    }
  }

  return params;
}

// CUDA and other runtime libraries may narrow the calling thread's CPU
// affinity during initialization. Ask the kernel to restore every online CPU
// that the service's cpuset permits, then map the effective set to DPDK
// lcores. sched_setaffinity() automatically intersects the requested mask
// with any cgroup/cpuset restrictions.
static std::string build_eal_lcore_mapping() {
  const long online_cpu_count = sysconf(_SC_NPROCESSORS_ONLN);
  if (online_cpu_count <= 0) {
    cfg.logger_->critical("Cannot determine the number of online CPUs");
    std::exit(EXIT_FAILURE);
  }

  cpu_set_t requested_affinity;
  CPU_ZERO(&requested_affinity);
  const int requested_cpu_count =
      std::min<long>(online_cpu_count, CPU_SETSIZE);
  for (int cpu = 0; cpu < requested_cpu_count; ++cpu)
    CPU_SET(cpu, &requested_affinity);

  if (sched_setaffinity(0, sizeof(requested_affinity),
                        &requested_affinity) != 0) {
    cfg.logger_->warn("Cannot expand DPDK thread CPU affinity: {}",
                      std::strerror(errno));
  }

  cpu_set_t affinity;
  CPU_ZERO(&affinity);
  if (sched_getaffinity(0, sizeof(affinity), &affinity) != 0) {
    cfg.logger_->critical("Cannot read process CPU affinity: {}",
                          std::strerror(errno));
    std::exit(EXIT_FAILURE);
  }

  int allowed_cpu_count = 0;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (CPU_ISSET(cpu, &affinity))
      ++allowed_cpu_count;
  }

  std::ostringstream mapping;
  unsigned logical_lcore = 0;
  for (int cpu = 0;
       cpu < CPU_SETSIZE && logical_lcore < RTE_MAX_LCORE;
       ++cpu) {
    if (!CPU_ISSET(cpu, &affinity))
      continue;
    if (logical_lcore != 0)
      mapping << ',';
    mapping << logical_lcore << '@' << cpu;
    ++logical_lcore;
  }

  if (logical_lcore == 0) {
    cfg.logger_->critical("Process CPU affinity contains no usable CPUs");
    std::exit(EXIT_FAILURE);
  }

  cfg.logger_->info(
      "CPU availability: {} online, {} allowed by affinity, DPDK maximum {}",
      online_cpu_count, allowed_cpu_count, RTE_MAX_LCORE);
  cfg.logger_->info("Enabling {} DPDK lcores", logical_lcore);
  cfg.logger_->debug("DPDK EAL lcore mapping: {}", mapping.str());
  return mapping.str();
}

int dpdk() {
  std::string lcore_mapping = build_eal_lcore_mapping();
  std::vector<std::string> eal_args = {
      "7mm_recv", "--lcores", lcore_mapping, "-n", "4"};
  std::vector<char *> eal_argv;
  eal_argv.reserve(eal_args.size());
  for (auto &arg : eal_args)
    eal_argv.push_back(arg.data());

  const int ret = rte_eal_init(static_cast<int>(eal_argv.size()),
                               eal_argv.data());
  if (ret < 0)
    rte_exit(EXIT_FAILURE, "Error with EAL init\n");

  auto &cfg = GlobalConfig::getInstance();
  uint16_t queues_per_port = 8;
  uint16_t start_dest_port = 60000;
  std::vector<uint16_t> ports = {0, 1};

  // Validate worker availability before starting ports so an affinity or
  // DPDK build limit cannot leave initialized Ethernet devices behind.
  std::vector<lcore_param> lcore_params;
  try {
    lcore_params =
        generate_lcore_params(ports, queues_per_port, start_dest_port);
  } catch (const std::exception &e) {
    cfg.logger_->critical("Cannot assign DPDK workers: {}", e.what());
    rte_exit(EXIT_FAILURE, "Cannot assign DPDK workers: %s\n", e.what());
  }

  struct rte_mempool *mbuf_pool = rte_pktmbuf_pool_create(
      "MBUF_POOL", NUM_MBUFS * 2, MBUF_CACHE_SIZE, 0, 10240, rte_socket_id());
  if (mbuf_pool == NULL)
    rte_exit(EXIT_FAILURE, "Cannot create mbuf pool\n");
  // Initialize both physical receive ports.
  if (port_init(0, mbuf_pool, queues_per_port) != 0)
    rte_exit(EXIT_FAILURE, " Cannot init port %" PRIu16 "\n", 0);
  if (port_init(1, mbuf_pool, queues_per_port) != 0)
    rte_exit(EXIT_FAILURE, " Cannot init port %" PRIu16 "\n", 0);

  cfg.logger_->info("DPDK enabled lcores: {}, main lcore: {}",
                    rte_lcore_count(), rte_get_main_lcore());

  std::atomic<size_t> ready_count{0};
  size_t enabled_queues = 0;
  for (size_t i = 0; i < lcore_params.size(); ++i) {
    const size_t subband_index = i / 2; // Two queues per subband
    int launch_result = 0;
    if (cfg.subbands[subband_index]->enable) {
      lcore_params[i].ready_count = &ready_count;
      ++enabled_queues;
      launch_result = rte_eal_remote_launch(
          recv2mem, &lcore_params[i], lcore_params[i].lcore_id);
    } else {
      launch_result = rte_eal_remote_launch(
          locre_drop, &lcore_params[i], lcore_params[i].lcore_id);
    }

    if (launch_result != 0) {
      const int error_number = -launch_result;
      cfg.logger_->critical(
          "Failed to launch DPDK worker: port {}, queue {}, lcore {}, "
          "error {} ({})",
          lcore_params[i].port_id, lcore_params[i].queue_id,
          lcore_params[i].lcore_id, launch_result,
          std::strerror(error_number));
      rte_exit(EXIT_FAILURE,
               "Failed to launch DPDK worker: port %u, queue %u, "
               "lcore %u, error %d (%s)\n",
               static_cast<unsigned>(lcore_params[i].port_id),
               static_cast<unsigned>(lcore_params[i].queue_id),
               static_cast<unsigned>(lcore_params[i].lcore_id), launch_result,
               std::strerror(error_number));
    }

    cfg.logger_->debug("Launched DPDK worker: port {}, queue {}, lcore {}",
                       lcore_params[i].port_id, lcore_params[i].queue_id,
                       lcore_params[i].lcore_id);
  }
  // Observe each enabled worker's release before notifying the controller.
  while (ready_count.load(std::memory_order_acquire) < enabled_queues &&
         !stop_requested.load(std::memory_order_relaxed))
    rte_pause();
  if (enabled_queues && !stop_requested.load(std::memory_order_relaxed) &&
      !cfg.baseband_failed.load(std::memory_order_relaxed)) {
    cfg.logger_->info("FPGA_RX_READY ServerID={} Observation_ID={} RX_queues={}",
                      cfg.ServerID, cfg.Observation_ID.empty() ? "manual" : cfg.Observation_ID,
                      enabled_queues);
    cfg.logger_->flush();
  }
  rte_eal_mp_wait_lcore();
  return 0;
}
