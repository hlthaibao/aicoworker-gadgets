/*
 * Telegram bot straight from the gadget (ESP-Claw style IM channel): the
 * gadget long-polls api.telegram.org over Wi-Fi, answers with the same LLM
 * and the same shared history as push-to-talk and the web page. No PC, no
 * phone app, no webhook: only outbound HTTPS.
 *
 * Who may talk to it: the chat ids in tg_allow. When tg_allow is empty, the
 * first person who writes to the bot becomes its owner (their id is saved).
 * Commands: /start, /status, /reset (forget the conversation), /id.
 *
 * The bot token is a secret: it is never logged, not even inside a URL.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "dou_wifi.h"
#include "llm_direct.h"

static const char *TAG = "llm_tg";

#define TG_HOST "https://api.telegram.org/bot"
#define POLL_S 25
#define RESP_CAP (32 * 1024)
#define REPLY_MAX 4000          /* Telegram's limit is 4096 */
#define STALE_S (15 * 60)       /* ignore messages older than this (gadget was off) */

static TaskHandle_t s_task;
static char s_status[64] = "off";
static char s_bot[40];

const char *llm_telegram_status(void) { return s_status; }

static void set_status(const char *fmt, const char *arg)
{
    snprintf(s_status, sizeof(s_status), fmt, arg ? arg : "");
}

/* One HTTPS call to the Bot API. body = NULL makes it a GET. Returns the parsed
 * JSON (caller deletes) or NULL; *http gets the status code. */
static cJSON *tg_call(const char *token, const char *method, const char *query, const char *body,
                      int timeout_ms, int *http)
{
    *http = 0;
    size_t ul = strlen(TG_HOST) + strlen(token) + strlen(method) + (query ? strlen(query) : 0) + 4;
    char *url = malloc(ul);
    char *resp = heap_caps_malloc(RESP_CAP + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    cJSON *out = NULL;
    if (!url || !resp) goto done;
    snprintf(url, ul, "%s%s/%s%s%s", TG_HOST, token, method, query ? "?" : "", query ? query : "");
    esp_http_client_config_t hc = {
        .url = url,
        .method = body ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = timeout_ms,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = true,
    };
    esp_http_client_handle_t h = esp_http_client_init(&hc);
    if (!h) goto done;
    if (body) esp_http_client_set_header(h, "Content-Type", "application/json");
    size_t bl = body ? strlen(body) : 0;
    if (esp_http_client_open(h, bl) == ESP_OK && (!bl || esp_http_client_write(h, body, bl) == (int)bl)) {
        esp_http_client_fetch_headers(h);
        *http = esp_http_client_get_status_code(h);
        size_t len = 0;
        for (;;) {
            int n = esp_http_client_read(h, resp + len, RESP_CAP - len);
            if (n == -ESP_ERR_HTTP_EAGAIN) continue;
            if (n <= 0) break;
            len += n;
            if (len >= RESP_CAP) break;
        }
        resp[len] = '\0';
        out = cJSON_Parse(resp);
    }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
done:
    free(url);
    free(resp);
    return out;
}

static void tg_send(const char *token, long long chat, const char *text)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "chat_id", (double)chat);
    cJSON_AddStringToObject(o, "text", text);
    char *b = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!b) return;
    int http;
    cJSON *r = tg_call(token, "sendMessage", NULL, b, 20000, &http);
    if (http != 200) ESP_LOGW(TAG, "sendMessage -> HTTP %d", http);
    cJSON_Delete(r);
    free(b);
}

static void tg_typing(const char *token, long long chat)
{
    char b[80];
    snprintf(b, sizeof(b), "{\"chat_id\":%lld,\"action\":\"typing\"}", chat);
    int http;
    cJSON_Delete(tg_call(token, "sendChatAction", NULL, b, 10000, &http));
}

/* tg_allow holds ids like "12345,-100678"; true when chat is listed. */
static bool allowed(const char *list, long long chat)
{
    char id[24];
    snprintf(id, sizeof(id), "%lld", chat);
    size_t il = strlen(id);
    for (const char *p = list; *p;) {
        while (*p == ',' || *p == ' ') p++;
        const char *e = p;
        while (*e && *e != ',' && *e != ' ') e++;
        if ((size_t)(e - p) == il && !strncmp(p, id, il)) return true;
        p = e;
    }
    return false;
}

static void handle(const char *token, cJSON *msg, llm_cfg_t *cfg, char *reply)
{
    cJSON *chat = cJSON_GetObjectItem(msg, "chat");
    cJSON *jid = cJSON_GetObjectItem(chat, "id");
    if (!cJSON_IsNumber(jid)) return;
    long long id = (long long)jid->valuedouble;
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "text"));
    cJSON *jdate = cJSON_GetObjectItem(msg, "date");
    time_t now = time(NULL);
    if (cJSON_IsNumber(jdate) && now > 1700000000 && now - (time_t)jdate->valuedouble > STALE_S) {
        ESP_LOGI(TAG, "skipping a message from %lld s ago", (long long)(now - (time_t)jdate->valuedouble));
        return;
    }
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(msg, "from"), "first_name"));
    char line[200];

    if (!cfg->tg_allow[0]) {
        /* Pairing: the first person to write owns the bot. */
        char idtxt[24];
        snprintf(idtxt, sizeof(idtxt), "%lld", id);
        if (llm_cfg_set("tg_allow", idtxt)) {
            strlcpy(cfg->tg_allow, idtxt, sizeof(cfg->tg_allow));
            ESP_LOGI(TAG, "paired with chat %lld", id);
            snprintf(line, sizeof(line),
                     "Chào %s! Mình là Dou. Từ giờ mình chỉ trả lời bạn (chat id %lld). "
                     "Gõ /reset để mình quên cuộc trò chuyện, /status để xem trạng thái.",
                     name ? name : "bạn", id);
            tg_send(token, id, line);
            if (!text || text[0] == '/') return;
        }
    }
    if (!allowed(cfg->tg_allow, id)) {
        ESP_LOGW(TAG, "chat %lld is not allowed", id);
        snprintf(line, sizeof(line), "Dou này đã có chủ. Chat id của bạn là %lld.", id);
        tg_send(token, id, line);
        return;
    }
    if (!text) {
        tg_send(token, id, "Hiện mình chỉ đọc được tin nhắn chữ. Muốn nói chuyện bằng giọng thì bấm nút trên Dou nhé.");
        return;
    }
    if (!strncmp(text, "/start", 6)) {
        snprintf(line, sizeof(line), "Mình là Dou, chạy model %s. Cứ nhắn đi!", cfg->model);
        tg_send(token, id, line);
        return;
    }
    if (!strncmp(text, "/reset", 6)) {
        llm_history_clear();
        tg_send(token, id, "Đã xoá trí nhớ cuộc trò chuyện.");
        return;
    }
    if (!strncmp(text, "/id", 3)) {
        snprintf(line, sizeof(line), "Chat id: %lld", id);
        tg_send(token, id, line);
        return;
    }
    if (!strncmp(text, "/status", 7)) {
        snprintf(line, sizeof(line), "Model: %s\nTrang web: %s\nRAM PSRAM trống: %u KB", cfg->model,
                 llm_web_url()[0] ? llm_web_url() : "(chưa có IP)",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
        tg_send(token, id, line);
        return;
    }
    if (!llm_cfg_ready()) {
        tg_send(token, id, "Dou chưa có API key. Mở trang web của Dou để nhập.");
        return;
    }
    tg_typing(token, id);
    char err[160];
    if (llm_chat(text, reply, REPLY_MAX, err, sizeof(err)) == ESP_OK) tg_send(token, id, reply);
    else {
        snprintf(line, sizeof(line), "Lỗi: %s", err);
        tg_send(token, id, line);
    }
}

static void tg_task(void *arg)
{
    (void)arg;
    llm_cfg_t *cfg = heap_caps_malloc(sizeof(*cfg), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *reply = heap_caps_malloc(REPLY_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char last_token[sizeof(cfg->tg_token)] = "";
    long long offset = 0;
    int backoff = 2;
    if (!cfg || !reply) {
        set_status("error: out of memory%s", NULL);
        for (;;) vTaskDelay(portMAX_DELAY);   /* a WithCaps task can't delete itself */
    }
    for (;;) {
        llm_cfg_load(cfg);
        if (!cfg->tg_token[0]) {
            set_status("off%s", NULL);
            last_token[0] = '\0';
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        if (!dou_wifi_connected()) {
            set_status("waiting for Wi-Fi%s", NULL);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        int http;
        if (strcmp(last_token, cfg->tg_token)) {
            /* New token: check it, learn the bot's name, and drop the old backlog offset. */
            cJSON *me = tg_call(cfg->tg_token, "getMe", NULL, NULL, 15000, &http);
            const char *u = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(me, "result"), "username"));
            if (http == 200 && u) {
                strlcpy(s_bot, u, sizeof(s_bot));
                set_status("ok @%s", s_bot);
                ESP_LOGI(TAG, "bot @%s online", s_bot);
                strlcpy(last_token, cfg->tg_token, sizeof(last_token));
                offset = 0;
                backoff = 2;
            } else {
                set_status(http == 401 || http == 404 ? "error: token sai%s" : "error: không gọi được Telegram%s", NULL);
                ESP_LOGW(TAG, "getMe -> HTTP %d", http);
                cJSON_Delete(me);
                vTaskDelay(pdMS_TO_TICKS(backoff * 1000));
                if (backoff < 60) backoff *= 2;
                continue;
            }
            cJSON_Delete(me);
        }
        char q[96];
        snprintf(q, sizeof(q), "timeout=%d&limit=5&offset=%lld&allowed_updates=%%5B%%22message%%22%%5D", POLL_S, offset);
        cJSON *r = tg_call(cfg->tg_token, "getUpdates", q, NULL, (POLL_S + 10) * 1000, &http);
        if (http != 200 || !r) {
            if (http == 409) set_status("error: token đang được dùng nơi khác (webhook?)%s", NULL);
            else if (http == 401) {
                set_status("error: token sai%s", NULL);
                last_token[0] = '\0';
            }
            ESP_LOGW(TAG, "getUpdates -> HTTP %d", http);
            cJSON_Delete(r);
            vTaskDelay(pdMS_TO_TICKS(backoff * 1000));
            if (backoff < 60) backoff *= 2;
            continue;
        }
        backoff = 2;
        set_status("ok @%s", s_bot);
        cJSON *u;
        cJSON_ArrayForEach(u, cJSON_GetObjectItem(r, "result")) {
            cJSON *uid = cJSON_GetObjectItem(u, "update_id");
            if (cJSON_IsNumber(uid)) offset = (long long)uid->valuedouble + 1;
            cJSON *msg = cJSON_GetObjectItem(u, "message");
            if (msg) handle(cfg->tg_token, msg, cfg, reply);
        }
        cJSON_Delete(r);
    }
}

void llm_telegram_start(void)
{
    if (s_task) return;
    if (xTaskCreatePinnedToCoreWithCaps(tg_task, "llm_tg", 16 * 1024, NULL, 3, &s_task, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "task failed");
    }
}
