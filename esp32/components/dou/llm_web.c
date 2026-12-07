/*
 * LLM Direct web page, served by the gadget at http://<device-ip>/ :
 * pick a provider, paste an API key and model, then chat with Dou from a
 * phone or laptop on the same Wi-Fi (the ESP-Claw way). Keys are write-only:
 * the page only ever sees a masked copy.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

#include "dou_chat.h"
#include "dou_settings.h"
#include "dou_wifi.h"
#include "llm_direct.h"

static const char *TAG = "llm_web";
static httpd_handle_t s_srv;
static char s_url[40];

#define BODY_MAX (8 * 1024)
#define REPLY_MAX 4096

static const char PAGE[] =
"<!doctype html><html lang=vi><head><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>Dou · LLM</title><style>"
":root{--bg:#0d0f14;--card:#171a22;--rim:#7cf3d0;--fg:#e8ecf3;--mut:#8a93a6;--acc:#ffb86b}"
"*{box-sizing:border-box}body{margin:0;font:15px/1.45 system-ui,sans-serif;background:var(--bg);color:var(--fg)}"
"header{display:flex;align-items:center;gap:12px;padding:14px 18px;border-bottom:1px solid #222838}"
".dou{width:38px;height:38px;border-radius:50%;background:#1b1e27;box-shadow:0 0 0 3px var(--rim),0 0 14px var(--rim);"
"display:grid;place-items:center;font-size:16px}"
"h1{font-size:17px;margin:0}small{color:var(--mut)}main{max-width:760px;margin:auto;padding:14px}"
"nav{display:flex;gap:6px;margin-bottom:12px}nav button{flex:1}"
"section{background:var(--card);border-radius:14px;padding:16px;display:none}section.on{display:block}"
"label{display:block;margin:10px 0 4px;color:var(--mut);font-size:13px}"
"input,select,textarea{width:100%;padding:9px 10px;border-radius:9px;border:1px solid #2a3142;background:#0f1218;color:var(--fg);font:inherit}"
"textarea{min-height:90px}button{padding:9px 14px;border-radius:9px;border:0;background:#262c3b;color:var(--fg);font:inherit;cursor:pointer}"
"button.p{background:var(--rim);color:#062018;font-weight:600}.row{display:flex;gap:8px}.row>*{flex:1}"
"details{margin-top:12px}summary{cursor:pointer;color:var(--acc)}"
"#log{height:52vh;overflow-y:auto;display:flex;flex-direction:column;gap:8px;padding:4px}"
".m{max-width:85%;padding:8px 12px;border-radius:12px;white-space:pre-wrap;word-wrap:break-word}"
".u{align-self:flex-end;background:#2a3550}.a{align-self:flex-start;background:#1f2a26;border:1px solid #2c4a40}"
".e{align-self:center;color:#ff8a8a;font-size:13px}#st{color:var(--mut);font-size:13px;margin-top:8px}"
"</style></head><body>"
"<header><div class=dou>@@</div><div><h1>Dou · LLM Direct</h1><small id=info>…</small></div></header><main>"
"<nav><button class=p onclick=tab(0)>💬 Chat</button><button onclick=tab(1)>⚙️ API</button><button onclick=tab(2)>📶 Wi-Fi</button></nav>"
"<section class=on id=t0><div id=log></div>"
"<div class=row style='margin-top:10px'><input id=q placeholder='Nhắn cho Dou…' onkeydown=\"if(event.key=='Enter')send()\">"
"<button class=p style='flex:0 0 auto' onclick=send()>Gửi</button></div>"
"<div class=row style='margin-top:8px'><button onclick=reset()>Xoá lịch sử</button></div></section>"
"<section id=t1>"
"<label>Mẫu nhà cung cấp</label><select id=preset onchange=pre()><option value=''>— chọn để điền nhanh —</option></select>"
"<label>Kiểu API</label><select id=prov><option value=openai>OpenAI-compatible</option><option value=anthropic>Anthropic</option></select>"
"<label>Base URL</label><input id=url placeholder='https://api.openai.com/v1'>"
"<label>API key <small id=keyhint></small></label><input id=key type=password placeholder='để trống = giữ key cũ' autocomplete=off>"
"<label>Model</label><input id=model placeholder='gpt-4o-mini'>"
"<label>System prompt (tính cách Dou)</label><textarea id=sys></textarea>"
"<details><summary>Giọng nói (STT / TTS)</summary>"
"<label>Ngôn ngữ STT</label><input id=lang placeholder=vi>"
"<label>STT base URL (trống = như trên)</label><input id=stt_url placeholder='https://api.groq.com/openai/v1'>"
"<label>STT key <small id=stt_keyhint></small></label><input id=stt_key type=password autocomplete=off>"
"<label>STT model</label><input id=stt_model placeholder='whisper-1'>"
"<label>TTS base URL (trống = như trên)</label><input id=tts_url>"
"<label>TTS key <small id=tts_keyhint></small></label><input id=tts_key type=password autocomplete=off>"
"<label>TTS model (\"off\" = chỉ chữ)</label><input id=tts_model placeholder='gpt-4o-mini-tts'>"
"<div class=row><div><label>Giọng</label><input id=tts_voice placeholder=alloy></div>"
"<div><label>Sample rate PCM</label><input id=tts_rate type=number placeholder=24000></div></div>"
"<label>Định dạng TTS</label><select id=tts_fmt><option>pcm</option><option>mp3</option><option>wav</option></select>"
"</details>"
"<details><summary>Nâng cao</summary><div class=row>"
"<div><label>Max tokens</label><input id=max_tokens type=number></div>"
"<div><label>Số tin nhắn nhớ</label><input id=history type=number></div></div>"
"<label>Múi giờ (POSIX)</label><input id=tz placeholder='<+07>-7'>"
"<label><input type=checkbox id=mode style='width:auto'> Dùng LLM Direct cho nút bấm (aicw_host=llm)</label></details>"
"<details open><summary>Telegram</summary>"
"<small>Tạo bot với @BotFather, dán token. Người đầu tiên nhắn cho bot sẽ thành chủ.</small>"
"<label>Bot token <small id=tg_tokenhint></small></label><input id=tg_token type=password autocomplete=off placeholder='123456:ABC…'>"
"<label>Chat id được phép (cách nhau dấu phẩy; trống = ghép đôi người đầu tiên)</label><input id=tg_allow>"
"<div id=tgst style='color:var(--mut);font-size:13px;margin-top:6px'></div></details>"
"<div class=row style='margin-top:14px'><button class=p onclick=save()>Lưu</button><button onclick=test()>Thử</button></div>"
"<div id=st></div></section>"
"<section id=t2><div id=wst style='margin-bottom:8px'>…</div>"
"<label>Mạng Wi-Fi</label><select id=wnets onchange=\"$('wssid').value=this.value\"><option value=''>— đang quét —</option></select>"
"<label>Tên Wi-Fi (SSID)</label><input id=wssid>"
"<label>Mật khẩu</label><input id=wpass type=password autocomplete=off>"
"<div class=row style='margin-top:14px'><button class=p onclick=wsave()>Kết nối</button><button onclick=wload()>Quét lại</button></div>"
"<small style='display:block;margin-top:10px'>Sau khi Dou vào được Wi-Fi nhà, điểm phát Dou-Setup tự tắt sau ~90 giây. "
"Mở lại trang bằng địa chỉ mới hiện trong Settings của Dou hoặc nhắn /status cho bot Telegram.</small></section>"
"</main><script>"
"const F=['prov','url','model','sys','lang','stt_url','stt_model','tts_url','tts_model','tts_voice','tts_rate','tts_fmt','max_tokens','history','tz','tg_allow'];"
"const K=['key','stt_key','tts_key','tg_token'];"
"const P={"
"'Gemini (chat + nghe + nói)':['openai','https://generativelanguage.googleapis.com/v1beta/openai','gemini-3.8-flash',{stt_url:'',stt_model:'gemini-3.8-flash',tts_url:'',tts_model:'gemini-3.8-flash-tts',tts_voice:'Kore'}],"
"'OpenAI':['openai','https://api.openai.com/v1','gpt-4o-mini',{stt_url:'',stt_model:'whisper-1',tts_url:'',tts_model:'gpt-4o-mini-tts',tts_voice:'alloy',tts_fmt:'pcm'}],"
"'DeepSeek':['openai','https://api.deepseek.com/v1','deepseek-chat'],"
"'Qwen (DashScope)':['openai','https://dashscope-intl.aliyuncs.com/compatible-mode/v1','qwen-plus'],"
"'Groq':['openai','https://api.groq.com/openai/v1','llama-3.3-70b-versatile'],"
"'OpenRouter':['openai','https://openrouter.ai/api/v1','openai/gpt-4o-mini'],"
"'Anthropic (Claude)':['anthropic','https://api.anthropic.com/v1','claude-haiku-4-5'],"
"'Ollama (LAN)':['openai','http://192.168.1.10:11434/v1','qwen2.5:3b']};"
"const $=i=>document.getElementById(i);const H={'Content-Type':'application/json'};"
"for(const n in P){const o=document.createElement('option');o.textContent=n;$('preset').append(o)}"
"function tab(i){if(i==2)wload();document.querySelectorAll('section').forEach((s,j)=>s.classList.toggle('on',i==j));"
"document.querySelectorAll('nav button').forEach((b,j)=>b.classList.toggle('p',i==j))}"
"function pre(){const p=P[$('preset').value];if(!p)return;$('prov').value=p[0];$('url').value=p[1];$('model').value=p[2];"
"if(p[3])for(const k in p[3])$(k).value=p[3][k];$('st').textContent='Nhớ dán API key của nhà cung cấp này rồi bấm Lưu'}"
"async function load(){const r=await fetch('/api/config');const c=await r.json();"
"F.forEach(f=>{if(c[f]!==undefined)$(f).value=c[f]});"
"K.forEach(k=>$(k+'hint').textContent=c[k]?'(đang có: '+c[k]+')':'(chưa có)');"
"$('mode').checked=c.mode=='llm';$('tgst').textContent='Trạng thái bot: '+(c.tg_status||'off');"
"$('info').textContent=(c.mode=='llm'?'Nút bấm → LLM':'Nút bấm → bridge '+(c.mode||'?'))+' · '+c.model}"
"async function save(){const b={};F.forEach(f=>b[f]=$(f).value);K.forEach(k=>{if($(k).value)b[k]=$(k).value});"
"b.mode=$('mode').checked?'llm':'';$('st').textContent='Đang lưu…';"
"const r=await fetch('/api/config',{method:'POST',headers:H,body:JSON.stringify(b)});const j=await r.json();"
"$('st').textContent=(j.ok?'Đã lưu ✓':'Lỗi: '+(j.error||''))+(j.warning?' · '+j.warning:'');K.forEach(k=>$(k).value='');load()}"
"async function test(){await save();$('st').textContent='Đang hỏi thử…';"
"const j=await ask('Chào Dou! Trả lời đúng một câu ngắn.');$('st').textContent=j.reply?'OK: '+j.reply:'Lỗi: '+j.error}"
"function add(t,c){const d=document.createElement('div');d.className='m '+c;d.textContent=t;$('log').append(d);$('log').scrollTop=1e9;return d}"
"async function ask(t){try{const r=await fetch('/api/chat',{method:'POST',headers:H,body:JSON.stringify({text:t})});return await r.json()}"
"catch(e){return{error:''+e}}}"
"async function send(){const t=$('q').value.trim();if(!t)return;$('q').value='';add(t,'u');const w=add('…','a');"
"const j=await ask(t);if(j.reply)w.textContent=j.reply;else{w.remove();add(j.error||'lỗi','e')}}"
"async function wload(){const w=await (await fetch('/api/wifi')).json();"
"$('wst').textContent=w.state=='connected'?'Đã kết nối '+w.ssid+' · IP '+w.ip+(w.hotspot?' · điểm phát Dou-Setup sắp tắt':''):"
"'Chưa vào mạng: '+({no_network:'chưa lưu mạng nào',connecting:'đang kết nối',failed:'không vào được (sai mật khẩu?)',not_nearby:'không thấy mạng đã lưu',off:'Wi-Fi đang tắt'}[w.state]||w.state)+(w.detail?' ('+w.detail+')':'')+(w.hotspot?' · đang phát Dou-Setup':'');"
"const s=$('wnets');s.innerHTML='<option value=\\'\\'>— chọn mạng —</option>';"
"w.nets.forEach(n=>{const o=document.createElement('option');o.value=n.ssid;o.textContent=n.ssid+' ('+n.rssi+' dBm'+(n.secure?', 🔒':'')+')';s.append(o)})}"
"async function wsave(){$('wst').textContent='Đang kết nối…';const r=await fetch('/api/wifi',{method:'POST',headers:H,"
"body:JSON.stringify({ssid:$('wssid').value,password:$('wpass').value})});const j=await r.json();"
"$('wst').textContent=j.ok?'Đã lưu, Dou đang vào mạng…':'Lỗi: '+j.error;$('wpass').value='';setTimeout(wload,8000)}"
"async function reset(){await fetch('/api/reset',{method:'POST',headers:H,body:'{}'});$('log').innerHTML=''}"
"fetch('/api/history').then(r=>r.json()).then(h=>h.forEach(m=>add(m.text,m.user?'u':'a')));"
"load().then(async()=>{const w=await (await fetch('/api/wifi')).json();if(w.state!='connected'){tab(2);return}"
"const c=await (await fetch('/api/config')).json();if(!c.key&&c.url.indexOf('://192.')<0)tab(1)});"
"</script></body></html>";

static esp_err_t send_json(httpd_req_t *req, cJSON *o)
{
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(req, s ? s : "{}");
    free(s);
    return e;
}

/* Only same-page requests: a POST from another site must use a JSON content type
 * (which forces a CORS preflight this server never answers) or it is refused.
 * Without this, any web page opened on the same Wi-Fi could rewrite the base URL
 * and have the gadget send the API key to someone else's server. */
/* The page must be reached by the gadget's IP or a .local name, never through
 * some other domain pointed at it (DNS rebinding). */
static bool host_ok(httpd_req_t *req)
{
    char host[64] = "";
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) return true;
    char *colon = strchr(host, ':');
    if (colon) *colon = '\0';
    size_t n = strlen(host);
    if (n > 6 && !strcmp(host + n - 6, ".local")) return true;
    for (size_t i = 0; i < n; i++) {
        if (!((host[i] >= '0' && host[i] <= '9') || host[i] == '.')) return false;
    }
    return n > 0;
}

static bool same_origin(httpd_req_t *req)
{
    char ct[48] = "", origin[80] = "", host[64] = "";
    if (!host_ok(req)) return false;
    httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof(ct));
    if (strncmp(ct, "application/json", 16) != 0) return false;
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) == ESP_OK && origin[0]) {
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
        const char *o = strstr(origin, "://");
        if (!o || strcmp(o + 3, host) != 0) return false;
    }
    return true;
}

static char *read_body(httpd_req_t *req)
{
    if (!same_origin(req)) return NULL;
    if (req->content_len > BODY_MAX) return NULL;
    char *b = heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) return NULL;
    size_t got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, b + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) {
            free(b);
            return NULL;
        }
        got += n;
    }
    b[got] = '\0';
    return b;
}

/* Secret fields: API keys and the bot token. Exact names, not a substring
 * match: "max_tokens" is a number and was once mistaken for a secret. */
static bool is_secret(const char *f)
{
    size_t n = strlen(f);
    return (n >= 3 && !strcmp(f + n - 3, "key")) || !strcmp(f, "tg_token");
}

static void mask(const char *key, char *out, size_t cap)
{
    size_t n = key ? strlen(key) : 0;
    if (!n) out[0] = '\0';
    else if (n <= 8) snprintf(out, cap, "••••");
    else snprintf(out, cap, "%.4s…%s", key, key + n - 4);
}

static esp_err_t h_page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, PAGE, sizeof(PAGE) - 1);
}

static esp_err_t h_get_config(httpd_req_t *req)
{
    if (!host_ok(req)) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
    llm_cfg_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!c) return httpd_resp_send_500(req);
    llm_cfg_load(c);
    cJSON *o = cJSON_CreateObject();
    for (int i = 0; LLM_FIELDS[i]; i++) {
        const char *f = LLM_FIELDS[i];
        if (is_secret(f)) {
            char m[24];
            mask(llm_cfg_get_str(c, f), m, sizeof(m));
            cJSON_AddStringToObject(o, f, m);
        } else if (!strcmp(f, "tts_rate")) {
            cJSON_AddNumberToObject(o, f, c->tts_rate);
        } else if (!strcmp(f, "max_tokens")) {
            cJSON_AddNumberToObject(o, f, c->max_tokens);
        } else if (!strcmp(f, "history")) {
            cJSON_AddNumberToObject(o, f, c->history);
        } else {
            const char *v = llm_cfg_get_str(c, f);
            cJSON_AddStringToObject(o, f, v ? v : "");
        }
    }
    char host[DOU_HOST_MAX + 1];
    aicw_host_get(host);
    cJSON_AddStringToObject(o, "mode", host);
    cJSON_AddNumberToObject(o, "free_psram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddStringToObject(o, "tg_status", llm_telegram_status());
    free(c);
    return send_json(req, o);
}

static esp_err_t h_set_config(httpd_req_t *req)
{
    char *b = read_body(req);
    cJSON *in = b ? cJSON_Parse(b) : NULL;
    free(b);
    cJSON *o = cJSON_CreateObject();
    if (!in) {
        cJSON_AddBoolToObject(o, "ok", false);
        cJSON_AddStringToObject(o, "error", "bad request");
        return send_json(req, o);
    }
    bool ok = true;
    /* A key only ever goes to the URL it was entered with: changing a base URL
     * without typing the key again clears that key. */
    {
        llm_cfg_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        static const char *pairs[][2] = { { "url", "key" }, { "stt_url", "stt_key" }, { "tts_url", "tts_key" } };
        if (c) llm_cfg_load(c);
        for (int i = 0; c && i < 3; i++) {
            const char *nu = cJSON_GetStringValue(cJSON_GetObjectItem(in, pairs[i][0]));
            const char *nk = cJSON_GetStringValue(cJSON_GetObjectItem(in, pairs[i][1]));
            if (nu && strcmp(nu, llm_cfg_get_str(c, pairs[i][0])) != 0 && !(nk && nk[0]) &&
                llm_cfg_get_str(c, pairs[i][1])[0]) {
                llm_cfg_set(pairs[i][1], "");
                cJSON_AddStringToObject(o, "warning", "Đổi URL nên key cũ đã bị xoá, hãy nhập lại key");
            }
        }
        free(c);
    }
    for (int i = 0; LLM_FIELDS[i]; i++) {
        cJSON *v = cJSON_GetObjectItem(in, LLM_FIELDS[i]);
        char num[16];
        const char *s = NULL;
        if (cJSON_IsString(v)) s = v->valuestring;
        else if (cJSON_IsNumber(v)) {
            snprintf(num, sizeof(num), "%d", (int)v->valuedouble);
            s = num;
        }
        if (!s) continue;
        if (is_secret(LLM_FIELDS[i]) && !s[0]) continue;   /* empty secret box = keep the old one */
        if (!llm_cfg_set(LLM_FIELDS[i], s)) {
            ok = false;
            cJSON_AddStringToObject(o, "error", LLM_FIELDS[i]);
        }
    }
    cJSON *mode = cJSON_GetObjectItem(in, "mode");
    if (cJSON_IsString(mode)) {
        char host[DOU_HOST_MAX + 1];
        aicw_host_get(host);
        bool want = !strcmp(mode->valuestring, "llm"), is = !strcmp(host, "llm");
        if (want != is) {
            /* Turning LLM off falls back to the build's default bridge (or none). */
            aicw_host_set(want ? "llm" : "");
        }
    }
    cJSON_Delete(in);
    dou_hatch_config_changed();
    cJSON_AddBoolToObject(o, "ok", ok);
    return send_json(req, o);
}

/* Chat calls run TLS, which needs a deep stack: they go to one worker whose
 * stack is in PSRAM, so the HTTP server's own task stays small in internal RAM. */
typedef struct {
    const char *text;
    char *reply;
    char *err;
    esp_err_t ret;
} chat_job_t;

static QueueHandle_t s_chat_q;
static SemaphoreHandle_t s_chat_done;

static void chat_worker(void *arg)
{
    (void)arg;
    chat_job_t *j;
    for (;;) {
        if (xQueueReceive(s_chat_q, &j, portMAX_DELAY) != pdTRUE) continue;
        j->ret = llm_chat(j->text, j->reply, REPLY_MAX, j->err, 160);
        xSemaphoreGive(s_chat_done);
    }
}

static esp_err_t h_chat(httpd_req_t *req)
{
    char *b = read_body(req);
    cJSON *in = b ? cJSON_Parse(b) : NULL;
    free(b);
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(in, "text"));
    cJSON *o = cJSON_CreateObject();
    char *reply = heap_caps_malloc(REPLY_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char err[160];
    if (!reply) {
        cJSON_AddStringToObject(o, "error", "out of memory");
    } else if (!llm_cfg_ready()) {
        cJSON_AddStringToObject(o, "error", "Chưa nhập API key / model");
    } else {
        chat_job_t job = { text, reply, err, ESP_FAIL }, *jp = &job;
        err[0] = '\0';
        xQueueSend(s_chat_q, &jp, portMAX_DELAY);
        xSemaphoreTake(s_chat_done, portMAX_DELAY);   /* one request at a time: httpd is single-threaded */
        if (job.ret == ESP_OK) cJSON_AddStringToObject(o, "reply", reply);
        else cJSON_AddStringToObject(o, "error", err[0] ? err : "lỗi");
    }
    free(reply);
    cJSON_Delete(in);
    return send_json(req, o);
}

static esp_err_t h_history(httpd_req_t *req)
{
    if (!host_ok(req)) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
    char *s = llm_history_json();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(req, s ? s : "[]");
    free(s);
    return e;
}

/* Wi-Fi: status, nearby networks (a scan is started on each GET), and saving one. */
static esp_err_t h_wifi_get(httpd_req_t *req)
{
    if (!host_ok(req)) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
    dou_wifi_status_t st;
    dou_wifi_status(&st);
    cJSON *o = cJSON_CreateObject();
    static const char *names[] = { "off", "no_network", "connecting", "connected", "failed", "not_nearby" };
    cJSON_AddStringToObject(o, "state", (unsigned)st.state < 6 ? names[st.state] : "?");
    cJSON_AddStringToObject(o, "ssid", st.ssid);
    cJSON_AddStringToObject(o, "ip", st.ip);
    cJSON_AddStringToObject(o, "detail", st.detail);
    cJSON_AddBoolToObject(o, "hotspot", llm_portal_active());
    if (!dou_wifi_scanning()) dou_wifi_scan();
    dou_wifi_ap_t *aps = heap_caps_malloc(sizeof(dou_wifi_ap_t) * 20, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    cJSON *list = cJSON_AddArrayToObject(o, "nets");
    if (aps) {
        uint32_t gen;
        int n = dou_wifi_scan_results(aps, 20, &gen);
        for (int i = 0; i < n; i++) {
            if (!aps[i].ssid[0]) continue;
            cJSON *a = cJSON_CreateObject();
            cJSON_AddStringToObject(a, "ssid", aps[i].ssid);
            cJSON_AddNumberToObject(a, "rssi", aps[i].rssi);
            cJSON_AddBoolToObject(a, "secure", aps[i].secure);
            cJSON_AddItemToArray(list, a);
        }
        free(aps);
    }
    return send_json(req, o);
}

static esp_err_t h_wifi_set(httpd_req_t *req)
{
    char *b = read_body(req);
    cJSON *in = b ? cJSON_Parse(b) : NULL;
    free(b);
    const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItem(in, "ssid"));
    const char *pass = cJSON_GetStringValue(cJSON_GetObjectItem(in, "password"));
    cJSON *o = cJSON_CreateObject();
    size_t sl = ssid ? strlen(ssid) : 0, pl = pass ? strlen(pass) : 0;
    if (!sl || sl > DOU_SSID_MAX || pl > DOU_PASS_MAX || (pl && pl < 8)) {
        cJSON_AddBoolToObject(o, "ok", false);
        cJSON_AddStringToObject(o, "error", !sl || sl > DOU_SSID_MAX ? "Tên Wi-Fi không hợp lệ" : "Mật khẩu phải từ 8 ký tự");
    } else {
        ESP_LOGI(TAG, "joining Wi-Fi \"%s\" (from the web page)", ssid);
        dou_settings_set_wifi_on(true);
        dou_settings_set_wifi(ssid, pass ? pass : "");
        dou_wifi_apply();
        cJSON_AddBoolToObject(o, "ok", true);
    }
    cJSON_Delete(in);
    return send_json(req, o);
}

/* Phones probe odd URLs (/generate_204, /hotspot-detect.html...) to detect a
 * captive portal: send them all to the setup page. */
static esp_err_t h_404(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", llm_portal_active() ? "http://192.168.4.1/" : "/");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t h_reset(httpd_req_t *req)
{
    if (!same_origin(req)) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
    llm_history_clear();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    return send_json(req, o);
}

static void find_ip(void)
{
    esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (n && esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr) {
        snprintf(s_url, sizeof(s_url), "http://" IPSTR "/", IP2STR(&ip.ip));
    } else if (llm_portal_active()) {
        strlcpy(s_url, "http://192.168.4.1/", sizeof(s_url));
    } else {
        s_url[0] = '\0';
    }
}

void llm_web_start(void)
{
    llm_time_start();   /* clock for the prompt; cheap after the first call */
    if (s_srv) {
        find_ip();   /* the address can change after a Wi-Fi switch */
        return;
    }
    if (!s_chat_q) {
        s_chat_q = xQueueCreate(1, sizeof(chat_job_t *));
        s_chat_done = xSemaphoreCreateBinary();
        if (!s_chat_q || !s_chat_done ||
            xTaskCreatePinnedToCoreWithCaps(chat_worker, "llm_webchat", 16 * 1024, NULL, 4, NULL, 1,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "chat worker failed");
            return;
        }
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 6 * 1024;
    cfg.max_open_sockets = 3;     /* LWIP_MAX_SOCKETS is 16 and the voice link needs some */
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 12;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;
    if (httpd_start(&s_srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        s_srv = NULL;
        return;
    }
    static const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = h_page },
        { .uri = "/api/config", .method = HTTP_GET, .handler = h_get_config },
        { .uri = "/api/config", .method = HTTP_POST, .handler = h_set_config },
        { .uri = "/api/chat", .method = HTTP_POST, .handler = h_chat },
        { .uri = "/api/reset", .method = HTTP_POST, .handler = h_reset },
        { .uri = "/api/history", .method = HTTP_GET, .handler = h_history },
        { .uri = "/api/wifi", .method = HTTP_GET, .handler = h_wifi_get },
        { .uri = "/api/wifi", .method = HTTP_POST, .handler = h_wifi_set },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(s_srv, &uris[i]);
    httpd_register_err_handler(s_srv, HTTPD_404_NOT_FOUND, h_404);
    find_ip();
    ESP_LOGI(TAG, "web page at %s", s_url[0] ? s_url : "(no ip yet)");
}

bool llm_web_running(void) { return s_srv != NULL; }
const char *llm_web_url(void) { return s_url; }
