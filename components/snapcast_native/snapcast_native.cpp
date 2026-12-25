#ifdef USE_ESP32
#ifndef USE_I2S_LEGACY

#include "snapcast_native.h"

#include "esphome/core/log.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/api.h"
#include "lwip/ip_addr.h"
#include "settings_manager.h"

#include <cstdlib>
#include <cstring>

namespace esphome {
namespace snapcast_native {

static const char *const TAG = "SCNATIVE";
static const char *const VERSION_STRING = "0.0.4-ESPHome";
static const uint64_t FAST_SYNC_LATENCY_BUF = 10000;      // us
static const uint64_t NORMAL_SYNC_LATENCY_BUF = 1000000;  // us
static const int HTTP_TASK_PRIORITY = 17;

SnapcastNativeComponent *SnapcastNativeComponent::instance_ = nullptr;

// Upstream uses a binary semaphore (no task ownership) because lock_i2s(true)
// and lock_i2s(false) are called from different tasks. ESPHome's Mutex asserts
// on cross-task unlock, so it cannot be used here.
static SemaphoreHandle_t s_i2s_sem = nullptr;

void SnapcastNativeComponent::setup() {
  instance_ = this;
  ESP_LOGI(TAG, "Starting native Snapcast client for %s:%u", this->host_.c_str(),
           this->port_);

  settings_manager_init();
  settings_set_mdns_enabled(false);
  settings_set_server_host(this->host_.c_str());
  settings_set_server_port(this->port_);
  if (!this->name_.empty()) {
    settings_set_hostname(this->name_.c_str());
  }

  this->id_mutex_ = xSemaphoreCreateMutex();
  s_i2s_sem = xSemaphoreCreateBinary();
  if (s_i2s_sem != nullptr) {
    xSemaphoreGive(s_i2s_sem);
  }
  auto pin_cfg = this->parent_->get_pin_config();
  pin_cfg.dout = (gpio_num_t) this->dout_pin_;
  int ret = init_player(pin_cfg, this->parent_->get_port(),
                        &SnapcastNativeComponent::player_mute_cb_,
                        &SnapcastNativeComponent::player_state_cb_,
                        &SnapcastNativeComponent::i2s_lock_cb_);
  if (ret != 0) {
    ESP_LOGE(TAG, "init_player failed: %d", ret);
    this->mark_failed();
    return;
  }

  xTaskCreatePinnedToCore(&SnapcastNativeComponent::http_task_trampoline_,
                          "snap_nat", 15 * 1024, this, HTTP_TASK_PRIORITY,
                          nullptr, 1);
}

void SnapcastNativeComponent::loop() {}

void SnapcastNativeComponent::http_task_trampoline_(void *arg) {
  static_cast<SnapcastNativeComponent *>(arg)->http_task_();
}

bool SnapcastNativeComponent::i2s_lock_cb_(bool lock, TickType_t wait) {
  if (s_i2s_sem == nullptr) {
    return false;
  }
  if (lock) {
    return xSemaphoreTake(s_i2s_sem, wait) == pdTRUE;
  }
  return xSemaphoreGive(s_i2s_sem) == pdTRUE;
}

void SnapcastNativeComponent::player_mute_cb_(bool mute) {
  if (instance_ != nullptr) {
    instance_->apply_mute_(mute);
  }
}

void SnapcastNativeComponent::player_state_cb_(bool paused) {
  if (instance_ != nullptr) {
    instance_->paused_ = paused;
  }
}

void SnapcastNativeComponent::apply_mute_(bool mute) {
#ifdef USE_AUDIO_DAC
  if (this->audio_dac_ != nullptr) {
    if (mute) {
      this->audio_dac_->set_mute_on();
    } else {
      this->audio_dac_->set_mute_off();
    }
  }
#endif
  ESP_LOGD(TAG, "Mute: %s", mute ? "ON" : "OFF");
}

void SnapcastNativeComponent::apply_volume_(int volume) {
#ifdef USE_AUDIO_DAC
  if (this->audio_dac_ != nullptr) {
    this->audio_dac_->set_volume(static_cast<float>(volume) / 100.0f);
  }
#endif
  ESP_LOGD(TAG, "Volume: %d", volume);
}

/* ---------------- Connection ---------------- */

bool SnapcastNativeComponent::connect_() {
  ip_addr_t remote_ip{};
  if (ipaddr_aton(this->host_.c_str(), &remote_ip) == 0) {
    ESP_LOGE(TAG, "Invalid server IP: %s", this->host_.c_str());
    return false;
  }

  this->netconn_ = netconn_new(NETCONN_TCP);
  if (this->netconn_ == nullptr) {
    ESP_LOGW(TAG, "can't create netconn");
    return false;
  }

  err_t rc = netconn_connect(this->netconn_, &remote_ip, this->port_);
  if (rc != ERR_OK) {
    ESP_LOGW(TAG, "can't connect to %s:%u, err %d", this->host_.c_str(),
             this->port_, rc);
    netconn_delete(this->netconn_);
    this->netconn_ = nullptr;
    return false;
  }

  netconn_set_recvtimeout(this->netconn_, 1000);
  this->first_receive_ = true;
  this->first_netbuf_processed_ = false;
  this->netbuf_ = nullptr;
  this->buf_start_ = nullptr;
  this->buf_len_ = 0;
  this->netbuf_rc_ = ERR_OK;
  ESP_LOGI(TAG, "connected to %s:%u", this->host_.c_str(), this->port_);
  return true;
}

void SnapcastNativeComponent::cleanup_connection_() {
  if (this->netconn_ != nullptr) {
    netconn_close(this->netconn_);
    netconn_delete(this->netconn_);
    this->netconn_ = nullptr;
  }
  if (this->netbuf_ != nullptr) {
    netbuf_delete(this->netbuf_);
    this->netbuf_ = nullptr;
  }
  this->buf_start_ = nullptr;
  this->buf_len_ = 0;
  this->first_receive_ = true;

  if (this->flac_decoder_ != nullptr) {
    FLAC__stream_decoder_finish(this->flac_decoder_);
    FLAC__stream_decoder_delete(this->flac_decoder_);
    this->flac_decoder_ = nullptr;
  }
  if (this->opus_decoder_ != nullptr) {
    opus_decoder_destroy(this->opus_decoder_);
    this->opus_decoder_ = nullptr;
  }
  if (this->decoder_chunk_.inData != nullptr) {
    free(this->decoder_chunk_.inData);
    this->decoder_chunk_.inData = nullptr;
  }
  if (this->decoder_chunk_.outData != nullptr) {
    free(this->decoder_chunk_.outData);
    this->decoder_chunk_.outData = nullptr;
  }
  this->decoder_chunk_.bytes = 0;
  this->received_codec_header_ = false;
  this->codec_ = NONE;
  this->chk_in_frames_sent_ = 0;
  this->timeout_us_ = FAST_SYNC_LATENCY_BUF;
}

void SnapcastNativeComponent::send_time_sync_() {
  if (this->netconn_ == nullptr) {
    return;
  }

  uint8_t p_pkt[BASE_MESSAGE_SIZE + TIME_MESSAGE_SIZE];
  memset(p_pkt, 0, sizeof(p_pkt));

  base_message_t base{};
  base.type = SNAPCAST_MESSAGE_TIME;
  xSemaphoreTake(this->id_mutex_, portMAX_DELAY);
  base.id = this->id_counter_++;
  xSemaphoreGive(this->id_mutex_);
  base.refersTo = 0;
  int64_t now = esp_timer_get_time();
  base.sent.sec = now / 1000000;
  base.sent.usec = now - base.sent.sec * 1000000;
  base.size = TIME_MESSAGE_SIZE;

  if (base_message_serialize(&base, reinterpret_cast<char *>(p_pkt),
                             BASE_MESSAGE_SIZE)) {
    ESP_LOGW(TAG, "Failed to serialize time sync");
    return;
  }

  // NETCONN_COPY: lwIP copies p_pkt before this stack frame is gone.
  err_t rc = netconn_write(this->netconn_, p_pkt, sizeof(p_pkt), NETCONN_COPY);
  if (rc != ERR_OK) {
    ESP_LOGW(TAG, "error writing time sync: %d", rc);
  }
}

void SnapcastNativeComponent::before_receive_() {
  int64_t now = esp_timer_get_time();
  if (this->received_codec_header_ &&
      (now - this->last_time_sync_sent_) >=
          static_cast<int64_t>(this->timeout_us_)) {
    this->send_time_sync_();
    this->last_time_sync_sent_ = now;
  }
}

int SnapcastNativeComponent::receive_data_() {
  if (!this->first_receive_ && this->netbuf_ != nullptr) {
    netbuf_delete(this->netbuf_);
    this->netbuf_ = nullptr;
    this->buf_start_ = nullptr;
    this->buf_len_ = 0;
  }
  this->first_receive_ = false;

  while (true) {
    this->before_receive_();
    err_t rc = netconn_recv(this->netconn_, &this->netbuf_);
    if (rc != ERR_OK) {
      if (rc == ERR_CONN) {
        return -1;
      }
      if (rc == ERR_TIMEOUT) {
        continue;
      }
      ESP_LOGW(TAG, "netconn_recv err %d", rc);
      if (this->netbuf_ != nullptr) {
        netbuf_delete(this->netbuf_);
        this->netbuf_ = nullptr;
      }
      this->buf_start_ = nullptr;
      this->buf_len_ = 0;
      continue;
    }
    break;
  }
  return 0;
}

int SnapcastNativeComponent::fill_buffer_() {
  while (true) {
    if (!this->first_netbuf_processed_) {
      netbuf_first(this->netbuf_);
      this->first_netbuf_processed_ = true;
    } else if (netbuf_next(this->netbuf_) < 0) {
      return -1;  // no more pbufs in this netbuf
    }
    this->netbuf_rc_ = netbuf_data(
        this->netbuf_, reinterpret_cast<void **>(&this->buf_start_),
        &this->buf_len_);
    if (this->netbuf_rc_ == ERR_OK) {
      if (this->buf_len_ > 0) {
        return 0;
      }
      continue;  // empty pbuf, try next
    }
    return -1;
  }
}

int SnapcastNativeComponent::ensure_byte_() {
  // Mirror upstream connection_ensure_byte(): iterate EVERY pbuf in the
  // current netbuf via netbuf_next() before deleting it and fetching another.
  // Deleting early silently drops bytes from multi-pbuf TCP segments,
  // corrupting the FLAC stream.
  while (true) {
    if (this->buf_start_ != nullptr && this->buf_len_ > 0) {
      return 0;
    }
    if (this->netbuf_ != nullptr && !this->first_receive_) {
      if (this->fill_buffer_() == 0) {
        return 0;
      }
      netbuf_delete(this->netbuf_);
      this->netbuf_ = nullptr;
      this->buf_start_ = nullptr;
      this->buf_len_ = 0;
      this->first_receive_ = true;
    }
    if (this->receive_data_() != 0) {
      return -1;
    }
    this->first_netbuf_processed_ = false;
  }
}

int SnapcastNativeComponent::get_byte_cb_(void *ctx, char *buffer) {
  auto *self = static_cast<SnapcastNativeComponent *>(ctx);
  if (self->ensure_byte_() != 0) {
    return -1;
  }
  *buffer = *self->buf_start_;
  self->buf_start_++;
  self->buf_len_--;
  return 0;
}

/* ---------------- Hello ---------------- */

bool SnapcastNativeComponent::send_hello_() {
  uint8_t base_mac[6];
  esp_read_mac(base_mac, ESP_MAC_WIFI_STA);
  char mac_address[18];
  snprintf(mac_address, sizeof(mac_address), "%02X:%02X:%02X:%02X:%02X:%02X",
           base_mac[0], base_mac[1], base_mac[2], base_mac[3], base_mac[4],
           base_mac[5]);

  hello_message_t hello{};
  hello.mac = mac_address;
  hello.hostname = const_cast<char *>(this->name_.c_str());
  hello.version = const_cast<char *>(VERSION_STRING);
  hello.client_name = const_cast<char *>("libsnapcast");
  hello.os = const_cast<char *>("esphome");
  hello.arch = const_cast<char *>("xtensa");
  hello.instance = 1;
  hello.id = mac_address;
  hello.protocol_version = 2;

  size_t hello_size = 0;
  char *hello_serialized = hello_message_serialize(&hello, &hello_size);
  if (hello_serialized == nullptr) {
    ESP_LOGE(TAG, "Failed to serialize hello");
    return false;
  }

  base_message_t base{};
  base.type = SNAPCAST_MESSAGE_HELLO;
  xSemaphoreTake(this->id_mutex_, portMAX_DELAY);
  base.id = this->id_counter_++;
  xSemaphoreGive(this->id_mutex_);
  int64_t now = esp_timer_get_time();
  base.sent.sec = now / 1000000;
  base.sent.usec = now - base.sent.sec * 1000000;
  base.size = static_cast<uint32_t>(hello_size);

  // Base header goes in its own buffer — writing it into hello_serialized
  // would overwrite the start of the JSON payload.
  char base_buf[BASE_MESSAGE_SIZE];
  int rc = base_message_serialize(&base, base_buf, BASE_MESSAGE_SIZE);
  if (rc == 0) {
    rc = netconn_write(this->netconn_, base_buf, BASE_MESSAGE_SIZE,
                       NETCONN_COPY);
    if (rc == ERR_OK) {
      rc = netconn_write(this->netconn_, hello_serialized, hello_size,
                         NETCONN_COPY);
    }
  }
  free(hello_serialized);
  if (rc != 0 && rc != ERR_OK) {
    ESP_LOGW(TAG, "Failed to send hello: %d", rc);
    return false;
  }
  ESP_LOGI(TAG, "sent hello message (%u bytes JSON)", (unsigned) hello_size);
  return true;
}

/* ---------------- FLAC callbacks ---------------- */

FLAC__StreamDecoderReadStatus SnapcastNativeComponent::flac_read_cb_(
    const FLAC__StreamDecoder *decoder, FLAC__byte buffer[], size_t *bytes,
    void *client_data) {
  (void) decoder;
  (void) client_data;
  auto *self = instance_;
  if (self == nullptr || self->decoder_chunk_.inData == nullptr) {
    return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
  }
  if (self->decoder_chunk_.bytes <= 0) {
    return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
  }
  self->is_cached_chunk_ = false;
  if (self->decoder_chunk_.bytes <= *bytes) {
    memcpy(buffer, self->decoder_chunk_.inData, self->decoder_chunk_.bytes);
    *bytes = self->decoder_chunk_.bytes;
    free(self->decoder_chunk_.inData);
    self->decoder_chunk_.inData = nullptr;
    self->decoder_chunk_.bytes = 0;
  } else {
    memcpy(buffer, self->decoder_chunk_.inData, *bytes);
    memmove(self->decoder_chunk_.inData,
            self->decoder_chunk_.inData + *bytes,
            self->decoder_chunk_.bytes - *bytes);
    self->decoder_chunk_.bytes -= *bytes;
    self->decoder_chunk_.inData = static_cast<uint8_t *>(
        realloc(self->decoder_chunk_.inData, self->decoder_chunk_.bytes));
  }
  return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
}

FLAC__StreamDecoderWriteStatus SnapcastNativeComponent::flac_write_cb_(
    const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[], void *client_data) {
  (void) decoder;
  auto *self = instance_;
  auto *sc = static_cast<playerSetting_t *>(client_data);
  if (self == nullptr || sc == nullptr || buffer[0] == nullptr ||
      buffer[1] == nullptr) {
    return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
  }
  size_t bytes = frame->header.blocksize * frame->header.channels *
                 frame->header.bits_per_sample / 8;
  if (self->is_cached_chunk_) {
    self->cached_blocks_ += frame->header.blocksize;
  }
  size_t needed = self->pcm_chunk_.bytes + bytes;
  if (needed > self->pcm_capacity_) {
    size_t new_cap = self->pcm_capacity_ ? self->pcm_capacity_ * 2 : 8192;
    while (new_cap < needed) {
      new_cap *= 2;
    }
    uint8_t *pcm = static_cast<uint8_t *>(
        realloc(self->pcm_chunk_.outData, new_cap));
    if (pcm == nullptr) {
      return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    self->pcm_chunk_.outData = pcm;
    self->pcm_capacity_ = new_cap;
  }
  for (size_t i = 0; i < frame->header.blocksize; i++) {
    self->pcm_chunk_.outData[self->pcm_chunk_.bytes + 4 * i] =
        static_cast<uint8_t>(buffer[0][i]);
    self->pcm_chunk_.outData[self->pcm_chunk_.bytes + 4 * i + 1] =
        static_cast<uint8_t>(buffer[0][i] >> 8);
    self->pcm_chunk_.outData[self->pcm_chunk_.bytes + 4 * i + 2] =
        static_cast<uint8_t>(buffer[1][i]);
    self->pcm_chunk_.outData[self->pcm_chunk_.bytes + 4 * i + 3] =
        static_cast<uint8_t>(buffer[1][i] >> 8);
  }
  self->pcm_chunk_.bytes += bytes;
  sc->chkInFrames = frame->header.blocksize;
  return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

void SnapcastNativeComponent::flac_metadata_cb_(
    const FLAC__StreamDecoder *decoder,
    const FLAC__StreamMetadata *metadata, void *client_data) {
  (void) decoder;
  auto *sc = static_cast<playerSetting_t *>(client_data);
  if (metadata->type == FLAC__METADATA_TYPE_STREAMINFO) {
    sc->sr = metadata->data.stream_info.sample_rate;
    sc->ch = metadata->data.stream_info.channels;
    sc->bits = static_cast<i2s_data_bit_width_t>(
        metadata->data.stream_info.bits_per_sample);
    ESP_LOGI(TAG, "fLaC sampleformat: %ld:%d:%d", sc->sr, sc->bits, sc->ch);
  }
}

void SnapcastNativeComponent::flac_error_cb_(
    const FLAC__StreamDecoder *decoder, FLAC__StreamDecoderErrorStatus status,
    void *client_data) {
  (void) decoder;
  (void) client_data;
  ESP_LOGE(TAG, "FLAC error: %s", FLAC__StreamDecoderErrorStatusString[status]);
}

/* ---------------- Message handlers ---------------- */

void SnapcastNativeComponent::codec_header_received_(
    char *payload, uint32_t len, codec_type_t codec, playerSetting_t *sc_set) {
  if (this->flac_decoder_ != nullptr) {
    FLAC__stream_decoder_finish(this->flac_decoder_);
    FLAC__stream_decoder_delete(this->flac_decoder_);
    this->flac_decoder_ = nullptr;
  }
  if (this->opus_decoder_ != nullptr) {
    opus_decoder_destroy(this->opus_decoder_);
    this->opus_decoder_ = nullptr;
  }
  this->chk_in_frames_sent_ = 0;

  if (codec == OPUS) {
    uint16_t channels;
    uint32_t rate;
    uint16_t bits;
    memcpy(&rate, payload + 4, sizeof(rate));
    memcpy(&bits, payload + 8, sizeof(bits));
    memcpy(&channels, payload + 10, sizeof(channels));
    sc_set->bits = static_cast<i2s_data_bit_width_t>(bits);
    sc_set->ch = channels;
    sc_set->sr = rate;
    int error = 0;
    this->opus_decoder_ = opus_decoder_create(rate, channels, &error);
    if (error != 0) {
      ESP_LOGE(TAG, "Failed to create opus decoder: %d", error);
      return;
    }
    ESP_LOGI(TAG, "Opus sampleformat: %lu:%u:%u", rate, bits, channels);
  } else if (codec == FLAC) {
    if (this->decoder_chunk_.inData != nullptr) {
      free(this->decoder_chunk_.inData);
    }
    this->decoder_chunk_.inData = static_cast<uint8_t *>(malloc(len));
    if (this->decoder_chunk_.inData == nullptr) {
      ESP_LOGE(TAG, "Failed to allocate codec header");
      return;
    }
    memcpy(this->decoder_chunk_.inData, payload, len);
    this->decoder_chunk_.bytes = len;
    this->decoder_chunk_.outData = nullptr;
    this->decoder_chunk_.type = SNAPCAST_MESSAGE_CODEC_HEADER;

    this->flac_decoder_ = FLAC__stream_decoder_new();
    if (this->flac_decoder_ == nullptr) {
      ESP_LOGE(TAG, "Failed to create FLAC decoder");
      return;
    }
    auto status = FLAC__stream_decoder_init_stream(
        this->flac_decoder_, &SnapcastNativeComponent::flac_read_cb_, nullptr,
        nullptr, nullptr, nullptr, &SnapcastNativeComponent::flac_write_cb_,
        &SnapcastNativeComponent::flac_metadata_cb_,
        &SnapcastNativeComponent::flac_error_cb_, sc_set);
    if (status != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
      ESP_LOGE(TAG, "FLAC init error: %s",
               FLAC__StreamDecoderInitStatusString[status]);
      return;
    }
    FLAC__stream_decoder_process_until_end_of_metadata(this->flac_decoder_);
  } else if (codec == PCM) {
    uint16_t channels;
    uint32_t rate;
    uint16_t bits;
    memcpy(&channels, payload + 22, sizeof(channels));
    memcpy(&rate, payload + 24, sizeof(rate));
    memcpy(&bits, payload + 34, sizeof(bits));
    sc_set->bits = static_cast<i2s_data_bit_width_t>(bits);
    sc_set->ch = channels;
    sc_set->sr = rate;
    ESP_LOGI(TAG, "pcm sampleformat: %ld:%d:%d", sc_set->sr, sc_set->bits,
             sc_set->ch);
  } else {
    ESP_LOGW(TAG, "Unsupported codec %d", codec);
    return;
  }

  if (player_send_snapcast_setting(sc_set) != pdPASS) {
    ESP_LOGW(TAG, "Failed to notify player about codec");
  }
}

void SnapcastNativeComponent::handle_wire_chunk_(
    codec_type_t codec, playerSetting_t *sc_set,
    wire_chunk_message_t *wire_chnk) {
  if (codec == FLAC) {
    // A 20ms FLAC chunk is a few KB; an implausibly large size means the
    // byte stream desynced. Do not hand it to the FLAC bitreader (frame_sync_
    // would scan garbage for seconds and trip the Task wdt).
    if (this->decoder_chunk_.inData == nullptr ||
        this->decoder_chunk_.bytes == 0 ||
        this->decoder_chunk_.bytes > 65536) {
      ESP_LOGW(TAG, "Dropping implausible FLAC chunk: %u bytes",
               (unsigned) this->decoder_chunk_.bytes);
      free(this->decoder_chunk_.inData);
      this->decoder_chunk_.inData = nullptr;
      this->decoder_chunk_.bytes = 0;
      return;
    }
    // Every FLAC wire chunk begins on a frame boundary (14-bit sync 0x3FFE).
    // Reject corrupted chunks before feeding the bitreader: frame_sync_ could
    // otherwise scan garbage for >5s and trip the Task wdt.
    if ((this->decoder_chunk_.inData[0] != 0xFF) ||
        ((this->decoder_chunk_.inData[1] & 0xFE) != 0xF8)) {
      ESP_LOGW(TAG, "FLAC sync lost, dropping chunk (%u bytes)",
               (unsigned) this->decoder_chunk_.bytes);
      free(this->decoder_chunk_.inData);
      this->decoder_chunk_.inData = nullptr;
      this->decoder_chunk_.bytes = 0;
      return;
    }
    this->is_cached_chunk_ = true;
    this->cached_blocks_ = 0;
    int64_t decode_start = esp_timer_get_time();
    uint32_t decode_iters = 0;
    while (this->decoder_chunk_.bytes > 0) {
      if (++decode_iters > 512 ||
          (esp_timer_get_time() - decode_start) > 1000000) {
        ESP_LOGW(TAG, "FLAC decode guard: %u bytes left after %u iters",
                 (unsigned) this->decoder_chunk_.bytes, decode_iters);
        break;
      }
      if (FLAC__stream_decoder_process_single(this->flac_decoder_) == 0) {
        ESP_LOGW(TAG, "FLAC process_single failed");
        break;
      }
    }
    if (this->cached_blocks_ > 0 && sc_set->sr != 0) {
      uint64_t diff_us = 1000000ULL * this->cached_blocks_ / sc_set->sr;
      uint64_t ts = 1000000ULL * wire_chnk->timestamp.sec +
                    wire_chnk->timestamp.usec;
      ts = ts - diff_us;
      wire_chnk->timestamp.sec = ts / 1000000ULL;
      wire_chnk->timestamp.usec = ts % 1000000ULL;
    }
    pcm_chunk_message_t *new_chunk = nullptr;
    int32_t ret = allocate_pcm_chunk_memory(&new_chunk, this->pcm_chunk_.bytes);
    sc_set->chkInFrames =
        FLAC__stream_decoder_get_blocksize(this->flac_decoder_);
    if (this->chk_in_frames_sent_ != sc_set->chkInFrames) {
      player_send_snapcast_setting(sc_set);
      this->chk_in_frames_sent_ = sc_set->chkInFrames;
    }
    if (ret == 0 && new_chunk != nullptr && new_chunk->fragment->payload) {
      uint32_t frames =
          this->pcm_chunk_.bytes / (sc_set->ch * (sc_set->bits / 8));
      uint32_t offset = 0;
      for (uint32_t i = 0; i < frames; i++) {
        uint32_t sample;
        memcpy(&sample, &this->pcm_chunk_.outData[offset], sizeof(uint32_t));
        memcpy(&new_chunk->fragment->payload[offset], &sample,
               sizeof(uint32_t));
        offset += sizeof(uint32_t);
      }
      new_chunk->timestamp = wire_chnk->timestamp;
      insert_pcm_chunk(new_chunk);
    } else if (new_chunk != nullptr) {
      free_pcm_chunk(new_chunk);
    }
    free(this->pcm_chunk_.outData);
    this->pcm_chunk_.outData = nullptr;
    this->pcm_chunk_.bytes = 0;
    this->pcm_capacity_ = 0;
    if (this->decoder_chunk_.inData != nullptr) {
      free(this->decoder_chunk_.inData);
      this->decoder_chunk_.inData = nullptr;
      this->decoder_chunk_.bytes = 0;
    }
  } else if (codec == OPUS) {
    int samples_per_frame = opus_packet_get_samples_per_frame(
        this->decoder_chunk_.inData, sc_set->sr);
    if (samples_per_frame < 0) {
      return;
    }
    sc_set->chkInFrames = samples_per_frame;
    size_t bytes = samples_per_frame * (sc_set->ch * (sc_set->bits >> 3));
    opus_int16 *audio = static_cast<opus_int16 *>(malloc(bytes));
    if (audio == nullptr) {
      return;
    }
    int frame_size =
        opus_decode(this->opus_decoder_, this->decoder_chunk_.inData,
                    this->decoder_chunk_.bytes, audio, samples_per_frame, 0);
    free(this->decoder_chunk_.inData);
    this->decoder_chunk_.inData = nullptr;
    if (frame_size < 0) {
      free(audio);
      return;
    }
    if (this->chk_in_frames_sent_ != sc_set->chkInFrames) {
      player_send_snapcast_setting(sc_set);
      this->chk_in_frames_sent_ = sc_set->chkInFrames;
    }
    pcm_chunk_message_t *new_chunk = nullptr;
    if (allocate_pcm_chunk_memory(&new_chunk, bytes) == 0 &&
        new_chunk->fragment->payload) {
      uint32_t cnt = 0;
      for (size_t i = 0; i < bytes; i += 4) {
        uint32_t sample = (((uint32_t) audio[cnt] << 16) & 0xFFFF0000) |
                          (((uint32_t) audio[cnt + 1]) & 0x0000FFFF);
        memcpy(&new_chunk->fragment->payload[i], &sample, sizeof(uint32_t));
        cnt += 2;
      }
      new_chunk->timestamp = wire_chnk->timestamp;
      insert_pcm_chunk(new_chunk);
    } else if (new_chunk != nullptr) {
      free_pcm_chunk(new_chunk);
    }
    free(audio);
  } else if (codec == PCM) {
    size_t decoded_size = wire_chnk->size;
    sc_set->chkInFrames =
        decoded_size / ((size_t) sc_set->ch * (size_t) (sc_set->bits / 8));
    if (this->chk_in_frames_sent_ != sc_set->chkInFrames) {
      player_send_snapcast_setting(sc_set);
      this->chk_in_frames_sent_ = sc_set->chkInFrames;
    }
    if (this->pcm_data_ != nullptr) {
      this->pcm_data_->timestamp = wire_chnk->timestamp;
      insert_pcm_chunk(this->pcm_data_);
      this->pcm_data_ = nullptr;
    }
    free(this->decoder_chunk_.inData);
    this->decoder_chunk_.inData = nullptr;
  }
}

void SnapcastNativeComponent::server_settings_received_(
    server_settings_message_t *msg, SnapcastSettingLocal *sc_set,
    bool playing) {
  ESP_LOGI(TAG, "Buffer length: %ld, Latency: %ld, Mute: %d, Volume: %lu",
           msg->buffer_ms, msg->latency, msg->muted, msg->volume);
  if (playing && sc_set->muted != msg->muted) {
    this->muted_ = msg->muted;
    this->apply_mute_(msg->muted);
  }
  if (playing && sc_set->volume != msg->volume) {
    this->volume_ = msg->volume;
    this->apply_volume_(static_cast<int>(msg->volume));
  }
  sc_set->muted = msg->muted;
  sc_set->volume = msg->volume;
  if (sc_set->player_setting.cDacLat_ms != msg->latency ||
      sc_set->player_setting.buf_ms != msg->buffer_ms) {
    sc_set->player_setting.cDacLat_ms = msg->latency;
    sc_set->player_setting.buf_ms = msg->buffer_ms;
    if (playing) {
      player_send_snapcast_setting(&sc_set->player_setting);
    }
  }
}

void SnapcastNativeComponent::time_sync_received_(base_message_t *base,
                                                  time_message_t *time_msg) {
  int64_t trx = (int64_t) base->received.sec * 1000000LL + base->received.usec;
  int64_t ttx = (int64_t) base->sent.sec * 1000000LL + base->sent.usec;
  int64_t tdif = trx - ttx;
  int64_t lat = (int64_t) time_msg->latency.sec * 1000000LL +
                time_msg->latency.usec;
  int64_t diff = ((lat - tdif) / 2);

  int64_t now = esp_timer_get_time();
  if (now - this->last_time_sync_ > 60000000LL) {
    reset_latency_buffer();
    this->timeout_us_ = FAST_SYNC_LATENCY_BUF;
    if (this->netconn_ != nullptr) {
      netconn_set_recvtimeout(this->netconn_, this->timeout_us_ / 1000);
    }
  }
  // max_error is measurement uncertainty (~half client RTT), NOT the
  // absolute clock offset. Passing (tdif + lat)/2 (~5.6e11us here because
  // server uptime != ESP uptime) wrecks the Kalman filter covariance.
  int64_t max_error = (tdif > 0 ? tdif : 1000) / 2;
  if (max_error > 50000) {
    max_error = 50000;
  }
  player_latency_insert(diff, max_error, trx);
  this->last_time_sync_ = now;

  if (this->received_codec_header_) {
    bool is_full = false;
    latency_buffer_full(&is_full);
    if (is_full && this->timeout_us_ < NORMAL_SYNC_LATENCY_BUF) {
      this->timeout_us_ = NORMAL_SYNC_LATENCY_BUF;
      netconn_set_recvtimeout(this->netconn_, this->timeout_us_ / 1000);
      ESP_LOGI(TAG, "latency buffer full");
    } else if (!is_full && this->timeout_us_ > FAST_SYNC_LATENCY_BUF) {
      this->timeout_us_ = FAST_SYNC_LATENCY_BUF;
      netconn_set_recvtimeout(this->netconn_, this->timeout_us_ / 1000);
    }
  }
}

int SnapcastNativeComponent::process_data_() {
  snapcast_protocol_parser_t parser{};
  parser.get_byte_function = &SnapcastNativeComponent::get_byte_cb_;
  parser.get_byte_context = this;

  while (true) {
    base_message_t base{};
    if (parse_base_message(&parser, &base) != PARSER_OK) {
      return -1;
    }
    int64_t recv_us = esp_timer_get_time();
    base.received.sec = recv_us / 1000000;
    base.received.usec = recv_us % 1000000;

    switch (base.type) {
      case SNAPCAST_MESSAGE_WIRE_CHUNK: {
        wire_chunk_message_t wire_chnk{};
        if (!this->received_codec_header_ || this->paused_) {
          if (parser_skip_typed_message(&parser, &base) != PARSER_OK) {
            return -1;
          }
          return 0;
        }
        if (parse_wire_chunk_message(&parser, &base, this->codec_,
                                     &this->pcm_data_, &wire_chnk,
                                     &this->decoder_chunk_) != PARSER_OK) {
          return -1;
        }
        this->playing_ = true;
        this->handle_wire_chunk_(this->codec_, &this->sc_set_.player_setting,
                                 &wire_chnk);
        return 0;
      }
      case SNAPCAST_MESSAGE_CODEC_HEADER: {
        char *payload = nullptr;
        uint32_t payload_len = 0;
        auto res = parse_codec_header_message(
            &parser, &this->received_codec_header_, &this->codec_, &payload,
            &payload_len);
        if (res == PARSER_OK && payload != nullptr) {
          this->codec_header_received_(payload, payload_len,
                                       this->codec_, &this->sc_set_.player_setting);
        }
        free(payload);
        if (res != PARSER_OK) {
          return -1;
        }
        return 0;
      }
      case SNAPCAST_MESSAGE_SERVER_SETTINGS: {
        server_settings_message_t msg{};
        if (parse_sever_settings_message(&parser, &base, &msg) != PARSER_OK) {
          return -1;
        }
        this->server_settings_received_(&msg, &this->sc_set_, this->playing_);
        return 0;
      }
      case SNAPCAST_MESSAGE_TIME: {
        time_message_t time_msg{};
        if (parse_time_message(&parser, &base, &time_msg) != PARSER_OK) {
          return -1;
        }
        this->time_sync_received_(&base, &time_msg);
        return 0;
      }
      default: {
        if (parser_skip_typed_message(&parser, &base) != PARSER_OK) {
          return -1;
        }
        return 0;
      }
    }
  }
}

void SnapcastNativeComponent::http_task_() {
  while (true) {
    this->cleanup_connection_();
    xSemaphoreTake(this->id_mutex_, portMAX_DELAY);
    this->id_counter_ = 0;
    xSemaphoreGive(this->id_mutex_);
    this->last_time_sync_ = 0;
    this->last_time_sync_sent_ = 0;
    this->playing_ = false;
    this->sc_set_ = SnapcastSettingLocal{};
    this->sc_set_.player_setting.bits = I2S_DATA_BIT_WIDTH_16BIT;
    this->sc_set_.player_setting.ch = 2;
    this->sc_set_.player_setting.sr = 44100;
    this->sc_set_.muted = true;
    this->sc_set_.volume = 100;

    if (!this->connect_()) {
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    if (!this->send_hello_()) {
      this->cleanup_connection_();
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    netconn_set_recvtimeout(this->netconn_,
                            this->timeout_us_ / 1000);

    while (true) {
      if (this->process_data_() != 0) {
        break;
      }
    }
    this->cleanup_connection_();
    vTaskDelay(pdMS_TO_TICKS(1500));  // backoff before reconnect
  }
}

}  // namespace snapcast_native
}  // namespace esphome

#endif
#endif
