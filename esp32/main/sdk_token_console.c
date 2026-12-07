/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "sdk_token_console.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

#include "esp_wifi.h"
#include "identity.h"
#include "wifi_known.h"
#include "wifi_mgr.h"
#include "network_proxy_tls.h"
#if CONFIG_DOU_ENABLED
#include "dou_link.h"
#endif
#include "token_fp.h"

// The chip's own USB port, where it has one and the log goes to it.
#define USJ_CONSOLE (SOC_USB_SERIAL_JTAG_SUPPORTED && \
                     (CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG))
#if USJ_CONSOLE
#include "driver/usb_serial_jtag.h"
#include "hal/usb_serial_jtag_ll.h"
#endif

static const char *TAG = "link.sdk_token";

#define COMMAND "sdk_token="
// SDK-token or per-network proxy JSON command, including the leading '>'.
#define COMMAND_LINE_MAX 1024

static bool proxy_command(const char *line) {
    const char *prefix = "wifi_proxy=";
    if (strncmp(line, prefix, strlen(prefix))) return false;
    cJSON *root = cJSON_Parse(line + strlen(prefix));
    cJSON *ssid = cJSON_GetObjectItemCaseSensitive(root, "ssid");
    cJSON *object = cJSON_GetObjectItemCaseSensitive(root, "proxy");
    network_proxy_config_t proxy = {0};
    const char *result = "error invalid";
    if (!cJSON_IsString(ssid) || !ssid->valuestring[0]
        || strlen(ssid->valuestring) > WIFI_KNOWN_SSID_MAX) goto done;
    if (object) {
        if (!network_proxy_parse(object, &proxy)) goto done;
#if CONFIG_DOU_ENABLED
        result = dou_link_wifi_proxy_set(ssid->valuestring, &proxy) ? "saving" : "error busy_or_unknown_network";
#else
        bool ok = wifi_known_set_proxy(ssid->valuestring, &proxy);
        network_proxy_config_t check;
        ok = ok && wifi_known_get_proxy(ssid->valuestring, &check)
             && network_proxy_equal(&check, &proxy);
        network_proxy_wipe(&check, sizeof(check));
        result = ok ? "saved" : "error storage_or_unknown_network";
        wifi_config_t current;
        if (ok && esp_wifi_get_config(WIFI_IF_STA, &current) == ESP_OK
            && !strncmp((const char *)current.sta.ssid, ssid->valuestring, sizeof(current.sta.ssid))) {
            // The normal reconnect path picks up the stored proxy.
            network_proxy_set_active(&proxy);
        }
#endif
    } else {
#if CONFIG_DOU_ENABLED
        int state = dou_link_wifi_proxy_get(ssid->valuestring, &proxy);
#else
        int state = wifi_known_get_proxy(ssid->valuestring, &proxy) ? 0 : -1;
#endif
        if (state < 0) { result = state == -2 ? "error storage" : "error unknown_network"; goto done; }
        // Status deliberately excludes user names and passwords.
        cJSON *status = cJSON_CreateObject();
        bool built = status && cJSON_AddStringToObject(status, "ssid", ssid->valuestring)
            && cJSON_AddStringToObject(status, "type", proxy.type == NETWORK_PROXY_OFF ? "off"
                : proxy.type == NETWORK_PROXY_HTTP ? "http" : proxy.type == NETWORK_PROXY_SOCKS5 ? "socks5" : "invalid")
            && cJSON_AddStringToObject(status, "host", proxy.host)
            && cJSON_AddNumberToObject(status, "port", proxy.port)
            && cJSON_AddBoolToObject(status, "authenticated", proxy.username[0] != 0)
            && cJSON_AddBoolToObject(status, "saving", state == 1);
        char *text = built ? cJSON_PrintUnformatted(status) : NULL;
        if (text) printf("@wifi_proxy %s\n", text);
        else printf("@wifi_proxy error memory\n");
        cJSON_free(text);
        cJSON_Delete(status);
        result = NULL;
    }
done:
    network_proxy_wipe(&proxy, sizeof(proxy));
    network_proxy_delete_json(root);
    if (result) printf("@wifi_proxy %s\n", result);
    fflush(stdout);
    return true;
}

#if CONFIG_DOU_AICW_BRIDGE
#include "dou_chat.h"
#include "dou_settings.h"
#include "dou_wifi.h"
#if CONFIG_DOU_LLM_DIRECT
#include "llm_direct.h"
#endif

// AICW Stick setup: >wifi=<ssid>\t<password> and >aicw_host=<ip:port>.
static bool aicw_command(const char *line) {
    if (!strncmp(line, "aicw_host=", 10)) {
        bool ok = aicw_host_set(line + 10);
        if (ok) dou_hatch_config_changed();
        printf("@aicw_host %s\n", ok ? "ok" : "error invalid");
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "wifi=", 5)) {
        char ssid[DOU_SSID_MAX + 1] = {0}, pass[DOU_PASS_MAX + 1] = {0};
        const char *v = line + 5, *tab = strchr(v, '\t');
        size_t sl = tab ? (size_t)(tab - v) : strlen(v);
        if (!sl || sl > DOU_SSID_MAX || (tab && strlen(tab + 1) > DOU_PASS_MAX)) {
            printf("@wifi error invalid\n");
        } else {
            memcpy(ssid, v, sl);
            if (tab) strlcpy(pass, tab + 1, sizeof(pass));
            dou_settings_set_wifi_on(true);
            dou_settings_set_wifi(ssid, pass);
            dou_wifi_apply();
            printf("@wifi ok\n");
        }
        network_proxy_wipe(pass, sizeof(pass));
        fflush(stdout);
        return true;
    }
#if CONFIG_DOU_LLM_DIRECT
    // LLM Direct: >llm_<field>=<value> (llm_key=sk-..., llm_model=gpt-4o-mini, ...),
    // >llm_status, >llm_reset. >aicw_host=llm turns the push-to-talk button over to it.
    if (!strcmp(line, "llm_status")) {
        llm_cfg_t *c = malloc(sizeof(*c));
        if (c) {
            llm_cfg_load(c);
            size_t kl = strlen(c->key);
            printf("@llm_status {\"ready\":%s,\"prov\":\"%s\",\"url\":\"%s\",\"model\":\"%s\","
                   "\"key\":\"%s\",\"stt\":\"%s\",\"tts\":\"%s\",\"web\":\"%s\"}\n",
                   llm_cfg_ready() ? "true" : "false", c->prov, c->url, c->model,
                   kl ? (kl > 8 ? c->key + kl - 4 : "set") : "", c->stt_model, c->tts_model, llm_web_url());
            free(c);
        }
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "llm_reset")) {
        llm_history_clear();
        printf("@llm_reset ok\n");
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "llm_", 4) && strchr(line, '=')) {
        const char *eq = strchr(line, '=');
        char field[24];
        size_t fl = (size_t)(eq - line - 4);
        bool ok = fl && fl < sizeof(field);
        if (ok) {
            memcpy(field, line + 4, fl);
            field[fl] = '\0';
            ok = llm_cfg_set(field, eq + 1);
        }
        if (ok) dou_hatch_config_changed();
        printf("@llm %s\n", ok ? "ok" : "error invalid");
        fflush(stdout);
        return true;
    }
#endif
    if (!strcmp(line, "aicw_status")) {
        dou_hatch_status_t st;
        dou_hatch_status(&st);
        char host[DOU_HOST_MAX + 1];
        aicw_host_get(host);
        printf("@aicw_status {\"wifi\":%s,\"host\":\"%s\",\"state\":\"%s\",\"detail\":\"%s\"}\n",
               dou_wifi_connected() ? "true" : "false", host, dou_hatch_state_name(st.state), st.detail);
        fflush(stdout);
        return true;
    }
    return false;
}
#endif

bool sdk_token_console_command(const char *line) {
    if (proxy_command(line)) return true;
#if CONFIG_DOU_AICW_BRIDGE
    if (aicw_command(line)) return true;
#endif
    if (strncmp(line, COMMAND, strlen(COMMAND)) != 0) return false;
    const char *token = line + strlen(COMMAND);
    if (!identity_sdk_token_valid(token)) {
        ESP_LOGW(TAG, "not an SDK token");
        printf("@sdk_token error invalid\n");
        fflush(stdout);
        return true;
    }
    if (!identity_set_sdk_token(token)) {
        ESP_LOGE(TAG, "couldn't store the SDK token");
        printf("@sdk_token error storage\n");
        fflush(stdout);
        return true;
    }
    char fp[TOKEN_FP_TEXT_LEN];
    ESP_LOGI(TAG, "stored the SDK token (%s), restarting to use it", token_fp_text(token, fp));
    printf("@sdk_token ok\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(500));   // let the answer reach the host
    esp_restart();
    return true;
}

// Collects bytes into a line and runs it on '\n' if it starts with '>'.
// Longer lines are dropped.
typedef struct {
    char buf[COMMAND_LINE_MAX];
    size_t len;
    bool overflow;
} line_reader_t;

static void feed(line_reader_t *r, char c) {
    if (c == '\r') return;
    if (c != '\n') {
        if (r->len < sizeof(r->buf) - 1) {
            r->buf[r->len++] = c;
        } else {
            r->overflow = true;
        }
        return;
    }
    r->buf[r->len] = '\0';
    if (!r->overflow && r->buf[0] == '>') sdk_token_console_command(r->buf + 1);
    network_proxy_wipe(r->buf, sizeof(r->buf));
    r->len = 0;
    r->overflow = false;
}

#if CONFIG_ESP_CONSOLE_UART
static void uart_task(void *arg) {
    (void)arg;
    line_reader_t r = {0};
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, &c, 1, portMAX_DELAY) == 1) feed(&r, (char)c);
    }
}
#endif

#if USJ_CONSOLE
static void usj_task(void *arg) {
    (void)arg;
    line_reader_t r = {0};
    for (;;) {
        uint8_t c;
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) == 1) feed(&r, (char)c);
    }
}
#endif

void sdk_token_console_start(void) {
#if CONFIG_ESP_CONSOLE_UART
    // With the driver installed, the log goes through it too, so it can't
    // interleave with what the driver sends.
    if (uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, COMMAND_LINE_MAX, 0, 0, NULL, 0) == ESP_OK) {
        uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
        xTaskCreate(uart_task, "sdk_token_uart", 4096, NULL, 3, NULL);
    } else {
        ESP_LOGW(TAG, "no console UART; can't set the SDK token over it");
    }
#endif
#if USJ_CONSOLE
    // Firmware flashed before this one can leave the port's interrupts on,
    // and they outlast a reset: M5Stack's CoreMatrix factory firmware leaves
    // the 1 ms start-of-frame one on, which the driver doesn't handle, so its
    // handler would run without end and stop the boot. The driver turns on
    // the ones it uses.
    usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = COMMAND_LINE_MAX;
    if (usb_serial_jtag_driver_install(&cfg) == ESP_OK) {
        xTaskCreate(usj_task, "sdk_token_usj", 4096, NULL, 3, NULL);
    } else {
        ESP_LOGW(TAG, "no USB Serial/JTAG driver; can't set the SDK token over it");
    }
#endif
}
