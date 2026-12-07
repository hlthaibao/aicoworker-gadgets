/*
 * LLM Direct: STT, chat and TTS straight from the ESP32 to an LLM API.
 * See llm_direct.h. Chat speaks the OpenAI Chat Completions format (OpenAI,
 * DeepSeek, Qwen/DashScope, Groq, OpenRouter, Gemini's OpenAI endpoint,
 * Ollama, LM Studio...) or the Anthropic Messages format, like ESP-Claw.
 */

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "llm_direct.h"
#include "minimp3.h"
#include <sys/time.h>
#include <time.h>

static const char *TAG = "llm";

#define NVS_NS "llm"
#define RESP_CAP (48 * 1024)
#define HIST_MAX 32
#define OUT_RATE 16000

/* ---------------------------------------------------------------- config */

const char *const LLM_FIELDS[] = {
    "prov", "url", "key", "model", "sys", "lang",
    "stt_url", "stt_key", "stt_model",
    "tts_url", "tts_key", "tts_model", "tts_voice", "tts_rate", "tts_fmt",
    "max_tokens", "history", "tz", "tg_token", "tg_allow", NULL,
};

#define DEFAULT_SYS                                                                     \
    "Bạn là Dou, linh vật nhỏ của AICW sống trong một thiết bị cầm tay. "               \
    "Trả lời bằng tiếng Việt, thân thiện, ngắn gọn (1-3 câu) vì câu trả lời sẽ được "   \
    "đọc thành tiếng trên màn hình nhỏ. Không dùng markdown, emoji hay danh sách."

static SemaphoreHandle_t s_lock;       /* config, held briefly */
static SemaphoreHandle_t s_hist_lock;  /* one chat at a time: history is shared */
static llm_cfg_t *s_cfg;          /* cached, PSRAM */
static bool s_loaded;

static void lock_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateRecursiveMutex();
    if (!s_hist_lock) s_hist_lock = xSemaphoreCreateMutex();
    if (!s_cfg) s_cfg = heap_caps_calloc(1, sizeof(llm_cfg_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
static void lock(void) { lock_init(); xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGiveRecursive(s_lock); }
static void hist_lock(void) { lock_init(); xSemaphoreTake(s_hist_lock, portMAX_DELAY); }
static void hist_unlock(void) { xSemaphoreGive(s_hist_lock); }

static void set_defaults(llm_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    strlcpy(c->prov, CONFIG_DOU_LLM_DEFAULT_PROVIDER, sizeof(c->prov));
    strlcpy(c->url, CONFIG_DOU_LLM_DEFAULT_URL, sizeof(c->url));
    strlcpy(c->key, CONFIG_DOU_LLM_DEFAULT_KEY, sizeof(c->key));
    strlcpy(c->model, CONFIG_DOU_LLM_DEFAULT_MODEL, sizeof(c->model));
    strlcpy(c->sys, DEFAULT_SYS, sizeof(c->sys));
    strlcpy(c->lang, "vi", sizeof(c->lang));
    strlcpy(c->stt_model, "whisper-1", sizeof(c->stt_model));
    strlcpy(c->tts_model, "gpt-4o-mini-tts", sizeof(c->tts_model));
    strlcpy(c->tts_voice, "alloy", sizeof(c->tts_voice));
    c->tts_rate = 24000;
    strlcpy(c->tts_fmt, "pcm", sizeof(c->tts_fmt));
    strlcpy(c->tz, "<+07>-7", sizeof(c->tz));   /* Vietnam, POSIX TZ */
    c->max_tokens = 300;
    c->history = 12;
}

/* Field name -> (buffer, size) or int. */
static char *field_buf(llm_cfg_t *c, const char *f, size_t *cap, int **ival)
{
    *ival = NULL;
#define S(name)                                    \
    if (!strcmp(f, #name)) {                       \
        *cap = sizeof(c->name);                    \
        return c->name;                            \
    }
    S(prov) S(url) S(key) S(model) S(sys) S(lang)
    S(stt_url) S(stt_key) S(stt_model)
    S(tts_url) S(tts_key) S(tts_model) S(tts_voice) S(tts_fmt) S(tz) S(tg_token) S(tg_allow)
#undef S
    if (!strcmp(f, "tts_rate")) *ival = &c->tts_rate;
    else if (!strcmp(f, "max_tokens")) *ival = &c->max_tokens;
    else if (!strcmp(f, "history")) *ival = &c->history;
    *cap = 0;
    return NULL;
}

static void load_locked(void)
{
    set_defaults(s_cfg);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        char tmp[16];
        for (int i = 0; LLM_FIELDS[i]; i++) {
            size_t cap;
            int *iv;
            char *buf = field_buf(s_cfg, LLM_FIELDS[i], &cap, &iv);
            if (buf) {
                size_t l = cap;
                char *t = malloc(cap);
                if (t && nvs_get_str(h, LLM_FIELDS[i], t, &l) == ESP_OK) strlcpy(buf, t, cap);
                free(t);
            } else if (iv) {
                size_t l = sizeof(tmp);
                if (nvs_get_str(h, LLM_FIELDS[i], tmp, &l) == ESP_OK) *iv = atoi(tmp);
            }
        }
        nvs_close(h);
    }
    if (s_cfg->tts_rate < 8000 || s_cfg->tts_rate > 48000) s_cfg->tts_rate = 24000;
    if (s_cfg->max_tokens < 16) s_cfg->max_tokens = 300;
    if (s_cfg->history < 0 || s_cfg->history > HIST_MAX) s_cfg->history = 12;
    s_loaded = true;
}

void llm_cfg_load(llm_cfg_t *c)
{
    lock();
    if (!s_loaded) load_locked();
    memcpy(c, s_cfg, sizeof(*c));
    unlock();
}

const char *llm_cfg_get_str(const llm_cfg_t *c, const char *field)
{
    size_t cap;
    int *iv;
    const char *s = field_buf((llm_cfg_t *)c, field, &cap, &iv);
    return s ? s : "";   /* numeric or unknown field: never NULL */
}

bool llm_cfg_set(const char *field, const char *value)
{
    if (!field || !value) return false;
    lock();
    if (!s_loaded) load_locked();
    size_t cap;
    int *iv;
    char *buf = field_buf(s_cfg, field, &cap, &iv);
    bool ok = false;
    if ((buf && strlen(value) < cap) || iv) {
        nvs_handle_t h;
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            esp_err_t e = value[0] ? nvs_set_str(h, field, value) : nvs_erase_key(h, field);
            if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
            if (e == ESP_OK) e = nvs_commit(h);
            nvs_close(h);
            ok = e == ESP_OK;
        }
        if (ok) load_locked();   /* re-apply defaults for erased fields */
    }
    unlock();
    if (ok) ESP_LOGI(TAG, "set %s", field);
    return ok;
}

bool llm_cfg_ready(void)
{
    lock();
    if (!s_loaded) load_locked();
    bool ok = s_cfg->model[0] && s_cfg->url[0] &&
              (s_cfg->key[0] || strstr(s_cfg->url, "://192.") || strstr(s_cfg->url, "://10.") ||
               strstr(s_cfg->url, "localhost") || strstr(s_cfg->url, ".local"));   /* Ollama on the LAN */
    unlock();
    return ok;
}

bool llm_tts_enabled(void)
{
    llm_cfg_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!c) return false;
    llm_cfg_load(c);
    bool on = c->tts_model[0] && strcmp(c->tts_model, "off") != 0;
    free(c);
    return on;
}

/* ------------------------------------------------------------------ time */

static bool s_sntp;

void llm_time_start(void)
{
    llm_cfg_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (c) {
        llm_cfg_load(c);
        setenv("TZ", c->tz[0] ? c->tz : "UTC0", 1);
        tzset();
        free(c);
    }
    if (s_sntp) return;
    s_sntp = true;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.google.com");
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP started");
}

/* "Thứ Hai, 07/12/2026 15:20" or "" before the clock is set. */
static void now_text(char *out, size_t cap)
{
    static const char *days[] = { "Chủ nhật", "Thứ Hai", "Thứ Ba", "Thứ Tư", "Thứ Năm", "Thứ Sáu", "Thứ Bảy" };
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    if (tm.tm_year + 1900 < 2025) {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap, "%s, %02d/%02d/%04d %02d:%02d", days[tm.tm_wday], tm.tm_mday, tm.tm_mon + 1,
             tm.tm_year + 1900, tm.tm_hour, tm.tm_min);
}

/* ------------------------------------------------------------------ http */

static void make_url(const char *base, const char *path, char *out, size_t cap)
{
    strlcpy(out, base, cap);
    size_t n = strlen(out);
    while (n && out[n - 1] == '/') out[--n] = '\0';
    static const char *tails[] = { "/chat/completions", "/messages", "/audio/transcriptions", "/audio/speech" };
    for (size_t i = 0; i < sizeof(tails) / sizeof(tails[0]); i++) {
        size_t t = strlen(tails[i]);
        if (n >= t && !strcmp(out + n - t, tails[i])) {
            out[n - t] = '\0';
            break;
        }
    }
    strlcat(out, path, cap);
}

static esp_http_client_handle_t http_post(const char *url, const char *prov, const char *key,
                                          const char *ctype, int timeout_ms)
{
    esp_http_client_config_t hc = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = timeout_ms,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t h = esp_http_client_init(&hc);
    if (!h) return NULL;
    esp_http_client_set_header(h, "Content-Type", ctype);
    esp_http_client_set_header(h, "User-Agent", "dou-llm-direct/1.0");
    if (key && key[0]) {
        if (prov && !strcmp(prov, "anthropic")) {
            esp_http_client_set_header(h, "x-api-key", key);
            esp_http_client_set_header(h, "anthropic-version", "2023-06-01");
        } else {
            char *auth = malloc(strlen(key) + 8);
            if (auth) {
                sprintf(auth, "Bearer %s", key);
                esp_http_client_set_header(h, "Authorization", auth);
                free(auth);
            }
        }
    }
    return h;
}

static bool http_write_all(esp_http_client_handle_t h, const void *data, size_t len)
{
    const char *p = data;
    while (len) {
        int n = esp_http_client_write(h, p, len);
        if (n <= 0) return false;
        p += n;
        len -= n;
    }
    return true;
}

/* Reads the whole body (NUL-terminated, PSRAM). Caller frees. */
static char *http_read_body(esp_http_client_handle_t h, size_t *len_out)
{
    char *buf = heap_caps_malloc(RESP_CAP + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return NULL;
    size_t len = 0;
    for (;;) {
        int n = esp_http_client_read(h, buf + len, RESP_CAP - len);
        if (n < 0) {
            if (n == -ESP_ERR_HTTP_EAGAIN) continue;
            break;
        }
        if (n == 0) break;
        len += n;
        if (len >= RESP_CAP) break;
    }
    buf[len] = '\0';
    if (len_out) *len_out = len;
    return buf;
}

/* Pulls a readable message out of an error body. */
static void api_error(int status, const char *body, char *err, size_t cap)
{
    const char *msg = NULL;
    cJSON *o = body ? cJSON_Parse(body) : NULL;
    if (o) {
        cJSON *e = cJSON_GetObjectItem(o, "error");
        if (cJSON_IsObject(e)) msg = cJSON_GetStringValue(cJSON_GetObjectItem(e, "message"));
        else if (cJSON_IsString(e)) msg = e->valuestring;
        if (!msg) msg = cJSON_GetStringValue(cJSON_GetObjectItem(o, "message"));
    }
    if (status == 401) snprintf(err, cap, "API key sai (401)%s%s", msg ? ": " : "", msg ? msg : "");
    else if (status == 429) snprintf(err, cap, "Hết hạn mức (429)%s%s", msg ? ": " : "", msg ? msg : "");
    else if (msg) snprintf(err, cap, "HTTP %d: %s", status, msg);
    else snprintf(err, cap, "HTTP %d", status);
    cJSON_Delete(o);
}

/* POST a JSON body, return the parsed reply or NULL with err filled. */
static cJSON *post_json(const char *url, const char *prov, const char *key, const char *body,
                        int timeout_ms, char *err, size_t errcap)
{
    esp_http_client_handle_t h = http_post(url, prov, key, "application/json", timeout_ms);
    if (!h) {
        snprintf(err, errcap, "Hết bộ nhớ");
        return NULL;
    }
    cJSON *out = NULL;
    size_t blen = strlen(body);
    if (esp_http_client_open(h, blen) != ESP_OK || !http_write_all(h, body, blen)) {
        snprintf(err, errcap, "Không kết nối được %s", url);
        goto done;
    }
    esp_http_client_fetch_headers(h);
    int status = esp_http_client_get_status_code(h);
    char *resp = http_read_body(h, NULL);
    if (status / 100 != 2) {
        api_error(status, resp, err, errcap);
        ESP_LOGW(TAG, "%s -> %d %.300s", url, status, resp ? resp : "");
    } else {
        out = resp ? cJSON_Parse(resp) : NULL;
        if (!out) snprintf(err, errcap, "Phản hồi không phải JSON");
    }
    free(resp);
done:
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    return out;
}

/* --------------------------------------------------------------- history */

typedef struct {
    bool user;
    char *text;
} msg_t;

static msg_t s_hist[HIST_MAX];
static int s_nhist;

void llm_history_clear(void)
{
    hist_lock();
    for (int i = 0; i < s_nhist; i++) free(s_hist[i].text);
    s_nhist = 0;
    hist_unlock();
}

char *llm_history_json(void)
{
    hist_lock();
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; i < s_nhist; i++) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddBoolToObject(m, "user", s_hist[i].user);
        cJSON_AddStringToObject(m, "text", s_hist[i].text);
        cJSON_AddItemToArray(a, m);
    }
    hist_unlock();
    char *s = cJSON_PrintUnformatted(a);
    cJSON_Delete(a);
    return s;
}

static void hist_push(bool user, const char *text, int keep)
{
    if (keep <= 0) return;
    if (keep > HIST_MAX) keep = HIST_MAX;
    while (s_nhist >= keep) {
        free(s_hist[0].text);
        memmove(&s_hist[0], &s_hist[1], (s_nhist - 1) * sizeof(msg_t));
        s_nhist--;
    }
    s_hist[s_nhist].user = user;
    s_hist[s_nhist].text = strdup(text);
    if (s_hist[s_nhist].text) s_nhist++;
}

/* Makes the reply fit a small screen and a TTS voice. */
static void clean_reply(char *s)
{
    /* Drop <think>...</think> from reasoning models. */
    char *t;
    while ((t = strstr(s, "<think>")) != NULL) {
        char *e = strstr(t, "</think>");
        if (!e) {
            *t = '\0';
            break;
        }
        memmove(t, e + 8, strlen(e + 8) + 1);
    }
    /* Drop ```code``` blocks: nobody wants them read aloud. */
    while ((t = strstr(s, "```")) != NULL) {
        char *e = strstr(t + 3, "```");
        if (!e) {
            *t = '\0';
            break;
        }
        memmove(t, e + 3, strlen(e + 3) + 1);
    }
    char *w = s;
    bool space = true;
    for (char *r = s; *r; r++) {
        unsigned char u = (unsigned char)*r;
        /* Links: skip to the next space. */
        if ((!strncmp(r, "http://", 7) || !strncmp(r, "https://", 8))) {
            while (r[1] && r[1] != ' ' && r[1] != '\n') r++;
            continue;
        }
        /* Emoji and pictographs (the screen font has none): 4-byte UTF-8, U+2600-27BF, U+FE0F. */
        if (u >= 0xF0) {
            r += (r[1] && r[2] && r[3]) ? 3 : 0;
            continue;
        }
        if (u == 0xE2 && ((unsigned char)r[1] == 0x98 || (unsigned char)r[1] == 0x99 ||
                          (unsigned char)r[1] == 0x9A || (unsigned char)r[1] == 0x9B ||
                          (unsigned char)r[1] == 0x9C || (unsigned char)r[1] == 0x9D ||
                          (unsigned char)r[1] == 0x9E) && r[2]) {
            r += 2;
            continue;
        }
        if (u == 0xEF && (unsigned char)r[1] == 0xB8 && (unsigned char)r[2] == 0x8F) {
            r += 2;
            continue;
        }
        char ch = *r;
        if (ch == '*' || ch == '#' || ch == '`' || ch == '_' || ch == '>' || ch == '|') continue;
        if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
        if (ch == ' ' && space) continue;
        space = ch == ' ';
        *w++ = ch;
    }
    while (w > s && w[-1] == ' ') w--;
    *w = '\0';
}

/* ------------------------------------------------------------------ chat */

esp_err_t llm_chat(const char *user, char *out, size_t cap, char *err, size_t errcap)
{
    out[0] = '\0';
    err[0] = '\0';
    if (!user || !user[0]) {
        snprintf(err, errcap, "Tin nhắn trống");
        return ESP_ERR_INVALID_ARG;
    }
    llm_cfg_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *url = malloc(LLM_URL_MAX + 32);
    if (!c || !url) {
        free(c);
        free(url);
        snprintf(err, errcap, "Hết bộ nhớ");
        return ESP_ERR_NO_MEM;
    }
    llm_cfg_load(c);
    bool anth = !strcmp(c->prov, "anthropic");
    esp_err_t ret = ESP_FAIL;

    hist_lock();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", c->model);
    cJSON_AddNumberToObject(root, "max_tokens", c->max_tokens);
    cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
    char when[48];
    now_text(when, sizeof(when));
    char *sys = malloc(LLM_SYS_MAX + 96);
    if (sys) {
        if (when[0]) snprintf(sys, LLM_SYS_MAX + 96, "%s\nThời gian hiện tại: %s.", c->sys, when);
        else strlcpy(sys, c->sys, LLM_SYS_MAX + 96);
    }
    if (sys && sys[0]) {
        if (anth) {
            cJSON_AddStringToObject(root, "system", sys);
        } else {
            cJSON *m = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "role", "system");
            cJSON_AddStringToObject(m, "content", sys);
            cJSON_AddItemToArray(msgs, m);
        }
    }
    free(sys);
    /* Anthropic wants the first message from the user. */
    int first = 0;
    if (anth) while (first < s_nhist && !s_hist[first].user) first++;
    for (int i = first; i < s_nhist; i++) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "role", s_hist[i].user ? "user" : "assistant");
        cJSON_AddStringToObject(m, "content", s_hist[i].text);
        cJSON_AddItemToArray(msgs, m);
    }
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "user");
    cJSON_AddStringToObject(m, "content", user);
    cJSON_AddItemToArray(msgs, m);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    make_url(c->url, anth ? "/messages" : "/chat/completions", url, LLM_URL_MAX + 32);
    ESP_LOGI(TAG, "chat %s model=%s (%d past msgs)", url, c->model, s_nhist);
    cJSON *resp = body ? post_json(url, c->prov, c->key, body, 90000, err, errcap) : NULL;
    free(body);

    if (resp) {
        const char *text = NULL;
        if (anth) {
            cJSON *content = cJSON_GetObjectItem(resp, "content"), *blk;
            cJSON_ArrayForEach(blk, content) {
                const char *ty = cJSON_GetStringValue(cJSON_GetObjectItem(blk, "type"));
                if (ty && !strcmp(ty, "text")) {
                    text = cJSON_GetStringValue(cJSON_GetObjectItem(blk, "text"));
                    break;
                }
            }
        } else {
            cJSON *ch = cJSON_GetArrayItem(cJSON_GetObjectItem(resp, "choices"), 0);
            cJSON *msg = cJSON_GetObjectItem(ch, "message");
            text = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "content"));
        }
        if (text && text[0]) {
            strlcpy(out, text, cap);
            clean_reply(out);
            hist_push(true, user, c->history);
            hist_push(false, out, c->history);
            ret = ESP_OK;
        } else {
            snprintf(err, errcap, "Mô hình không trả lời");
        }
        cJSON_Delete(resp);
    }
    hist_unlock();
    free(url);
    free(c);
    return ret;
}

/* ---------------------------------------------------------------- Gemini */
/* Gemini's OpenAI-compatible endpoint has chat (with audio input) but no
 * /audio/transcriptions or /audio/speech. So with a Gemini key:
 *   STT = a chat completion whose user message is the WAV (input_audio part),
 *   TTS = the native Interactions API (gemini-*-tts), raw PCM at 16 kHz. */

static void wav_header(uint8_t *h, uint32_t data_bytes);
static void clean_reply(char *s);
typedef struct rs rs_t;
static void rs_push(rs_t *r, const int16_t *in, size_t n);
static void rs_flush(rs_t *r);
struct rs {
    llm_pcm_sink_t sink;
    void *ctx;
    float step, t;      /* resampler: input samples per output sample, phase */
    int16_t prev;
    int16_t obuf[512];
    size_t on;
    bool aborted;
};

static bool is_gemini(const char *base, const char *model)
{
    return (base && strstr(base, "generativelanguage.googleapis.com")) || (model && !strncmp(model, "gemini", 6));
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Encodes n bytes (n % 3 == 0 except for the last call); returns chars written. */
static size_t b64_enc(const uint8_t *in, size_t n, char *out)
{
    size_t o = 0, i = 0;
    for (; i + 2 < n; i += 3) {
        uint32_t v = (in[i] << 16) | (in[i + 1] << 8) | in[i + 2];
        out[o++] = B64[v >> 18];
        out[o++] = B64[(v >> 12) & 63];
        out[o++] = B64[(v >> 6) & 63];
        out[o++] = B64[v & 63];
    }
    if (i < n) {
        uint32_t v = in[i] << 16;
        if (i + 1 < n) v |= in[i + 1] << 8;
        out[o++] = B64[v >> 18];
        out[o++] = B64[(v >> 12) & 63];
        out[o++] = i + 1 < n ? B64[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    return o;
}

static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

/* Decodes in place-safe into out; returns bytes. */
static size_t b64_dec(const char *in, size_t n, uint8_t *out)
{
    uint32_t v = 0;
    int bits = 0;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        int d = b64_val(in[i]);
        if (d < 0) continue;
        v = (v << 6) | d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (v >> bits) & 0xFF;
        }
    }
    return o;
}

/* "https://generativelanguage.googleapis.com/v1beta/openai" -> ".../v1beta/interactions" */
static void gemini_native_url(const char *base, const char *path, char *out, size_t cap)
{
    const char *v = strstr(base, "/v1beta");
    if (!v) v = strstr(base, "/v1");
    if (v) {
        size_t n = (size_t)(v - base);
        snprintf(out, cap, "%.*s/v1beta%s", (int)n, base, path);
    } else {
        snprintf(out, cap, "https://generativelanguage.googleapis.com/v1beta%s", path);
    }
}

static esp_err_t gemini_stt(const llm_cfg_t *c, const char *base, const char *key, const int16_t *pcm,
                            size_t frames, char *out, size_t cap, char *err, size_t errcap)
{
    /* The STT model: a Gemini model if one is set, else the chat model. */
    const char *model = !strncmp(c->stt_model, "gemini", 6) ? c->stt_model : c->model;
    char url[LLM_URL_MAX + 32];
    make_url(base, "/chat/completions", url, sizeof(url));
    char *head = malloc(768);
    char *b64 = heap_caps_malloc(4100, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_err_t ret = ESP_FAIL;
    if (!head || !b64) {
        snprintf(err, errcap, "Hết bộ nhớ");
        free(head);
        free(b64);
        return ESP_ERR_NO_MEM;
    }
    const char *lang = c->lang[0] ? c->lang : "tự nhận biết";
    int hl = snprintf(head, 768,
                      "{\"model\":\"%s\",\"temperature\":0,\"messages\":[{\"role\":\"user\",\"content\":["
                      "{\"type\":\"text\",\"text\":\"Chép lại nguyên văn lời nói trong đoạn âm thanh (ngôn ngữ: %s). "
                      "Chỉ trả về đúng văn bản đã nói, không giải thích, không thêm dấu ngoặc. "
                      "Nếu không có lời nói rõ ràng, trả về chuỗi rỗng.\"},"
                      "{\"type\":\"input_audio\",\"input_audio\":{\"format\":\"wav\",\"data\":\"",
                      model, lang);
    static const char tail[] = "\"}}]}]}";
    uint32_t data_bytes = frames * 2;
    size_t raw = 44 + data_bytes;
    size_t b64len = (raw + 2) / 3 * 4;
    int total = hl + b64len + sizeof(tail) - 1;

    esp_http_client_handle_t h = http_post(url, "openai", key, "application/json", 60000);
    if (!h) {
        snprintf(err, errcap, "Hết bộ nhớ");
        goto done;
    }
    ESP_LOGI(TAG, "stt (gemini) %s model=%s %.1fs", url, model, (double)frames / OUT_RATE);
    bool ok = esp_http_client_open(h, total) == ESP_OK && http_write_all(h, head, hl);
    /* WAV header + PCM as one byte stream, base64'd 3072 bytes at a time. */
    uint8_t wav[44];
    wav_header(wav, data_bytes);
    uint8_t chunk[3072];
    size_t pos = 0;   /* position in the WAV stream */
    while (ok && pos < raw) {
        size_t n = raw - pos < sizeof(chunk) ? raw - pos : sizeof(chunk);
        for (size_t i = 0; i < n; i++) {
            size_t at = pos + i;
            chunk[i] = at < 44 ? wav[at] : ((const uint8_t *)pcm)[at - 44];
        }
        size_t e = b64_enc(chunk, n, b64);
        ok = http_write_all(h, b64, e);
        pos += n;
    }
    ok = ok && http_write_all(h, tail, sizeof(tail) - 1);
    if (!ok) {
        snprintf(err, errcap, "Không gửi được âm thanh");
    } else {
        esp_http_client_fetch_headers(h);
        int status = esp_http_client_get_status_code(h);
        char *resp = http_read_body(h, NULL);
        if (status / 100 != 2) {
            api_error(status, resp, err, errcap);
            ESP_LOGW(TAG, "stt (gemini) -> %d %.300s", status, resp ? resp : "");
        } else {
            cJSON *o = resp ? cJSON_Parse(resp) : NULL;
            cJSON *ch = cJSON_GetArrayItem(cJSON_GetObjectItem(o, "choices"), 0);
            const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(ch, "message"), "content"));
            if (text) {
                strlcpy(out, text, cap);
                clean_reply(out);
                /* strip quotes the model may add anyway */
                size_t n = strlen(out);
                if (n >= 2 && out[0] == '"' && out[n - 1] == '"') {
                    memmove(out, out + 1, n - 2);
                    out[n - 2] = '\0';
                }
                ret = out[0] ? ESP_OK : ESP_ERR_NOT_FOUND;
                if (!out[0]) snprintf(err, errcap, "Không nghe rõ");
            } else {
                snprintf(err, errcap, "STT trả về lạ");
            }
            cJSON_Delete(o);
        }
        free(resp);
    }
done:
    if (h) {
        esp_http_client_close(h);
        esp_http_client_cleanup(h);
    }
    free(head);
    free(b64);
    return ret;
}

#define GEM_TTS_CAP (3 * 1024 * 1024)   /* base64 JSON of ~70 s of 16 kHz speech */

/* Finds steps[].content[] (or outputs[]) with type "audio" and returns its base64 data. */
static const char *gemini_audio_data(cJSON *o)
{
    const char *lists[] = { "steps", "outputs" };
    for (int l = 0; l < 2; l++) {
        cJSON *step;
        cJSON_ArrayForEach(step, cJSON_GetObjectItem(o, lists[l])) {
            cJSON *content = cJSON_GetObjectItem(step, "content");
            cJSON *part;
            if (!cJSON_IsArray(content)) content = NULL;
            cJSON_ArrayForEach(part, content) {
                const char *ty = cJSON_GetStringValue(cJSON_GetObjectItem(part, "type"));
                const char *d = cJSON_GetStringValue(cJSON_GetObjectItem(part, "data"));
                if (ty && !strcmp(ty, "audio") && d) return d;
            }
            const char *ty = cJSON_GetStringValue(cJSON_GetObjectItem(step, "type"));
            const char *d = cJSON_GetStringValue(cJSON_GetObjectItem(step, "data"));
            if (ty && !strcmp(ty, "audio") && d) return d;
        }
    }
    return NULL;
}

static esp_err_t gemini_tts(const llm_cfg_t *c, const char *base, const char *key, const char *text, rs_t *r,
                            char *err, size_t errcap)
{
    const char *model = !strncmp(c->tts_model, "gemini", 6) ? c->tts_model : "gemini-3.8-flash-tts";
    const char *voice = c->tts_voice[0] && strcmp(c->tts_voice, "alloy") ? c->tts_voice : "Kore";
    char url[LLM_URL_MAX + 32];
    gemini_native_url(base, "/interactions", url, sizeof(url));
    esp_err_t ret = ESP_FAIL;
    char *resp = heap_caps_malloc(GEM_TTS_CAP + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!resp) {
        snprintf(err, errcap, "Hết bộ nhớ (TTS)");
        return ESP_ERR_NO_MEM;
    }
    for (int attempt = 0; attempt < 2 && ret != ESP_OK; attempt++) {
        /* First ask for raw 16 kHz PCM; if refused, take the default (24 kHz WAV). */
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "model", model);
        cJSON *in = cJSON_AddArrayToObject(o, "input");
        cJSON *ui = cJSON_CreateObject();
        cJSON_AddStringToObject(ui, "type", "user_input");
        cJSON *content = cJSON_AddArrayToObject(ui, "content");
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type", "text");
        cJSON_AddStringToObject(t, "text", text);
        cJSON_AddItemToArray(content, t);
        cJSON_AddItemToArray(in, ui);
        cJSON *rf = cJSON_AddObjectToObject(o, "response_format");
        cJSON_AddStringToObject(rf, "type", "audio");
        if (attempt == 0) {
            cJSON_AddStringToObject(rf, "mime_type", "audio/l16");
            cJSON_AddNumberToObject(rf, "sample_rate", OUT_RATE);
        }
        cJSON *gc = cJSON_AddObjectToObject(o, "generation_config");
        cJSON *sc = cJSON_AddArrayToObject(gc, "speech_config");
        cJSON *v = cJSON_CreateObject();
        cJSON_AddStringToObject(v, "voice", voice);
        cJSON_AddItemToArray(sc, v);
        char *body = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (!body) break;

        esp_http_client_handle_t h = http_post(url, "gemini", NULL, "application/json", 90000);
        if (!h) {
            free(body);
            break;
        }
        esp_http_client_set_header(h, "x-goog-api-key", key);
        size_t blen = strlen(body);
        ESP_LOGI(TAG, "tts (gemini) %s model=%s voice=%s%s", url, model, voice, attempt ? " (wav)" : "");
        int status = 0;
        size_t len = 0;
        if (esp_http_client_open(h, blen) == ESP_OK && http_write_all(h, body, blen)) {
            esp_http_client_fetch_headers(h);
            status = esp_http_client_get_status_code(h);
            for (;;) {
                int n = esp_http_client_read(h, resp + len, GEM_TTS_CAP - len);
                if (n == -ESP_ERR_HTTP_EAGAIN) continue;
                if (n <= 0) break;
                len += n;
                if (len >= GEM_TTS_CAP) break;
            }
        } else {
            snprintf(err, errcap, "Không kết nối được Gemini TTS");
        }
        resp[len] = '\0';
        esp_http_client_close(h);
        esp_http_client_cleanup(h);
        free(body);
        if (!status) break;
        if (status / 100 != 2) {
            api_error(status, resp, err, errcap);
            ESP_LOGW(TAG, "tts (gemini) -> %d %.300s", status, resp);
            if (status == 400 && attempt == 0) continue;   /* maybe the format: retry with defaults */
            break;
        }
        cJSON *j = cJSON_Parse(resp);
        const char *data = j ? gemini_audio_data(j) : NULL;
        if (!data) {
            snprintf(err, errcap, "Gemini không trả âm thanh");
            cJSON_Delete(j);
            break;
        }
        /* Decode in slices straight into the resampler (multiple of 4 chars). */
        size_t dl = strlen(data);
        uint8_t pcmb[3072];
        bool first = true;
        r->step = 1.0f;
        r->t = 0;
        size_t samples = 0;
        uint8_t odd = 0;
        bool have_odd = false;
        for (size_t i = 0; i < dl && !r->aborted; i += 4096) {
            size_t n = dl - i < 4096 ? dl - i : 4096;
            size_t b = b64_dec(data + i, n, pcmb);
            uint8_t *p = pcmb;
            if (first) {
                first = false;
                if (b >= 44 && !memcmp(p, "RIFF", 4)) {
                    uint32_t rate;
                    memcpy(&rate, p + 24, 4);
                    if (rate >= 8000 && rate <= 48000) r->step = (float)rate / OUT_RATE;
                    p += 44;
                    b -= 44;
                }
            }
            if (have_odd && b) {   /* glue a sample split across slices */
                int16_t s16 = (int16_t)(odd | (p[0] << 8));
                rs_push(r, &s16, 1);
                p++;
                b--;
                have_odd = false;
            }
            rs_push(r, (const int16_t *)p, b / 2);
            samples += b / 2;
            if (b & 1) {
                odd = p[b - 1];
                have_odd = true;
            }
        }
        cJSON_Delete(j);
        rs_flush(r);
        if (r->aborted) ret = ESP_ERR_INVALID_STATE;
        else if (samples) ret = ESP_OK;
        else snprintf(err, errcap, "Gemini TTS rỗng");
        break;
    }
    free(resp);
    return ret;
}

/* ------------------------------------------------------------------- STT */

static void wav_header(uint8_t *h, uint32_t data_bytes)
{
    uint32_t rate = OUT_RATE, byte_rate = OUT_RATE * 2, riff = 36 + data_bytes;
    memcpy(h, "RIFF", 4);
    memcpy(h + 4, &riff, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    uint32_t fmt_len = 16;
    uint16_t pcm = 1, ch = 1, align = 2, bits = 16;
    memcpy(h + 16, &fmt_len, 4);
    memcpy(h + 20, &pcm, 2);
    memcpy(h + 22, &ch, 2);
    memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &byte_rate, 4);
    memcpy(h + 32, &align, 2);
    memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &data_bytes, 4);
}

esp_err_t llm_stt(const int16_t *pcm, size_t frames, char *out, size_t cap, char *err, size_t errcap)
{
    out[0] = '\0';
    err[0] = '\0';
    if (frames < OUT_RATE / 4) {
        snprintf(err, errcap, "Nói ngắn quá");
        return ESP_ERR_INVALID_SIZE;
    }
    llm_cfg_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *url = malloc(LLM_URL_MAX + 32);
    char *head = malloc(512), *tail = malloc(512);
    esp_err_t ret = ESP_FAIL;
    if (!c || !url || !head || !tail) {
        snprintf(err, errcap, "Hết bộ nhớ");
        ret = ESP_ERR_NO_MEM;
        goto out;
    }
    llm_cfg_load(c);
    const char *base = c->stt_url[0] ? c->stt_url : c->url;
    const char *key = c->stt_key[0] ? c->stt_key : c->key;
    if (!c->stt_url[0] && !strcmp(c->prov, "anthropic")) {
        snprintf(err, errcap, "Anthropic không có STT: đặt stt_url");
        goto out;
    }
    if (is_gemini(base, c->stt_model)) {
        ret = gemini_stt(c, base, key, pcm, frames, out, cap, err, errcap);
        goto out;
    }
    make_url(base, "/audio/transcriptions", url, LLM_URL_MAX + 32);

    static const char *B = "----DouLLMBoundary7f3a";
    uint32_t data_bytes = frames * 2;
    int hl = snprintf(head, 512,
                      "--%s\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n%s\r\n"
                      "--%s\r\nContent-Disposition: form-data; name=\"response_format\"\r\n\r\njson\r\n",
                      B, c->stt_model, B);
    if (c->lang[0]) {
        hl += snprintf(head + hl, 512 - hl,
                       "--%s\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\n%s\r\n", B, c->lang);
    }
    hl += snprintf(head + hl, 512 - hl,
                   "--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"dou.wav\"\r\n"
                   "Content-Type: audio/wav\r\n\r\n",
                   B);
    int tl = snprintf(tail, 512, "\r\n--%s--\r\n", B);
    uint8_t wav[44];
    wav_header(wav, data_bytes);
    int total = hl + 44 + data_bytes + tl;

    char ctype[80];
    snprintf(ctype, sizeof(ctype), "multipart/form-data; boundary=%s", B);
    esp_http_client_handle_t h = http_post(url, "openai", key, ctype, 60000);
    if (!h) {
        snprintf(err, errcap, "Hết bộ nhớ");
        goto out;
    }
    ESP_LOGI(TAG, "stt %s model=%s %.1fs", url, c->stt_model, (double)frames / OUT_RATE);
    if (esp_http_client_open(h, total) != ESP_OK || !http_write_all(h, head, hl) || !http_write_all(h, wav, 44) ||
        !http_write_all(h, pcm, data_bytes) || !http_write_all(h, tail, tl)) {
        snprintf(err, errcap, "Không gửi được âm thanh");
    } else {
        esp_http_client_fetch_headers(h);
        int status = esp_http_client_get_status_code(h);
        char *resp = http_read_body(h, NULL);
        if (status / 100 != 2) {
            api_error(status, resp, err, errcap);
            ESP_LOGW(TAG, "stt -> %d %.300s", status, resp ? resp : "");
        } else {
            cJSON *o = resp ? cJSON_Parse(resp) : NULL;
            const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(o, "text"));
            if (text) {
                strlcpy(out, text, cap);
                clean_reply(out);
                ret = out[0] ? ESP_OK : ESP_ERR_NOT_FOUND;
                if (!out[0]) snprintf(err, errcap, "Không nghe rõ");
            } else {
                snprintf(err, errcap, "STT trả về lạ");
            }
            cJSON_Delete(o);
        }
        free(resp);
    }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
out:
    free(c);
    free(url);
    free(head);
    free(tail);
    return ret;
}

/* ------------------------------------------------------------------- TTS */


static void rs_flush(rs_t *r)
{
    if (r->on && !r->aborted && !r->sink(r->obuf, r->on, r->ctx)) r->aborted = true;
    r->on = 0;
}

static void rs_push(rs_t *r, const int16_t *in, size_t n)
{
    for (size_t i = 0; i < n && !r->aborted; i++) {
        int16_t x = in[i];
        if (r->step == 1.0f) {
            r->obuf[r->on++] = x;
        } else {
            while (r->t <= 1.0f) {
                r->obuf[r->on++] = (int16_t)(r->prev + (x - r->prev) * r->t);
                r->t += r->step;
                if (r->on == sizeof(r->obuf) / sizeof(r->obuf[0])) rs_flush(r);
            }
            r->t -= 1.0f;
            r->prev = x;
        }
        if (r->on == sizeof(r->obuf) / sizeof(r->obuf[0])) rs_flush(r);
    }
}

/* MP3 replies (OpenAI's default, ElevenLabs, most cloud TTS): decoded with minimp3,
 * which the firmware already carries. Bytes are buffered until whole frames. */
#define MP3_BUF (16 * 1024)
typedef struct {
    mp3dec_t dec;
    int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    int16_t mono[MINIMP3_MAX_SAMPLES_PER_FRAME / 2];
    uint8_t buf[MP3_BUF];
    size_t len;
    int hz;
} mp3_t;

static mp3_t *mp3_new(void)
{
    mp3_t *m = heap_caps_calloc(1, sizeof(mp3_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (m) mp3dec_init(&m->dec);
    return m;
}

/* Feeds bytes (NULL = end of stream), decodes what it can; returns samples out at the source rate. */
static size_t mp3_feed(mp3_t *m, rs_t *r, const uint8_t *data, size_t n)
{
    size_t made = 0;
    bool end = data == NULL;
    while (n || end) {
        size_t take = MP3_BUF - m->len < n ? MP3_BUF - m->len : n;
        if (take) {
            memcpy(m->buf + m->len, data, take);
            m->len += take;
            data += take;
            n -= take;
        }
        size_t off = 0;
        /* minimp3 wants to see the next frame header, so keep a tail unless the stream ended */
        while (m->len - off > (end ? 0 : 2048) && !r->aborted) {
            mp3dec_frame_info_t info;
            int samples = mp3dec_decode_frame(&m->dec, m->buf + off, m->len - off, m->pcm, &info);
            if (!info.frame_bytes) {
                if (end) off = m->len;
                break;
            }
            off += info.frame_bytes;
            if (samples <= 0) continue;
            if (info.hz && info.hz != m->hz) {
                m->hz = info.hz;
                r->step = (float)info.hz / OUT_RATE;
            }
            const int16_t *mono = m->pcm;
            if (info.channels == 2) {
                for (int i = 0; i < samples; i++) m->mono[i] = (int16_t)(((int)m->pcm[2 * i] + m->pcm[2 * i + 1]) / 2);
                mono = m->mono;
            }
            rs_push(r, mono, samples);
            made += samples;
        }
        memmove(m->buf, m->buf + off, m->len - off);
        m->len -= off;
        if (end) break;
        if (!take && n && !off) m->len = 0;   /* a full buffer with no frame in it: junk, drop it */
    }
    return made;
}

esp_err_t llm_tts(const char *text, llm_pcm_sink_t sink, void *ctx, char *err, size_t errcap)
{
    err[0] = '\0';
    llm_cfg_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *url = malloc(LLM_URL_MAX + 32);
    uint8_t *buf = heap_caps_malloc(4096 + 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    rs_t *r = heap_caps_calloc(1, sizeof(rs_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_err_t ret = ESP_FAIL;
    esp_http_client_handle_t h = NULL;
    char *body = NULL;
    mp3_t *mp3 = NULL;
    if (!c || !url || !buf || !r) {
        snprintf(err, errcap, "Hết bộ nhớ");
        goto out;
    }
    llm_cfg_load(c);
    if (!c->tts_model[0] || !strcmp(c->tts_model, "off")) {
        ret = ESP_ERR_NOT_SUPPORTED;
        goto out;
    }
    const char *base = c->tts_url[0] ? c->tts_url : c->url;
    const char *key = c->tts_key[0] ? c->tts_key : c->key;
    if (!c->tts_url[0] && !strcmp(c->prov, "anthropic")) {
        snprintf(err, errcap, "Anthropic không có TTS: đặt tts_url");
        goto out;
    }
    if (is_gemini(base, c->tts_model)) {
        r->sink = sink;
        r->ctx = ctx;
        ret = gemini_tts(c, base, key, text, r, err, errcap);
        goto out;
    }
    make_url(base, "/audio/speech", url, LLM_URL_MAX + 32);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "model", c->tts_model);
    cJSON_AddStringToObject(o, "input", text);
    cJSON_AddStringToObject(o, "voice", c->tts_voice);
    cJSON_AddStringToObject(o, "response_format", c->tts_fmt[0] ? c->tts_fmt : "pcm");
    body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!body) goto out;

    h = http_post(url, "openai", key, "application/json", 60000);
    if (!h) goto out;
    size_t blen = strlen(body);
    ESP_LOGI(TAG, "tts %s model=%s voice=%s", url, c->tts_model, c->tts_voice);
    if (esp_http_client_open(h, blen) != ESP_OK || !http_write_all(h, body, blen)) {
        snprintf(err, errcap, "Không kết nối được TTS");
        goto out;
    }
    esp_http_client_fetch_headers(h);
    int status = esp_http_client_get_status_code(h);
    if (status / 100 != 2) {
        char *resp = http_read_body(h, NULL);
        api_error(status, resp, err, errcap);
        ESP_LOGW(TAG, "tts -> %d %.300s", status, resp ? resp : "");
        free(resp);
        goto out;
    }

    r->sink = sink;
    r->ctx = ctx;
    int in_rate = c->tts_rate;
    bool first = true;
    size_t carry = 0;    /* an odd byte left from the last read */
    size_t total = 0;
    for (;;) {
        int n = esp_http_client_read(h, (char *)buf + carry, 4096);
        if (n < 0 && n == -ESP_ERR_HTTP_EAGAIN) continue;
        if (n <= 0) break;
        size_t len = carry + n;
        uint8_t *p = buf;
        if (first) {
            first = false;
            if (len >= 44 && !memcmp(p, "RIFF", 4) && !memcmp(p + 8, "WAVE", 4)) {
                uint32_t rate;
                memcpy(&rate, p + 24, 4);
                if (rate >= 8000 && rate <= 48000) in_rate = rate;
                p += 44;
                len -= 44;
            } else if (len >= 3 && (!memcmp(p, "ID3", 3) || (p[0] == 0xFF && (p[1] & 0xE0) == 0xE0))) {
                mp3 = mp3_new();
                if (!mp3) {
                    snprintf(err, errcap, "Hết bộ nhớ (MP3)");
                    goto out;
                }
            }
            r->step = (float)in_rate / OUT_RATE;
            r->t = 0;
        }
        if (mp3) {
            total += mp3_feed(mp3, r, p, len);
            carry = 0;
            if (r->aborted) break;
            continue;
        }
        size_t samples = len / 2;
        rs_push(r, (const int16_t *)p, samples);
        total += samples;
        carry = len & 1;
        if (carry) buf[0] = p[len - 1];
        if (r->aborted) break;
    }
    if (mp3) total += mp3_feed(mp3, r, NULL, 0);   /* the last frames */
    rs_flush(r);
    if (r->aborted) {
        ret = ESP_ERR_INVALID_STATE;
    } else if (!total) {
        snprintf(err, errcap, "TTS không có âm thanh");
    } else {
        ret = ESP_OK;
        ESP_LOGI(TAG, "tts %.1fs at %d Hz", (double)total / in_rate, in_rate);
    }
out:
    if (h) {
        esp_http_client_close(h);
        esp_http_client_cleanup(h);
    }
    free(body);
    free(c);
    free(url);
    free(buf);
    free(r);
    free(mp3);
    return ret;
}
