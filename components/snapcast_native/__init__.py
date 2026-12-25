from esphome import pins
import esphome.codegen as cg
from esphome.components import audio_dac, i2s_audio
from esphome.components.esp32 import (
    add_idf_component,
    add_idf_sdkconfig_option,
    include_builtin_idf_component,
)
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_NAME, CONF_PORT

CODEOWNERS = ["@kpasch88"]
DEPENDENCIES = ["esp32", "i2s_audio"]

CONF_HOSTNAME = "hostname"
CONF_AUDIO_DAC = "audio_dac"
CONF_I2S_DOUT_PIN = "i2s_dout_pin"

# Upstream CarlosDerSeher/snapclient master at time of writing
UPSTREAM_GIT_VERSION = "a5b2f1ef7488c1e154aff695ba7e7cabecbef53b"
UPSTREAM_REPO = "https://github.com/CarlosDerSeher/snapclient.git"

snapcast_native_ns = cg.esphome_ns.namespace("snapcast_native")
SnapcastNativeComponent = snapcast_native_ns.class_(
    "SnapcastNativeComponent", cg.Component, i2s_audio.I2SAudioOut
)

CONFIG_SCHEMA = cv.All(
    i2s_audio.i2s_audio_component_schema(
        SnapcastNativeComponent,
        default_sample_rate=48000,
        default_channel="stereo",
        default_bits_per_sample="16bit",
    )
    .extend(
        {
            cv.GenerateID(): cv.declare_id(SnapcastNativeComponent),
            cv.Optional(CONF_NAME): cv.string,
            cv.Optional(CONF_HOSTNAME): cv.domain,
            cv.Optional(CONF_PORT, default=1704): cv.port,
            cv.Required(CONF_I2S_DOUT_PIN): pins.internal_gpio_output_pin_number,
            cv.Optional(CONF_AUDIO_DAC): cv.use_id(audio_dac.AudioDac),
        }
    )
    .extend(cv.COMPONENT_SCHEMA),
    cv.require_framework_version(esp_idf=cv.Version(5, 1, 1)),
)


async def to_code(config):
    # cJSON used by lightsnapcast and settings_manager
    include_builtin_idf_component("json")

    # Patched upstream lightsnapcast shipped in this repo (tolerant resync
    # threshold + empty-queue hysteresis) to survive normal Wi-Fi jitter.
    add_idf_component(
        name="lightsnapcast",
        ref="main",
        repo="https://github.com/kpasch88/esphome-snapcast-native.git",
        path="idf_components/lightsnapcast",
    )
    for name, path in [
        ("libbuffer", "components/libbuffer"),
        ("libmedian", "components/libmedian"),
        ("timefilter", "components/timefilter"),
        ("opus", "components/opus"),
        ("flac", "components/flac"),
        ("settings_manager", "components/settings_manager"),
    ]:
        add_idf_component(
            name=name,
            ref=UPSTREAM_GIT_VERSION,
            repo=UPSTREAM_REPO,
            path=path,
        )

    add_idf_sdkconfig_option("CONFIG_SNAPCLIENT_USE_TIMEFILTER", True)
    add_idf_sdkconfig_option("CONFIG_USE_SAMPLE_INSERTION", True)
    add_idf_sdkconfig_option("CONFIG_FREERTOS_TASK_NOTIFICATION_ARRAY_ENTRIES", 2)
    add_idf_sdkconfig_option("CONFIG_COMPILER_OPTIMIZATION_PERF", True)
    cg.add_build_flag("-DCONFIG_SNAPCLIENT_USE_TIMEFILTER=1")
    cg.add_build_flag("-DCONFIG_USE_SAMPLE_INSERTION=1")
    cg.add_build_flag("-Wno-error=incompatible-pointer-types")

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await i2s_audio.register_i2s_audio_component(var, config)

    cg.add(var.set_config(
        config.get(CONF_NAME, ""),
        config.get(CONF_HOSTNAME, ""),
        config[CONF_PORT],
    ))
    cg.add(var.set_dout_pin(config[CONF_I2S_DOUT_PIN]))
    if audio_dac_config := config.get(CONF_AUDIO_DAC):
        dac = await cg.get_variable(audio_dac_config)
        cg.add(var.set_audio_dac(dac))
