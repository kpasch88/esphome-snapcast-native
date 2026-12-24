# snapcast_native — ESPHome component using CarlosDerSeher/snapclient

A lightweight ESPHome wrapper around the upstream standalone Snapcast client's
`lightsnapcast` + `player` ESP-IDF components. ESPHome owns Wi-Fi, NVS, API and
OTA; upstream owns only the Snapcast protocol decoder, time filter and I2S
playback sync.

## Why this exists

The older `c-MM/esphome-snapclient` fork had several memory-safety bugs
(`NETCONN_NOCOPY` + immediate `free()` on timing packets, NULL PCM chunk
dereference, no reconnect backoff) that caused `LoadProhibited` and `Task wdt`
crashes on ESP32-S3 with recent ESPHome/ESP-IDF. Upstream
`CarlosDerSeher/snapclient` v0.0.4 has a mature protocol parser, timefilter,
pooled PCM chunks and proper reconnect backoff.

## How to use

1. Push this folder to your own GitHub repo, e.g. `kpasch88/esphome-snapcast-native`,
   keeping the `components/snapcast_native/` layout.
2. In your ESPHome YAML:
   ```yaml
   external_components:
     - source: github://kpasch88/esphome-snapcast-native@main
       components: [snapcast_native]
   ```
3. Configure `i2s_audio` and `snapcast_native`:
   ```yaml
   i2s_audio:
     i2s_bclk_pin: GPIO8
     i2s_lrclk_pin: GPIO9

   snapcast_native:
     name: "Living Room"
     hostname: 192.168.0.20   # Snapcast server IP, or omit for mDNS
     port: 1704
     i2s_dout_pin: GPIO11
     # audio_dac: my_dac      # optional
   ```

## Configuration variables

- `name` (Optional, string): client hostname reported to Snapserver. Defaults to ESPHome device name.
- `hostname` (Optional, domain): static Snapserver address. Omit to use mDNS.
- `port` (Optional, int): Snapserver streaming port. Defaults to `1704`.
- `audio_dac` (Optional, ID): an `audio_dac` component to receive volume/mute.

## Notes

- Requires ESP-IDF framework (not Arduino), ESPHome >= 2026.11.
- Recommended server settings: `codec = flac`, `chunk_ms = 20`, `buffer = 3000`.
- Pinned to upstream commit `a5b2f1ef7488c1e154aff695ba7e7cabecbef53b`.
- Verified to compile with ESPHome 2026.11.2 / ESP-IDF 5.5.5 on ESP32-S3.
