#pragma once

#ifdef USE_ESP32
#ifndef USE_I2S_LEGACY

#include "esphome/core/component.h"
#include "esphome/components/i2s_audio/i2s_audio.h"

#ifdef USE_AUDIO_DAC
#include "esphome/components/audio_dac/audio_dac.h"
#endif

#include <string>

extern "C" {
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/err.h"
#include "FLAC/stream_decoder.h"
#include "opus.h"
#include "player.h"
#include "snapcast.h"
#include "snapcast_protocol_parser.h"
struct netconn;
struct netbuf;
}

namespace esphome {
namespace snapcast_native {

// Mirrors upstream main.c's snapcastSetting_t (not exported by any header)
struct SnapcastSettingLocal {
  playerSetting_t player_setting;
  bool muted;
  uint32_t volume;
};

// ESPHome glue around CarlosDerSeher/snapclient's lightsnapcast + player.
// ESPHome owns Wi-Fi, NVS, API and OTA; only the Snapcast protocol decoder
// and player are used from upstream.
class SnapcastNativeComponent : public Component, public i2s_audio::I2SAudioOut {
 public:
  void setup() override;
  void loop() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  void set_config(std::string name, std::string host, uint16_t port) {
    this->name_ = std::move(name);
    this->host_ = std::move(host);
    this->port_ = port;
  }
  void set_dout_pin(int pin) { this->dout_pin_ = pin; }
#ifdef USE_AUDIO_DAC
  void set_audio_dac(audio_dac::AudioDac *dac) { this->audio_dac_ = dac; }
#endif

 protected:
  static void http_task_trampoline_(void *arg);
  void http_task_();

  // Byte source for snapcast_protocol_parser_t
  static int get_byte_cb_(void *ctx, char *buffer);
  int ensure_byte_();
  int receive_data_();
  int fill_buffer_();
  void before_receive_();
  void send_time_sync_();

  bool connect_();
  bool send_hello_();
  int process_data_();
  void cleanup_connection_();

  void handle_wire_chunk_(codec_type_t codec, playerSetting_t *sc_set,
                          wire_chunk_message_t *wire_chnk);
  void codec_header_received_(char *payload, uint32_t len, codec_type_t codec,
                              playerSetting_t *sc_set);
  void server_settings_received_(server_settings_message_t *msg,
                                 SnapcastSettingLocal *sc_set, bool playing);
  void time_sync_received_(base_message_t *base, time_message_t *time_msg);

  // FLAC C callbacks
  static FLAC__StreamDecoderReadStatus flac_read_cb_(
      const FLAC__StreamDecoder *decoder, FLAC__byte buffer[], size_t *bytes,
      void *client_data);
  static FLAC__StreamDecoderWriteStatus flac_write_cb_(
      const FLAC__StreamDecoder *decoder, const FLAC__Frame *frame,
      const FLAC__int32 *const buffer[], void *client_data);
  static void flac_metadata_cb_(const FLAC__StreamDecoder *decoder,
                                const FLAC__StreamMetadata *metadata,
                                void *client_data);
  static void flac_error_cb_(const FLAC__StreamDecoder *decoder,
                             FLAC__StreamDecoderErrorStatus status,
                             void *client_data);

  // Callbacks into upstream player
  static void player_mute_cb_(bool mute);
  static void player_state_cb_(bool paused);
  static bool i2s_lock_cb_(bool lock, TickType_t wait);

  void apply_mute_(bool mute);
  void apply_volume_(int volume);

  std::string name_{};
  std::string host_{};
  uint16_t port_{1704};
  int dout_pin_{I2S_GPIO_UNUSED};
#ifdef USE_AUDIO_DAC
  audio_dac::AudioDac *audio_dac_{nullptr};
#endif

  struct netconn *netconn_{nullptr};
  struct netbuf *netbuf_{nullptr};
  char *buf_start_{nullptr};
  uint16_t buf_len_{0};
  bool first_receive_{true};
  bool first_netbuf_processed_{false};
  int netbuf_rc_{ERR_OK};

  FLAC__StreamDecoder *flac_decoder_{nullptr};
  OpusDecoder *opus_decoder_{nullptr};
  decoderData_t decoder_chunk_{};
  decoderData_t pcm_chunk_{};  // FLAC decoded PCM output (outData / bytes)
  size_t pcm_capacity_{0};
  pcm_chunk_message_t *pcm_data_{nullptr};
  bool is_cached_chunk_{false};
  uint32_t cached_blocks_{0};
  uint32_t chk_in_frames_sent_{0};
  SnapcastSettingLocal sc_set_{};
  codec_type_t codec_{NONE};
  bool received_codec_header_{false};
  bool playing_{false};
  bool paused_{false};
  bool muted_{true};
  int volume_{100};

  int64_t last_time_sync_{0};
  int64_t last_time_sync_sent_{0};
  uint64_t timeout_us_{10000};
  int id_counter_{0};
  SemaphoreHandle_t id_mutex_{nullptr};

  static SnapcastNativeComponent *instance_;
};

}  // namespace snapcast_native
}  // namespace esphome

#endif
#endif
