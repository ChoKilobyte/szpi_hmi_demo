#include <errno.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "audio_receiver_internal.h"

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "lwip/err.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"

#include "audio_crypto.h"
#include "network/socket_utils.h"

#define RTP_HEADER_SIZE          12
#define AUDIO_RTP_PAYLOAD_TYPE   0x60 /* AirPlay realtime audio (PT 96) */
#define AUDIO_RECV_STACK_SIZE    12288
#define AUDIO_CTRL_STACK_SIZE    3072
#define RESEND_WINDOW_BITS       64
#define RESEND_RETRY_INTERVAL_US 250000 // Match common RAOP resend cadence
#define RESEND_ERROR_BACKOFF_US  300000 // Backoff after sendto failure
#define MAX_RESEND_GAP           RESEND_WINDOW_BITS

/* lwIP BSD UDP sockets hard-cap their recvmbox at CONFIG_LWIP_UDP_RECVMBOX_SIZE
 * (64 packets here), regardless of SO_RCVBUF bytes — sender bursts larger than
 * 64 datagrams overflow that mbox and drop before recvfrom() ever runs.
 * Receive RTP via a raw udp_pcb callback into a PSRAM ring instead. */
#define RX_RING_DEFAULT_CAPACITY 512 // ~4.1 s of 8 ms ALAC packets (~1.05 MB PSRAM)
#define RX_RING_MIN_CAPACITY     256

/* Deduplication + reorder acceptance window.  Playout runs ~1.8 s (~225 seqs)
 * behind the newest received RTP, so a packet arriving tens/hundreds of seqs
 * behind max_seq is usually still ahead of playout and belongs in the sorted
 * PCM queue, NOT dropped as "stale". */
#define RX_SEQ_TAGS_SIZE         256 // power of two, indexed by seq & 255
#define RX_REORDER_WINDOW_SEQ    256 // accept late packets up to 255 seqs (~2 s) back

#if CONFIG_FREERTOS_UNICORE
#define AUDIO_TASK_CORE 0
#else
#define AUDIO_TASK_CORE 1
#endif

// Packet buffers are allocated once from SPIRAM. Tasks are created dynamically:
// restartable static TCBs can be corrupted if a new task reuses the TCB before
// the idle task has removed the old self-deleted task from FreeRTOS lists.
static uint8_t *s_recv_packet_buf;
static uint8_t *s_ctrl_packet_buf;

typedef struct {
  uint16_t len;
  uint16_t reserved;
  uint8_t data[MAX_RTP_PACKET_SIZE];
} rx_ring_slot_t;

static rx_ring_slot_t *s_rx_ring;
static int s_rx_ring_cap;
static uint32_t s_rx_head;
static uint32_t s_rx_tail;
static portMUX_TYPE s_rx_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_rx_sem;
static struct udp_pcb *s_udp_pcb;
static uint32_t s_rx_ring_drops;

/* Sequence dedupe table: maps seq & 255 -> last accepted full uint16 seq in
 * that slot (UINT32_MAX = empty).  Only touched by receiver_task. */
EXT_RAM_BSS_ATTR static uint32_t s_rx_seq_tags[RX_SEQ_TAGS_SIZE];
static uint16_t s_rx_max_seq;

static const char *TAG = "audio_rt";

typedef struct __attribute__((packed)) {
  uint8_t flags;
  uint8_t type;
  uint16_t seq;
  uint32_t timestamp;
  uint32_t ssrc;
} rtp_header_t;

static const uint8_t *parse_rtp(const uint8_t *packet, size_t len,
                                uint16_t *seq, uint32_t *timestamp,
                                size_t *payload_len) {
  if (len < RTP_HEADER_SIZE) {
    return NULL;
  }

  const rtp_header_t *hdr = (const rtp_header_t *)packet;
  uint8_t version = (hdr->flags >> 6) & 0x03;
  if (version != 2) {
    ESP_LOGW(TAG, "Invalid RTP version: %d", version);
    return NULL;
  }

  *seq = ntohs(hdr->seq);
  *timestamp = ntohl(hdr->timestamp);

  size_t header_len = RTP_HEADER_SIZE;
  if (hdr->flags & 0x10) {
    if (len < RTP_HEADER_SIZE + 4) {
      return NULL;
    }
    uint16_t ext_len = ntohs(*(uint16_t *)(packet + RTP_HEADER_SIZE + 2));
    header_len += 4 + (size_t)ext_len * 4;
  }

  uint8_t csrc_count = hdr->flags & 0x0F;
  header_len += (size_t)csrc_count * 4;

  if (len <= header_len) {
    return NULL;
  }

  *payload_len = len - header_len;
  return packet + header_len;
}

static uint64_t resend_mask_for_count(uint16_t count) {
  return count >= RESEND_WINDOW_BITS ? UINT64_MAX : ((1ULL << count) - 1ULL);
}

static void resend_slide_window(audio_receiver_state_t *state) {
  while (state->resend_missing_mask != 0 &&
         (state->resend_missing_mask & 1ULL) == 0) {
    state->resend_missing_mask >>= 1;
    state->resend_window_first++;
  }

  if (state->resend_missing_mask == 0) {
    state->resend_last_request_time_us = 0;
  }
}

static bool resend_mark_received(audio_receiver_state_t *state, uint16_t seq) {
  if (state->resend_missing_mask == 0) {
    return false;
  }

  uint16_t offset = (uint16_t)(seq - state->resend_window_first);
  if (offset >= RESEND_WINDOW_BITS) {
    return false;
  }

  uint64_t bit = 1ULL << offset;
  if ((state->resend_missing_mask & bit) == 0) {
    return false;
  }

  state->resend_missing_mask &= ~bit;
  resend_slide_window(state);
  return true;
}

static void resend_track_missing(audio_receiver_state_t *state,
                                 uint16_t first_seq, uint16_t count) {
  if (count == 0 || count > MAX_RESEND_GAP) {
    return;
  }

  if (state->resend_missing_mask == 0) {
    state->resend_window_first = first_seq;
    state->resend_missing_mask = resend_mask_for_count(count);
    return;
  }

  uint16_t offset = (uint16_t)(first_seq - state->resend_window_first);
  if (offset >= RESEND_WINDOW_BITS || offset + count > RESEND_WINDOW_BITS) {
    // A newer gap is outside the small recovery window; abandon stale holes.
    state->resend_window_first = first_seq;
    state->resend_missing_mask = resend_mask_for_count(count);
    return;
  }

  state->resend_missing_mask |= resend_mask_for_count(count) << offset;
}

static bool resend_next_range(const audio_receiver_state_t *state,
                              uint16_t *first_seq, uint16_t *count) {
  if (state->resend_missing_mask == 0 || !first_seq || !count) {
    return false;
  }

  uint64_t mask = state->resend_missing_mask;
  uint16_t first = state->resend_window_first;
  while ((mask & 1ULL) == 0) {
    mask >>= 1;
    first++;
  }

  uint16_t range_count = 0;
  while ((mask & 1ULL) != 0 && range_count < RESEND_WINDOW_BITS) {
    range_count++;
    mask >>= 1;
  }

  *first_seq = first;
  *count = range_count;
  return range_count > 0;
}

/* Send an AirTunes retransmission request for missing sequence numbers.
   AirPlay 1 docs describe this as an RTP header without SSRC; in practice
   (and in Shairport) the RTP timestamp word is split into first_seq/count:
   0x80 0xD5 <rtp_seq=1:u16> <first_seq:u16> <count:u16>. */
static bool send_resend_request(audio_receiver_state_t *state,
                                uint16_t first_seq, uint16_t count) {
  if (!state->retransmit_enabled || state->control_socket <= 0 || count == 0) {
    return false;
  }

  /* Backoff: skip if we recently had a sendto error */
  int64_t now = esp_timer_get_time();
  if (state->last_resend_error_time_us > 0 &&
      (now - state->last_resend_error_time_us) < RESEND_ERROR_BACKOFF_US) {
    return false;
  }

  uint8_t nack[8];
  nack[0] = 0x80;
  nack[1] = 0xD5;
  nack[2] = 0;
  nack[3] = 1; // Shairport sends a fixed RTP sequence number for resend asks.
  nack[4] = (uint8_t)(first_seq >> 8);
  nack[5] = (uint8_t)(first_seq & 0xFF);
  nack[6] = (uint8_t)(count >> 8);
  nack[7] = (uint8_t)(count & 0xFF);

  ssize_t ret = sendto(state->control_socket, nack, sizeof(nack), 0,
                       (struct sockaddr *)&state->client_control_addr,
                       sizeof(state->client_control_addr));
  if (ret < 0) {
    state->last_resend_error_time_us = now;
    ESP_LOGD(TAG, "NACK sendto failed: %d", errno);
    return false;
  } else {
    state->last_resend_error_time_us = 0;
    ESP_LOGD(TAG, "NACK sent: seq=%u count=%u", first_seq, count);
    return true;
  }
}

static void resend_request_range(audio_receiver_state_t *state,
                                 uint16_t first_seq, uint16_t count) {
  if (send_resend_request(state, first_seq, count)) {
    state->resend_last_request_time_us = esp_timer_get_time();
  }
}

static void resend_retry_if_due(audio_receiver_state_t *state) {
  uint16_t first_seq = 0;
  uint16_t count = 0;
  if (!resend_next_range(state, &first_seq, &count)) {
    return;
  }

  int64_t now = esp_timer_get_time();
  if (state->resend_last_request_time_us == 0 ||
      (now - state->resend_last_request_time_us) >= RESEND_RETRY_INTERVAL_US) {
    resend_request_range(state, first_seq, count);
  }
}

static bool rx_ring_push_locked(const uint8_t *data, const struct pbuf *p,
                               uint16_t len) {
  if (!s_rx_ring || !s_rx_sem || len == 0 || len > MAX_RTP_PACKET_SIZE) {
    return false;
  }

  bool pushed = false;
  portENTER_CRITICAL(&s_rx_lock);
  if (s_rx_tail - s_rx_head < (uint32_t)s_rx_ring_cap) {
    rx_ring_slot_t *slot = &s_rx_ring[s_rx_tail % (uint32_t)s_rx_ring_cap];
    if (p) {
      pbuf_copy_partial(p, slot->data, len, 0);
    } else {
      memcpy(slot->data, data, len);
    }
    slot->len = len;
    s_rx_tail++;
    pushed = true;
  }
  portEXIT_CRITICAL(&s_rx_lock);

  if (pushed) {
    xSemaphoreGive(s_rx_sem);
  }
  return pushed;
}

static void udp_audio_rx_cb(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                            const ip_addr_t *addr, u16_t port) {
  (void)arg;
  (void)pcb;
  (void)addr;
  (void)port;
  if (!p) {
    return;
  }

  bool ok = false;
  if (p->tot_len > 0 && p->tot_len <= MAX_RTP_PACKET_SIZE) {
    ok = rx_ring_push_locked(NULL, p, (uint16_t)p->tot_len);
  }
  if (!ok) {
    __atomic_add_fetch(&s_rx_ring_drops, 1, __ATOMIC_RELAXED);
  }
  pbuf_free(p);
}

typedef struct {
  uint16_t port;
  uint16_t bound_port;
  err_t err;
  struct udp_pcb *pcb;
} raw_udp_open_ctx_t;

static void raw_udp_open_cb(void *arg) {
  raw_udp_open_ctx_t *ctx = (raw_udp_open_ctx_t *)arg;
  ctx->pcb = udp_new();
  if (!ctx->pcb) {
    ctx->err = ERR_MEM;
    return;
  }
  ctx->err = udp_bind(ctx->pcb, IP_ANY_TYPE, ctx->port);
  if (ctx->err != ERR_OK) {
    udp_remove(ctx->pcb);
    ctx->pcb = NULL;
    return;
  }
  udp_recv(ctx->pcb, udp_audio_rx_cb, NULL);
  ctx->bound_port = ctx->pcb->local_port;
}

static void raw_udp_close_cb(void *arg) {
  struct udp_pcb **pcb_ptr = (struct udp_pcb **)arg;
  if (*pcb_ptr) {
    udp_remove(*pcb_ptr);
    *pcb_ptr = NULL;
  }
}

static void raw_udp_close(void) {
  if (s_udp_pcb) {
    struct udp_pcb *pcb = s_udp_pcb;
    s_udp_pcb = NULL;
    tcpip_callback_wait(raw_udp_close_cb, &pcb);
  }
}

static void rx_resources_free(void) {
  raw_udp_close();
  if (s_rx_sem) {
    vSemaphoreDelete(s_rx_sem);
    s_rx_sem = NULL;
  }
  if (s_rx_ring) {
    heap_caps_free(s_rx_ring);
    s_rx_ring = NULL;
  }
  s_rx_ring_cap = 0;
  s_rx_head = 0;
  s_rx_tail = 0;
}

/* Returns true if this seq should be decoded and queued; false for duplicates
 * or genuinely ancient packets outside the reorder window. */
static bool track_rtp_sequence(audio_receiver_state_t *state, uint16_t seq,
                               bool is_retransmit) {
  if (!state->rtp_sequence_valid) {
    memset(s_rx_seq_tags, 0xFF, sizeof(s_rx_seq_tags));
    state->rtp_sequence_valid = true;
    s_rx_max_seq = seq;
    state->stats.last_seq = seq;
    s_rx_seq_tags[seq & (RX_SEQ_TAGS_SIZE - 1)] = (uint32_t)seq;
    return true;
  }

  uint32_t tag = (uint32_t)seq;
  if (s_rx_seq_tags[seq & (RX_SEQ_TAGS_SIZE - 1)] == tag) {
    // Duplicate of an already accepted packet (not a dropped new packet).
    if (is_retransmit) {
      resend_mark_received(state, seq);
    }
    return false;
  }

  int32_t delta = (int32_t)(int16_t)(seq - s_rx_max_seq);
  if (delta < 0 && -delta >= RX_REORDER_WINDOW_SEQ) {
    ESP_LOGD(TAG, "Dropping out-of-window stale RTP seq=%u max=%u", seq,
             s_rx_max_seq);
    state->stats.packets_dropped++;
    return false;
  }

  s_rx_seq_tags[seq & (RX_SEQ_TAGS_SIZE - 1)] = tag;

  if (is_retransmit) {
    // Retransmit within the reorder window is fresh audio unless deduped above.
    // Do NOT reject merely because its hole left the 64-entry NACK mask.
    resend_mark_received(state, seq);
    return true;
  }

  if (delta > 0) {
    uint16_t expected_seq = (uint16_t)(s_rx_max_seq + 1);
    uint16_t gap = (uint16_t)delta;
    if (gap <= MAX_RESEND_GAP) {
      // Record for NACK recovery, but do NOT count unrecovered sequence holes
      // in packets_dropped up front: retransmits that arrive later ARE decoded
      // and inserted in RTP-timestamp order.  Holes still open at play time
      // are counted by the timing engine (gaps).
      resend_track_missing(state, expected_seq, gap);
      resend_request_range(state, expected_seq, gap);
    } else {
      ESP_LOGW(TAG, "RTP gap too large for resend: seq=%u expected=%u gap=%u",
               seq, expected_seq, gap);
    }
    s_rx_max_seq = seq;
    state->stats.last_seq = seq;
  }

  // delta < 0 within RX_REORDER_WINDOW_SEQ: late/reordered packet, not in our
  // dedupe table yet — accept so audio_buffer sorts it by RTP timestamp.
  return true;
}

static void realtime_process_datagram(audio_stream_t *stream,
                                      const uint8_t *packet, size_t len) {
  audio_receiver_state_t *state = audio_stream_state(stream);

  if (len < 2) {
    return;
  }

  const uint8_t *rtp_data = packet;
  size_t rtp_len = len;

  /* Retransmit packets (payload type 0x56, usually marker 0xD6) have a
     4-byte outer header before the inner RTP packet. Strip it and parse the
     inner RTP normally. */
  bool is_retransmit = (rtp_len >= 16 && (rtp_data[1] & 0x7F) == 0x56);
  if (is_retransmit) {
    rtp_data += 4;
    rtp_len -= 4;
  }

  /* Only real audio RTP (PT 0x60) may touch sequence tracking, NACK/drop
     accounting and the decoder. Sync (0x54), timing/anchor (0x57), feedback
     and RTCP packets share RTP-shaped headers but live in different
     sequence/timestamp domains. */
  if (rtp_len < RTP_HEADER_SIZE || (rtp_data[0] >> 6) != 2 ||
      (rtp_data[1] & 0x7F) != AUDIO_RTP_PAYLOAD_TYPE) {
    static int64_t last_non_audio_log_us;
    int64_t now_us = esp_timer_get_time();
    if (now_us - last_non_audio_log_us >= 5000000LL) {
      last_non_audio_log_us = now_us;
      ESP_LOGD(TAG, "Ignoring non-audio RTP datagram type=0x%02X len=%u",
               rtp_len >= 2 ? (rtp_data[1] & 0x7F) : 0, (unsigned)rtp_len);
    }
    return;
  }

  uint16_t seq = 0;
  uint32_t timestamp = 0;
  size_t payload_len = 0;
  const uint8_t *payload =
      parse_rtp(rtp_data, rtp_len, &seq, &timestamp, &payload_len);

  if (!payload || payload_len == 0) {
    state->stats.packets_dropped++;
    return;
  }

  if (!track_rtp_sequence(state, seq, is_retransmit)) {
    return;
  }
  state->stats.packets_received++;
  state->stats.last_timestamp = timestamp;

  state->blocks_read++;
  state->blocks_read_in_sequence++;

  const uint8_t *audio_data = payload;
  size_t audio_len = payload_len;

  if (stream->encrypt.type != AUDIO_ENCRYPT_NONE && state->decrypt_buffer) {
    int decrypted_len = audio_crypto_decrypt_rtp(
        &stream->encrypt, payload, payload_len, state->decrypt_buffer,
        MAX_RTP_PACKET_SIZE, rtp_data, rtp_len);
    if (decrypted_len < 0) {
      state->stats.decrypt_errors++;
      state->stats.packets_dropped++;
      return;
    }
    audio_data = state->decrypt_buffer;
    audio_len = (size_t)decrypted_len;
  }

  if (!audio_stream_process_frame(state, timestamp, audio_data, audio_len)) {
    state->stats.packets_dropped++;
  }
}

static void receiver_task(void *pvParameters) {
  audio_stream_t *stream = (audio_stream_t *)pvParameters;
  audio_receiver_state_t *state = audio_stream_state(stream);

  if (!s_recv_packet_buf) {
    s_recv_packet_buf =
        heap_caps_malloc(MAX_RTP_PACKET_SIZE, MALLOC_CAP_SPIRAM);
  }
  if (!s_recv_packet_buf) {
    s_recv_packet_buf = malloc(MAX_RTP_PACKET_SIZE);
  }
  uint8_t *packet = s_recv_packet_buf;
  if (!packet) {
    ESP_LOGE(TAG, "Failed to allocate receiver packet buffer");
    state->task_handle = NULL;
    vTaskDeleteWithCaps(NULL);
    return;
  }

  uint32_t drops_reported = 0;
  int64_t last_drop_log_us = 0;

  while (stream->running) {
    if (s_rx_sem &&
        xSemaphoreTake(s_rx_sem, pdMS_TO_TICKS(50)) == pdTRUE) {
      uint16_t len = 0;
      portENTER_CRITICAL(&s_rx_lock);
      if (s_rx_ring && s_rx_head != s_rx_tail) {
        const rx_ring_slot_t *slot =
            &s_rx_ring[s_rx_head % (uint32_t)s_rx_ring_cap];
        len = slot->len;
        if (len <= MAX_RTP_PACKET_SIZE) {
          memcpy(packet, slot->data, len);
        } else {
          len = 0;
        }
        s_rx_head++;
      }
      portEXIT_CRITICAL(&s_rx_lock);

      if (len > 0) {
        realtime_process_datagram(stream, packet, len);
      }
    }
    resend_retry_if_due(state);

    uint32_t drops_now = __atomic_load_n(&s_rx_ring_drops, __ATOMIC_RELAXED);
    if (drops_now != drops_reported) {
      uint32_t delta = drops_now - drops_reported;
      drops_reported = drops_now;
      state->stats.packets_dropped += delta;
      int64_t now_us = esp_timer_get_time();
      if (now_us - last_drop_log_us >= 1000000LL) {
        last_drop_log_us = now_us;
        ESP_LOGW(TAG,
                 "RX packet ring overflow: +%u datagrams dropped (total=%u, "
                 "cap=%d pk)",
                 (unsigned)delta, (unsigned)drops_now, s_rx_ring_cap);
      }
    }
  }

  state->task_handle = NULL;
  vTaskDeleteWithCaps(NULL);
}

static uint64_t nctoh64(const uint8_t *data) {
  return ((uint64_t)data[0] << 56) | ((uint64_t)data[1] << 48) |
         ((uint64_t)data[2] << 40) | ((uint64_t)data[3] << 32) |
         ((uint64_t)data[4] << 24) | ((uint64_t)data[5] << 16) |
         ((uint64_t)data[6] << 8) | (uint64_t)data[7];
}

static uint32_t nctoh32(const uint8_t *data) {
  return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
         ((uint32_t)data[2] << 8) | (uint32_t)data[3];
}

static void control_receiver_task(void *pvParameters) {
  audio_stream_t *stream = (audio_stream_t *)pvParameters;
  audio_receiver_state_t *state = audio_stream_state(stream);

  if (!s_ctrl_packet_buf) {
    s_ctrl_packet_buf =
        heap_caps_malloc(MAX_RTP_PACKET_SIZE, MALLOC_CAP_SPIRAM);
  }
  if (!s_ctrl_packet_buf) {
    s_ctrl_packet_buf = malloc(MAX_RTP_PACKET_SIZE);
  }
  uint8_t *packet = s_ctrl_packet_buf;
  if (!packet) {
    ESP_LOGE(TAG, "Failed to allocate control packet buffer");
    state->control_task_handle = NULL;
    vTaskDeleteWithCaps(NULL);
    return;
  }
  struct sockaddr_in src_addr;
  socklen_t addr_len = sizeof(src_addr);

  while (stream->running) {
    ssize_t len = recvfrom(state->control_socket, packet, MAX_RTP_PACKET_SIZE,
                           0, (struct sockaddr *)&src_addr, &addr_len);

    if (len < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      if (stream->running) {
        ESP_LOGE(TAG, "control recvfrom error: %d", errno);
      }
      break;
    }

    if (len < 2) {
      continue;
    }

    uint8_t packet_type = packet[1] & 0x7F;

    switch (packet_type) {
    case 0x54: // AirPlay 1 sync packet (NTP timing)
      // Layout (per shairport-sync / Apple protocol documentation):
      //   [4-7]  rtp_timestamp_less_latency  — the RTP frame PLAYING at the
      //          NTP time in [8-15].  This is the correct anchor RTP.
      //   [8-11] NTP seconds
      //   [12-15] NTP fraction
      //   [16-19] sync_rtp_timestamp — the RTP frame currently being SENT
      //           (ahead by the stream latency).  Do NOT use as anchor.
      if (len >= 20) {
        uint32_t rtp_timestamp =
            nctoh32(packet + 4); // rtp_timestamp_less_latency
        uint64_t ntp_secs = nctoh32(packet + 8);
        uint64_t ntp_frac = nctoh32(packet + 12);
        uint64_t network_time_ns =
            (ntp_secs * 1000000000ULL) + ((ntp_frac * 1000000000ULL) >> 32);
        audio_receiver_set_sync_anchor_time(0, network_time_ns, rtp_timestamp);
      }
      break;

    case 0x57: // AirPlay 2 anchor timing packet (PTP timing)
      // Format: [4] RTP frame, [8] PTP time ns, [16] RTP frame 2, [20] clock ID
      // The RTP timestamp at [4] is the frame that should play at the
      // PTP time — use it directly (matching the NTP anchor path).
      // compute_early_us handles hardware latency compensation.
      if (len >= 28) {
        uint32_t frame_1 = nctoh32(packet + 4);
        uint64_t network_time_ns = nctoh64(packet + 8);
        uint64_t clock_id = nctoh64(packet + 20);

        audio_receiver_set_sync_anchor_time(clock_id, network_time_ns, frame_1);
      }
      break;

    case 0x56: { // Retransmit response — enqueue for receiver task directly
      if (len < 8 || (size_t)len > MAX_RTP_PACKET_SIZE) {
        break;
      }
      /* Push the 0x56 outer datagram straight into the PSRAM ring instead of
         loopback sendto() into a UDP socket mbox: avoids loopback drops and
         still decodes on receiver_task (single decoder/decrypt context). */
      packet[1] = 0x56;
      if (!rx_ring_push_locked(packet, NULL, (uint16_t)len)) {
        __atomic_add_fetch(&s_rx_ring_drops, 1, __ATOMIC_RELAXED);
      }
      break;
    }

    default:
      if (len >= 4) {
        ESP_LOGD(TAG,
                 "Control packet type 0x%02X, len=%d, data=%02x %02x %02x %02x",
                 packet_type, len, packet[0], packet[1], packet[2], packet[3]);
      }
      break;
    }
  }

  state->control_task_handle = NULL;
  vTaskDeleteWithCaps(NULL);
}

static bool realtime_wait_for_tasks_stopped(audio_receiver_state_t *state,
                                            int timeout_ticks) {
  while ((state->task_handle || state->control_task_handle) &&
         timeout_ticks-- > 0) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return state->task_handle == NULL && state->control_task_handle == NULL;
}

static esp_err_t realtime_start(audio_stream_t *stream, uint16_t port) {
  audio_receiver_state_t *state = audio_stream_state(stream);
  if (stream->running) {
    ESP_LOGI(TAG, "Audio receiver already running on port %u",
             state->data_port);
    return ESP_OK;
  }
  if (state->task_handle || state->control_task_handle) {
    ESP_LOGW(TAG, "Audio receiver task still stopping, waiting");
    if (!realtime_wait_for_tasks_stopped(state, 20)) {
      ESP_LOGW(TAG, "Audio receiver task still active");
      return ESP_ERR_INVALID_STATE;
    }
  }

  state->data_socket = -1;

  int ring_cap = RX_RING_DEFAULT_CAPACITY;
  size_t ring_bytes = (size_t)ring_cap * sizeof(rx_ring_slot_t);
  s_rx_ring = (rx_ring_slot_t *)heap_caps_malloc(
      ring_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_rx_ring) {
    ring_cap = RX_RING_MIN_CAPACITY;
    ring_bytes = (size_t)ring_cap * sizeof(rx_ring_slot_t);
    s_rx_ring = (rx_ring_slot_t *)heap_caps_malloc(
        ring_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  if (!s_rx_ring) {
    ESP_LOGE(TAG, "Failed to allocate PSRAM RX packet ring");
    return ESP_ERR_NO_MEM;
  }
  s_rx_ring_cap = ring_cap;
  s_rx_head = 0;
  s_rx_tail = 0;
  __atomic_store_n(&s_rx_ring_drops, 0, __ATOMIC_RELAXED);
  s_rx_sem = xSemaphoreCreateCounting(ring_cap, 0);
  if (!s_rx_sem) {
    rx_resources_free();
    return ESP_ERR_NO_MEM;
  }

  raw_udp_open_ctx_t open_ctx = {.port = port, .bound_port = 0, .err = ERR_OK, .pcb = NULL};
  if (tcpip_callback_wait(raw_udp_open_cb, &open_ctx) != ERR_OK ||
      open_ctx.err != ERR_OK || !open_ctx.pcb) {
    ESP_LOGE(TAG, "Failed to bind raw UDP audio pcb on port %u (err=%d)", port,
             open_ctx.err);
    rx_resources_free();
    return ESP_FAIL;
  }
  s_udp_pcb = open_ctx.pcb;
  state->data_port = open_ctx.bound_port;

  ESP_LOGI(TAG,
           "Raw UDP audio bound on port %u: PSRAM RX ring %d pk (~%.1f s ALAC, "
           "%u B), bypassing 64-slot lwIP mbox",
           state->data_port, ring_cap,
           (double)ring_cap * 352.0 * 1000.0 / 44100.0, (unsigned)ring_bytes);

  if (state->control_port > 0) {
    uint16_t ctrl_bound = state->control_port;
    state->control_socket =
        socket_utils_bind_udp(state->control_port, 1, 0, &ctrl_bound);
    if (state->control_socket < 0) {
      state->control_socket = 0;
      rx_resources_free();
      return ESP_FAIL;
    }
    state->control_port = ctrl_bound;
  }

  stream->running = true;

  ESP_LOGI(TAG, "Free heap: %lu internal (largest block %lu), %lu SPIRAM",
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

  state->task_handle = NULL;
  BaseType_t task_ret = xTaskCreatePinnedToCoreWithCaps(
      receiver_task, "audio_recv", AUDIO_RECV_STACK_SIZE, stream, 14,
      &state->task_handle, AUDIO_TASK_CORE,
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  ESP_LOGI(TAG, "audio_recv: core=%d prio=14", AUDIO_TASK_CORE);
  if (task_ret != pdPASS || !state->task_handle) {
    ESP_LOGE(TAG, "Failed to create receiver task");
    if (state->control_socket > 0) {
      close(state->control_socket);
      state->control_socket = 0;
    }
    stream->running = false;
    rx_resources_free();
    return ESP_FAIL;
  }

  if (state->control_socket > 0) {
    state->control_task_handle = NULL;
    task_ret = xTaskCreatePinnedToCoreWithCaps(
        control_receiver_task, "ctrl_recv", AUDIO_CTRL_STACK_SIZE, stream, 10,
        &state->control_task_handle, AUDIO_TASK_CORE,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "ctrl_recv: core=%d prio=10", AUDIO_TASK_CORE);
    if (task_ret != pdPASS || !state->control_task_handle) {
      ESP_LOGE(TAG, "Failed to create control receiver task");
      close(state->control_socket);
      state->control_socket = 0;
      stream->running = false;
      if (s_rx_sem) {
        xSemaphoreGive(s_rx_sem);
      }
      realtime_wait_for_tasks_stopped(state, 20);
      if (!state->task_handle && !state->control_task_handle) {
        rx_resources_free();
      }
      return ESP_FAIL;
    }
  }

  return ESP_OK;
}

static void realtime_stop(audio_stream_t *stream) {
  audio_receiver_state_t *state = audio_stream_state(stream);
  if (!stream->running && !state->task_handle && !state->control_task_handle) {
    if (s_udp_pcb || s_rx_ring || s_rx_sem) {
      rx_resources_free();
    }
    return;
  }

  stream->running = false;

  /* Stop the network producer first, then wake receiver_task off the ring. */
  raw_udp_close();

  if (state->control_socket > 0) {
    close(state->control_socket);
    state->control_socket = 0;
  }
  if (s_rx_sem) {
    xSemaphoreGive(s_rx_sem);
  }

  if (!realtime_wait_for_tasks_stopped(state, 20)) {
    ESP_LOGW(TAG, "Audio receiver task did not exit within timeout");
  } else {
    rx_resources_free();
  }
}

static uint16_t realtime_get_port(audio_stream_t *stream) {
  audio_receiver_state_t *state = audio_stream_state(stream);
  return state->data_port;
}

static bool realtime_is_running(audio_stream_t *stream) {
  return stream->running;
}

static void realtime_destroy(audio_stream_t *stream) {
  if (!stream) {
    return;
  }

  realtime_stop(stream);
  audio_receiver_state_t *state = audio_stream_state(stream);
  if (state->task_handle || state->control_task_handle) {
    ESP_LOGW(TAG, "Leaking realtime stream because task shutdown timed out");
    return;
  }
  free(stream);
}

const audio_stream_ops_t audio_stream_realtime_ops = {
    .start = realtime_start,
    .stop = realtime_stop,
    .receive_packet = NULL,
    .decrypt_payload = NULL,
    .get_port = realtime_get_port,
    .is_running = realtime_is_running,
    .destroy = realtime_destroy};
