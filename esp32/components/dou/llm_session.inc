/* ---- LLM Direct mode (aicw_host = "llm"), included by aicw_chat_session.c ----
 *
 * Push-to-talk turns skip the bridge: the session task collects the mic PCM,
 * then a worker task runs STT -> chat -> TTS against the configured LLM API
 * (llm_direct.c) and feeds the same events and speech buffer the bridge path
 * uses, so Dou's face, captions and speaker behave exactly as before.
 * A new press or a cancel bumps s_gen; the worker checks it between steps and
 * on every speech chunk, and stale events are dropped by dou_hatch_turn_event().
 */
#if CONFIG_DOU_LLM_DIRECT

#include "llm_direct.h"

#define LLM_PCM_MAX (RATE * 2 * 30)   /* 30 s per press */
#define LLM_REPLY_MAX 4096

typedef struct {
    uint32_t gen;
    int16_t *pcm;      /* owned by the job; NULL for a typed turn */
    size_t frames;
    char *text;        /* typed turn, owned by the job */
} llm_job_t;

static bool s_llm;                 /* aicw_host == "llm" (session task's view) */
static uint8_t *s_llm_pcm;         /* capture buffer, PSRAM */
static size_t s_llm_len;
static QueueHandle_t s_llm_jobs;
static bool s_llm_url_shown;

static void llm_refresh(void)
{
    char host[DOU_HOST_MAX + 1];
    aicw_host_get(host);
    s_llm = !strcmp(host, "llm");
}

/* emit() belongs to the network task; the worker has its own buffer. */
static void llm_emit(dou_hatch_ev_t type, uint32_t gen, const char *text)
{
    static ev_t ev;   /* worker task only */
    ev.type = type;
    ev.gen = gen;
    strlcpy(ev.text, text ? text : "", sizeof(ev.text));
    xQueueSend(s_events, &ev, pdMS_TO_TICKS(100));
}

static bool llm_stale(uint32_t gen) { return gen != atomic_load(&s_gen); }

/* Cuts a UTF-8 string to fit cap without splitting a character. */
static void utf8_copy(char *dst, const char *src, size_t cap)
{
    size_t n = strlcpy(dst, src, cap);
    if (n < cap) return;
    size_t i = cap - 1;
    while (i > 0 && ((unsigned char)dst[i] & 0xC0) == 0x80) i--;
    dst[i] = '\0';
}

typedef struct {
    uint32_t gen;
    size_t frames;
} llm_sink_ctx_t;

static bool llm_sink(const int16_t *pcm, size_t frames, void *arg)
{
    llm_sink_ctx_t *c = arg;
    const uint8_t *p = (const uint8_t *)pcm;
    size_t len = frames * 2;
    while (len) {
        if (llm_stale(c->gen)) return false;
        size_t n = xStreamBufferSend(s_out, p, len, pdMS_TO_TICKS(200));
        p += n;
        len -= n;
    }
    c->frames += frames;
    return true;
}

static void llm_run(llm_job_t *j)
{
    char err[160];
    char *heard = heap_caps_malloc(TEXT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *reply = heap_caps_malloc(LLM_REPLY_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!heard || !reply) {
        if (j->text) dou_hatch_console("error", "out of memory", NULL);
        else llm_emit(DOU_HATCH_EV_ERROR, j->gen, "Hết bộ nhớ");
        goto out;
    }

    if (j->text) {   /* typed on the serial console: the reply goes back there */
        if (llm_chat(j->text, reply, LLM_REPLY_MAX, err, sizeof(err)) == ESP_OK) {
            dou_hatch_console("text", reply, "\"msg\":0");
            dou_hatch_console("done", NULL, "\"messages\":1,\"complete\":true");
        } else {
            dou_hatch_console("error", err, NULL);
        }
        goto out;
    }

    int64_t t0 = now_us();
    if (llm_stt(j->pcm, j->frames, heard, TEXT_MAX, err, sizeof(err)) != ESP_OK) {
        if (!llm_stale(j->gen)) llm_emit(DOU_HATCH_EV_ERROR, j->gen, err);
        goto out;
    }
    if (llm_stale(j->gen)) goto out;
    ESP_LOGI(TAG, "llm heard (%.1fs): %s", (now_us() - t0) / 1e6, heard);
    llm_emit(DOU_HATCH_EV_HEARD, j->gen, heard);

    if (llm_chat(heard, reply, LLM_REPLY_MAX, err, sizeof(err)) != ESP_OK) {
        if (!llm_stale(j->gen)) llm_emit(DOU_HATCH_EV_ERROR, j->gen, err);
        goto out;
    }
    if (llm_stale(j->gen)) goto out;
    ESP_LOGI(TAG, "llm reply (%.1fs): %s", (now_us() - t0) / 1e6, reply);
    portENTER_CRITICAL(&s_lock);
    utf8_copy(s_reply, reply, TEXT_MAX);
    s_reply_frames = 0;            /* unknown until the speech is in */
    s_reply_audio_done = false;
    portEXIT_CRITICAL(&s_lock);
    llm_emit(DOU_HATCH_EV_REPLY, j->gen, reply);

    llm_sink_ctx_t sc = { j->gen, 0 };
    if (llm_tts_enabled()) {
        esp_err_t e = llm_tts(reply, llm_sink, &sc, err, sizeof(err));
        if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) ESP_LOGW(TAG, "tts: %s (captions only)", err);
    }
    if (llm_stale(j->gen)) goto out;
    portENTER_CRITICAL(&s_lock);
    s_reply_frames = sc.frames;
    s_reply_audio_done = true;
    portEXIT_CRITICAL(&s_lock);
    llm_emit(DOU_HATCH_EV_DONE, j->gen, "");
    ESP_LOGI(TAG, "llm turn %.1fs, %.1fs of speech", (now_us() - t0) / 1e6, (double)sc.frames / RATE);
out:
    free(heard);
    free(reply);
}

static void llm_worker(void *arg)
{
    (void)arg;
    llm_job_t j;
    for (;;) {
        if (xQueueReceive(s_llm_jobs, &j, portMAX_DELAY) != pdTRUE) continue;
        llm_run(&j);
        free(j.pcm);
        free(j.text);
    }
}

static bool llm_start(void)
{
    if (s_llm_jobs) return true;
    s_llm_pcm = heap_caps_malloc(LLM_PCM_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_llm_jobs = xQueueCreateWithCaps(2, sizeof(llm_job_t), MALLOC_CAP_SPIRAM);
    if (!s_llm_pcm || !s_llm_jobs ||
        xTaskCreatePinnedToCoreWithCaps(llm_worker, "llm_turn", 16 * 1024, NULL, 5, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "llm start failed");
        return false;
    }
    return true;
}

static void llm_queue(llm_job_t *j)
{
    if (xQueueSend(s_llm_jobs, j, pdMS_TO_TICKS(500)) != pdTRUE) {
        if (j->text) dou_hatch_console("error", "BUSY", NULL);
        else emit(DOU_HATCH_EV_ERROR, j->gen, "Dou đang bận");
        free(j->pcm);
        free(j->text);
    }
}

/* Mic PCM from the voice task into the capture buffer. */
static void llm_pump(void)
{
    while (s_sending) {
        size_t room = LLM_PCM_MAX - s_llm_len;
        uint8_t junk[512];
        uint8_t *dst = room ? s_llm_pcm + s_llm_len : junk;
        size_t cap = room ? room : sizeof(junk);
        size_t n = xStreamBufferReceive(s_in, dst, cap, 0);
        if (!n) return;
        if (room) s_llm_len += n;
    }
}

/* Returns true when the command was handled in LLM mode. */
static bool llm_handle_cmd(cmd_t *c)
{
    if (c->type == CMD_FORGET) {
        bool was = s_llm;
        llm_refresh();
        s_llm_url_shown = false;
        if (s_llm && !was && s_sock >= 0) ws_close("llm mode");
        if (s_llm) return true;
        return false;   /* back to the bridge: let it reconnect */
    }
    if (!s_llm) return false;
    switch (c->type) {
    case CMD_BEGIN:
        reset_reply();
        s_text_turn = false;
        s_turn = c->gen;
        s_llm_len = 0;
        s_sending = false;
        if (!llm_start()) {
            emit(DOU_HATCH_EV_ERROR, c->gen, "Hết bộ nhớ");
        } else if (!llm_cfg_ready()) {
            emit(DOU_HATCH_EV_ERROR, c->gen, "Chưa nhập API key");
        } else if (!dou_wifi_connected()) {
            emit(DOU_HATCH_EV_ERROR, c->gen, "Chưa có Wi-Fi");
        } else {
            s_sending = true;
        }
        if (!s_sending) s_turn = 0;
        break;
    case CMD_END:
        if (c->gen != s_turn || !s_sending) break;
        llm_pump();
        s_sending = false;
        s_turn = 0;
        {
            llm_job_t j = { c->gen, NULL, s_llm_len / 2, NULL };
            j.pcm = heap_caps_malloc(s_llm_len ? s_llm_len : 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!j.pcm) {
                emit(DOU_HATCH_EV_ERROR, c->gen, "Hết bộ nhớ");
                break;
            }
            memcpy(j.pcm, s_llm_pcm, s_llm_len);
            llm_queue(&j);
        }
        break;
    case CMD_CANCEL:
        if (s_turn && c->gen == s_turn) {
            s_turn = 0;
            s_sending = false;
        }
        break;
    case CMD_TEXT: {
        llm_job_t j = { atomic_load(&s_gen), NULL, 0, c->text };
        c->text = NULL;
        if (!llm_start() || !llm_cfg_ready()) {
            dou_hatch_console("error", "LLM NOT SET UP (open the web page or >llm_key=)", NULL);
            free(j.text);
        } else {
            dou_hatch_console("sent", NULL, "\"bytes\":%u", (unsigned)strlen(j.text));
            llm_queue(&j);
        }
        break;
    }
    case CMD_CONNECT:
        if (!dou_wifi_connected()) dou_hatch_report(DOU_HATCH_OFFLINE, "Chờ Wi-Fi");
        else if (!llm_cfg_ready()) dou_hatch_report(DOU_HATCH_UNREACHABLE, "Chưa nhập API key");
        else dou_hatch_report(DOU_HATCH_REACHABLE, llm_web_url()[0] ? llm_web_url() : "LLM sẵn sàng");
        break;
    default:
        break;
    }
    return true;
}

#define PORTAL_AFTER_US (30 * 1000000LL)   /* offline this long: open the setup hotspot */
#define PORTAL_LINGER_US (90 * 1000000LL)  /* online this long: close it */

/* The setup hotspot: up while the gadget can't reach a network, down once it can. */
static void llm_portal_tick(void)
{
    static int64_t changed;       /* when connectivity last flipped */
    static bool was_up;
    static bool shown;
    bool up = dou_wifi_connected();
    int64_t t = now_us();
    if (up != was_up || !changed) {
        was_up = up;
        changed = t;
    }
    if (!up) {
        dou_wifi_status_t ws;
        dou_wifi_status(&ws);
        bool nothing_saved = ws.state == DOU_WIFI_NO_NETWORK || ws.state == DOU_WIFI_OFF;
        if (!llm_portal_active() && (nothing_saved || t - changed >= PORTAL_AFTER_US)) {
            llm_portal_start();
            shown = false;
        }
        if (llm_portal_active() && !shown) {
            char d[48];
            snprintf(d, sizeof(d), "Wi-Fi %s > 192.168.4.1", llm_portal_ssid());
            dou_hatch_report(DOU_HATCH_OFFLINE, d);
            shown = true;
        }
    } else if (llm_portal_active() && t - changed >= PORTAL_LINGER_US) {
        llm_portal_stop();
        s_llm_url_shown = false;   /* show the home-network address again */
    }
}

/* Runs every session loop. Returns true when the LLM mode owns this pass. */
static bool llm_tick(void)
{
    static int64_t next_web;
    llm_portal_tick();
    llm_telegram_start();   /* idles until a bot token is set */
    if (dou_wifi_connected() || llm_portal_active()) {
        if (now_us() >= next_web) {
            next_web = now_us() + 3000000LL;
            llm_web_start();   /* in bridge mode too, so the page can switch modes */
        }
        if (s_llm && !s_llm_url_shown && llm_web_url()[0]) {
            s_llm_url_shown = true;
            dou_hatch_report(DOU_HATCH_UNTESTED, llm_web_url());
            ESP_LOGI(TAG, "LLM Direct: open %s to set the API key and chat", llm_web_url());
        }
    } else {
        s_llm_url_shown = false;
    }
    if (!s_llm) return false;
    llm_pump();
    return true;
}

#endif /* CONFIG_DOU_LLM_DIRECT */
