/*
 * LLM Direct: Dou talks straight to an LLM API (OpenAI-compatible or Anthropic),
 * no PC bridge. Inspired by ESP-Claw's LLM backends. Enabled with
 * CONFIG_DOU_LLM_DIRECT and selected at runtime with aicw_host = "llm".
 *
 *   voice turn:  mic PCM16 16 kHz -> STT (/audio/transcriptions)
 *                -> chat (/chat/completions or Anthropic /messages)
 *                -> TTS (/audio/speech, raw PCM) -> speaker
 *   text turn:   web page / serial console -> chat -> text
 *
 * Settings live in NVS namespace "llm" and are set from the device web page
 * (http://<device-ip>/) or the serial console (>llm_<field>=<value>).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LLM_URL_MAX 160
#define LLM_KEY_MAX 256
#define LLM_NAME_MAX 64
#define LLM_SYS_MAX 1024

typedef struct {
    char prov[16];                 /* "openai" (any OpenAI-compatible) | "anthropic" */
    char url[LLM_URL_MAX];         /* base URL, e.g. https://api.openai.com/v1 */
    char key[LLM_KEY_MAX];
    char model[LLM_NAME_MAX];
    char sys[LLM_SYS_MAX];         /* system prompt */
    char lang[8];                  /* STT language hint, e.g. "vi" ("" = auto) */
    /* Speech-to-text (OpenAI-compatible). Empty url/key = same as chat. */
    char stt_url[LLM_URL_MAX];
    char stt_key[LLM_KEY_MAX];
    char stt_model[LLM_NAME_MAX];
    /* Text-to-speech (OpenAI-compatible, response_format=pcm). */
    char tts_url[LLM_URL_MAX];
    char tts_key[LLM_KEY_MAX];
    char tts_model[LLM_NAME_MAX];  /* "off" = no speech, captions only */
    char tts_voice[32];
    int tts_rate;                  /* sample rate of the returned PCM (OpenAI: 24000) */
    char tts_fmt[8];               /* response_format asked for: pcm | mp3 | wav (all decoded) */
    char tz[40];                   /* POSIX time zone for the clock in the prompt */
    int max_tokens;
    int history;                   /* messages kept (user + assistant) */
    /* Telegram bot (ESP-Claw style IM channel), polled straight from the gadget. */
    char tg_token[64];             /* from @BotFather; "" = off */
    char tg_allow[128];            /* chat ids allowed, comma separated; "" = first one to write pairs */
} llm_cfg_t;

/* Fields settable by name (web page and >llm_<field>=). */
extern const char *const LLM_FIELDS[];

void llm_cfg_load(llm_cfg_t *c);
bool llm_cfg_set(const char *field, const char *value);   /* saves to NVS */
bool llm_cfg_ready(void);          /* has a chat key and model */
const char *llm_cfg_get_str(const llm_cfg_t *c, const char *field);  /* NULL = unknown */

/* Writes PCM16 at 16 kHz to the speaker; returns false to abort. */
typedef bool (*llm_pcm_sink_t)(const int16_t *pcm, size_t frames, void *ctx);
/* Called between steps; returns true when the turn was cancelled. */
typedef bool (*llm_cancelled_t)(void *ctx);

esp_err_t llm_stt(const int16_t *pcm, size_t frames, char *out, size_t cap, char *err, size_t errcap);
/* One chat turn. Keeps a short shared history (voice and web share it). */
esp_err_t llm_chat(const char *user, char *out, size_t cap, char *err, size_t errcap);
esp_err_t llm_tts(const char *text, llm_pcm_sink_t sink, void *ctx, char *err, size_t errcap);
bool llm_tts_enabled(void);
void llm_history_clear(void);

/* Starts SNTP (once) and applies the time zone; the time goes into the prompt. */
void llm_time_start(void);
/* Copies the shared history as a JSON array [{"user":bool,"text":"..."}]; caller frees. */
char *llm_history_json(void);

/* Telegram bot: starts its task once; it idles until a token is set. */
void llm_telegram_start(void);
const char *llm_telegram_status(void);   /* "off", "ok @name", "error: ..." */

/* Setup hotspot "Dou-Setup-XXXX" (open, 192.168.4.1) with a captive page,
 * for first setup without a cable or app. */
void llm_portal_start(void);
void llm_portal_stop(void);
bool llm_portal_active(void);
const char *llm_portal_ssid(void);

/* Device web page: config + chat. Safe to call repeatedly; starts once. */
void llm_web_start(void);
bool llm_web_running(void);
const char *llm_web_url(void);     /* "http://192.168.1.23/" or "" */

#ifdef __cplusplus
}
#endif
