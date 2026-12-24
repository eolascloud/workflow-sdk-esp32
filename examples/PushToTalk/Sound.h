#pragma once

// The microphone and the amplifier (I2S). Arduino core 3 and newer have another driver than core 2.

#include <Arduino.h>

struct SoundPins
{
  int clock, select, data;
};

#if ESP_ARDUINO_VERSION_MAJOR >= 3

#include <driver/i2s_std.h>

static i2s_chan_handle_t microphoneChannel, speakerChannel;

inline void startMicrophone(const SoundPins &pins, uint32_t rate)
{
  i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  ESP_ERROR_CHECK(i2s_new_channel(&channel, nullptr, &microphoneChannel));
  i2s_std_config_t config = {};
  config.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate);
  config.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO);
  config.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
  config.gpio_cfg.mclk = I2S_GPIO_UNUSED;
  config.gpio_cfg.bclk = static_cast<gpio_num_t>(pins.clock);
  config.gpio_cfg.ws = static_cast<gpio_num_t>(pins.select);
  config.gpio_cfg.dout = I2S_GPIO_UNUSED;
  config.gpio_cfg.din = static_cast<gpio_num_t>(pins.data);
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(microphoneChannel, &config));
  ESP_ERROR_CHECK(i2s_channel_enable(microphoneChannel));
}

inline void startSpeaker(const SoundPins &pins, uint32_t rate)
{
  i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
  channel.auto_clear = true; // silence when there is nothing to play
  ESP_ERROR_CHECK(i2s_new_channel(&channel, &speakerChannel, nullptr));
  i2s_std_config_t config = {};
  config.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate);
  config.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  config.gpio_cfg.mclk = I2S_GPIO_UNUSED;
  config.gpio_cfg.bclk = static_cast<gpio_num_t>(pins.clock);
  config.gpio_cfg.ws = static_cast<gpio_num_t>(pins.select);
  config.gpio_cfg.dout = static_cast<gpio_num_t>(pins.data);
  config.gpio_cfg.din = I2S_GPIO_UNUSED;
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(speakerChannel, &config));
  ESP_ERROR_CHECK(i2s_channel_enable(speakerChannel));
}

inline size_t readRaw(void *data, size_t size)
{
  size_t bytes = 0;
  i2s_channel_read(microphoneChannel, data, size, &bytes, portMAX_DELAY);
  return bytes;
}

inline void writeRaw(const void *data, size_t size)
{
  size_t bytes = 0;
  i2s_channel_write(speakerChannel, data, size, &bytes, portMAX_DELAY);
}

#else

#include <driver/i2s.h>

inline void startPort(i2s_port_t port, i2s_mode_t direction, i2s_bits_per_sample_t bits, i2s_channel_fmt_t format, uint32_t rate,
                      int clock, int select, int out, int in)
{
  i2s_config_t config = {};
  config.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | direction);
  config.sample_rate = rate;
  config.bits_per_sample = bits;
  config.channel_format = format;
  config.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  config.dma_buf_count = 6;
  config.dma_buf_len = 256;
  config.tx_desc_auto_clear = true; // silence when there is nothing to play
  i2s_pin_config_t pins = {};
  pins.mck_io_num = I2S_PIN_NO_CHANGE;
  pins.bck_io_num = clock;
  pins.ws_io_num = select;
  pins.data_out_num = out;
  pins.data_in_num = in;
  ESP_ERROR_CHECK(i2s_driver_install(port, &config, 0, nullptr));
  ESP_ERROR_CHECK(i2s_set_pin(port, &pins));
}

inline void startMicrophone(const SoundPins &pins, uint32_t rate)
{
  startPort(I2S_NUM_0, I2S_MODE_RX, I2S_BITS_PER_SAMPLE_32BIT, I2S_CHANNEL_FMT_ONLY_LEFT, rate, pins.clock, pins.select, I2S_PIN_NO_CHANGE, pins.data);
}

inline void startSpeaker(const SoundPins &pins, uint32_t rate)
{
  startPort(I2S_NUM_1, I2S_MODE_TX, I2S_BITS_PER_SAMPLE_16BIT, I2S_CHANNEL_FMT_RIGHT_LEFT, rate, pins.clock, pins.select, pins.data, I2S_PIN_NO_CHANGE);
}

inline size_t readRaw(void *data, size_t size)
{
  size_t bytes = 0;
  i2s_read(I2S_NUM_0, data, size, &bytes, portMAX_DELAY);
  return bytes;
}

inline void writeRaw(const void *data, size_t size)
{
  size_t bytes = 0;
  i2s_write(I2S_NUM_1, data, size, &bytes, portMAX_DELAY);
}

#endif

// Waits for the next samples of the microphone. At most 320 at a time.
inline size_t readMicrophone(int16_t *samples, size_t count)
{
  static int32_t raw[320];
  count = readRaw(raw, min(count, sizeof(raw) / sizeof(raw[0])) * sizeof(raw[0])) / sizeof(raw[0]);
  for (size_t i = 0; i < count; ++i)
  {
    samples[i] = static_cast<int16_t>(constrain(raw[i] >> 14, -32768, 32767)); // 24-bit samples, and some gain
  }
  return count;
}

// Plays the samples on both channels, whichever the amplifier listens to. At most 256 at a time.
inline void playSamples(const int16_t *samples, size_t count)
{
  static int16_t both[512];
  count = min(count, sizeof(both) / sizeof(both[0]) / 2);
  for (size_t i = 0; i < count; ++i)
  {
    both[2 * i] = both[2 * i + 1] = samples[i];
  }
  writeRaw(both, count * 2 * sizeof(both[0]));
}
