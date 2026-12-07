/*
 * First setup without a cable, a PC or the phone app: when the gadget has no
 * Wi-Fi it opens its own hotspot "Dou-Setup-XXXX". Join it from anything with
 * a browser; the captive page (http://192.168.4.1/) lets you pick the home
 * Wi-Fi, paste the LLM API key and the Telegram bot token. Once the gadget is
 * on the home network the hotspot closes by itself, and from then on it talks
 * to the API alone.
 *
 * The station side stays with the firmware's Wi-Fi manager: this only adds the
 * AP interface (WIFI_MODE_APSTA) and a tiny DNS server that answers every name
 * with 192.168.4.1, so phones pop the setup page up on their own.
 */

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "llm_direct.h"

static const char *TAG = "llm_portal";

static esp_netif_t *s_ap_netif;
static volatile bool s_active;
static TaskHandle_t s_dns;
static int s_dns_sock = -1;
static char s_ssid[33];

bool llm_portal_active(void) { return s_active; }
const char *llm_portal_ssid(void) { return s_ssid; }

/* Answers every A query with 192.168.4.1 (captive portal). */
static void dns_task(void *arg)
{
    (void)arg;
    uint8_t buf[512];
    for (;;) {
        if (!s_active) {
            if (s_dns_sock >= 0) {
                close(s_dns_sock);
                s_dns_sock = -1;
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (s_dns_sock < 0) {
            s_dns_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY) };
            struct timeval tv = { .tv_sec = 1 };
            if (s_dns_sock < 0 || bind(s_dns_sock, (struct sockaddr *)&a, sizeof(a)) < 0) {
                if (s_dns_sock >= 0) close(s_dns_sock);
                s_dns_sock = -1;
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            setsockopt(s_dns_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(s_dns_sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12) continue;
        /* Find the end of the first question (name + type + class). */
        int q = 12;
        while (q < n && buf[q]) q += buf[q] + 1;
        q += 5;
        if (q > n) continue;
        buf[2] = 0x81;                   /* response, recursion desired */
        buf[3] = 0x80;                   /* recursion available, no error */
        buf[6] = 0, buf[7] = 1;          /* one answer */
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        static const uint8_t ans[] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1 };
        memcpy(buf + q, ans, sizeof(ans));
        sendto(s_dns_sock, buf, q + sizeof(ans), 0, (struct sockaddr *)&from, fl);
    }
}

void llm_portal_start(void)
{
    if (s_active) return;
    if (!s_ap_netif) s_ap_netif = esp_netif_create_default_wifi_ap();
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t ap = { 0 };
    int n = snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "Dou-Setup-%02X%02X", mac[4], mac[5]);
    ap.ap.ssid_len = n;
    strlcpy(s_ssid, (char *)ap.ap.ssid, sizeof(s_ssid));
    ap.ap.channel = 1;          /* follows the station's channel once it joins */
    ap.ap.max_connection = 2;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK || esp_wifi_set_config(WIFI_IF_AP, &ap) != ESP_OK) {
        ESP_LOGE(TAG, "hotspot failed");
        return;
    }
    esp_wifi_set_ps(WIFI_PS_NONE);   /* phones drop an AP that dozes */
    s_active = true;
    if (!s_dns) {
        xTaskCreatePinnedToCoreWithCaps(dns_task, "llm_dns", 4096, NULL, 2, &s_dns, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    ESP_LOGI(TAG, "setup hotspot \"%s\" up: join it and open http://192.168.4.1/", (char *)ap.ap.ssid);
}

void llm_portal_stop(void)
{
    if (!s_active) return;
    s_active = false;
    esp_wifi_set_mode(WIFI_MODE_STA);
    ESP_LOGI(TAG, "setup hotspot closed");
}
