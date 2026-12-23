#pragma once
/* Copy to device_config.h and fill with your own values (device_config.h is sensitive). */
#define WIFI_SSID "WIFI_SSID"
#define WIFI_PASSWORD "WIFI_PASSWORD"
/* Only fill in the selected adapters. Keys stay in the firmware. */
#define DEEPSEEK_API_KEY ""
#define QWEN_API_KEY ""
/* Optional model overrides:
#define DEEPSEEK_MODEL "deepseek-flash"
#define QWEN_MODEL "qwen3-vl-plus"
#define QWEN_IMAGE_ENABLED 1
#define QWEN_WORKSPACE_ID ""
*/

/* Doubao chat and/or Doubao ASR + TTS */
#define DOUBAO_COOKIE "COOKIE_HEADER"
#define DOUBAO_USER_AGENT "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36"
#define DOUBAO_DEVICE_ID "DEVICE_ID"
#define DOUBAO_WEB_ID "WEB_ID"
#define DOUBAO_TEA_UUID "TEA_UUID"
#define DOUBAO_WEB_TAB_ID "WEB_TAB_ID"
#define DOUBAO_FP "FP"
#define DOUBAO_MS_TOKEN "MSTOKEN"
#define DEFAULT_CONVERSATION_ID ""

/* Optional: voicegenie uses the logged-in account uid. Leave empty to read
 * __tea__ug__uid directly from DOUBAO_COOKIE (the exported full Cookie has it). */
#define DOUBAO_UID ""
#define DOUBAO_TTS_SPEAKER "zh_female_taozi_conversation_v4_wvae_bigtts"

/* Defaults live in boards/<IDF_TARGET>.h. Override only for your wiring.
 * AGENT_I2S=on/off at build time takes precedence over AUDIO_I2S_ENABLED. */
#define AUDIO_I2S_ENABLED 0
#define AUDIO_I2S_AUTO_LISTEN 0
/* #define I2S_MIC_BCLK_GPIO 4 */
/* #define I2S_MIC_WS_GPIO 5 */
/* #define I2S_MIC_DIN_GPIO 6 */
/* #define I2S_SPK_BCLK_GPIO 7 */
/* #define I2S_SPK_WS_GPIO 10 */
/* #define I2S_SPK_DOUT_GPIO 20 */
/* INMP441 is 24-bit left-justified in a 32-bit slot; value is RMS of int16 PCM. */
#define I2S_MIC_SPEECH_THRESHOLD 220
#define I2S_MIC_SILENCE_MS 900
#define I2S_MIC_START_TIMEOUT_MS 8000
#define I2S_SPEAKER_VOLUME 80
