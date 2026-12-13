// Trimmed from Waveshare's 08_Audio_Test audio_bsp.c.
// Dropped i2s_music / i2s_echo / i2s_get_handle and the embedded-PCM externs,
// which pull in the canon_pcm binary we don't ship. Kept init, mic read and
// speaker write (for Cappy's short UI sounds).
#include <stdio.h>
#include "audio_bsp.h"
#include "freertos/FreeRTOS.h"
#include "src/codec_board/codec_board.h"
#include "src/codec_board/codec_init.h"
#include "src/esp_codec_dev/include/esp_codec_dev.h"
#include "esp_heap_caps.h"

esp_codec_dev_handle_t playback = NULL;
esp_codec_dev_handle_t record = NULL;

void audio_bsp_init(void)
{
  set_codec_board_type("S3_ePaper_1_54");
  codec_init_cfg_t codec_cfg = {
    .in_mode = CODEC_I2S_MODE_STD,
    .out_mode = CODEC_I2S_MODE_STD,
    .in_use_tdm = false,
    .reuse_dev = false,
  };
  ESP_ERROR_CHECK(init_codec(&codec_cfg));
  playback = get_playback_handle();
  record = get_record_handle();
}

void audio_play_init(void)
{
  esp_codec_dev_set_out_vol(playback, 70.0); // speaker volume (sounds are also scaled in capture.ino)
  esp_codec_dev_set_in_gain(record, 45.0);   // mic gain
  esp_codec_dev_sample_info_t fs = {};
  fs.sample_rate = 16000;
  fs.channel = 2;
  fs.bits_per_sample = 16;
  esp_codec_dev_open(playback, &fs);         // same order as Waveshare's demo: playback, then record
  esp_codec_dev_open(record, &fs);
}

void audio_speaker_write(void *data_ptr, uint32_t len)
{
  esp_codec_dev_write(playback, data_ptr, len);
}

void audio_playback_read(void *data_ptr, uint32_t len)
{
  esp_codec_dev_read(record, data_ptr, len);
}
