# LLM Direct: Dou gọi thẳng API LLM (kiểu ESP-Claw)

Bản firmware này giữ nguyên giao diện của AICW Gadget (Dou trên màn hình, nút
giữ-để-nói, phụ đề, loa) và thêm chế độ **`llm`**: thiết bị tự gọi API LLM như
ESP-Claw, **không cần bridge chạy trên PC**. Bạn nhập API key trên trang web do
chính thiết bị phát ra, rồi chat bằng chữ trên trình duyệt hoặc bấm nút để nói.

```
 StickS3 ──giữ nút, nói──▶ PCM 16 kHz
    │  STT   POST {stt_url}/audio/transcriptions   (Whisper / Groq / OpenAI)
    │  Chat  POST {url}/chat/completions           (OpenAI-compatible)
    │        POST {url}/messages                   (Anthropic)
    │  TTS   POST {tts_url}/audio/speech  pcm      (OpenAI-compatible)
    ▼
 Dou nói câu trả lời, phụ đề chạy theo

 Telegram (từ bất cứ đâu) ◀──long-poll HTTPS──  StickS3        (chat bằng chữ)
 Trình duyệt cùng Wi-Fi ──▶ http://<ip-của-stick>/               (cài đặt + chat)
```

**Khi chạy, stick tự đi thẳng tới API qua Wi-Fi**, không qua máy tính hay điện
thoại nào. Telegram cũng do chính stick gọi đi (chỉ kết nối ra ngoài, không cần
mở cổng hay webhook).

## Cài đặt lần đầu không cần cáp, máy tính hay app

StickS3 không có bàn phím, nên vẫn cần **một lần** gõ tên Wi-Fi và API key từ
bất kỳ thiết bị nào có trình duyệt (điện thoại của bạn, của bạn bè, máy tính bảng):

1. Bật Dou. Khi chưa có Wi-Fi (hoặc 30 giây không vào được mạng), Dou tự phát
   Wi-Fi **`Dou-Setup-XXXX`** (không mật khẩu). Tên này hiện ở dòng trạng thái
   trong Settings của Dou.
2. Kết nối vào `Dou-Setup-XXXX`. Trang cài đặt thường tự bật lên; nếu không, mở
   `http://192.168.4.1/`.
3. Tab **📶 Wi-Fi**: chọn mạng nhà, nhập mật khẩu, bấm **Kết nối**.
4. Tab **⚙️ API**: chọn mẫu (ví dụ Gemini), dán API key; mục **Telegram**: dán bot
   token nếu muốn. Bấm **Lưu**.
5. Khoảng 90 giây sau khi Dou vào được Wi-Fi nhà, điểm phát `Dou-Setup` tự tắt.
   Từ đó Dou tự chạy, không cần thiết bị nào khác.

Đổi sang mạng Wi-Fi khác (mang Dou đi chỗ khác): Dou không vào được mạng cũ thì
sau 30 giây lại tự phát `Dou-Setup`.

## Chat qua Telegram

1. Trong Telegram, nhắn **@BotFather** → `/newbot` → đặt tên → nhận **token**.
2. Dán token vào mục Telegram trên trang web của Dou (hoặc `stick.py telegram`).
3. Nhắn một tin bất kỳ cho bot. **Người nhắn đầu tiên trở thành chủ**: chat id được
   lưu vào `tg_allow`, người khác nhắn sẽ bị từ chối. Muốn thêm người, ghi thêm chat
   id (cách nhau dấu phẩy); gửi `/id` cho bot để biết chat id.
4. Lệnh: `/start`, `/status` (model, địa chỉ trang web), `/reset` (quên cuộc trò
   chuyện), `/id`.

Telegram, trang web và nút bấm dùng **chung một trí nhớ hội thoại**. Tin nhắn cũ
hơn 15 phút (lúc Dou tắt) sẽ được bỏ qua. Hiện bot chỉ đọc tin nhắn chữ.

Chế độ bridge cũ (`aicw_host=ip:port` hoặc `relay:<hostId>`) vẫn dùng được. Đổi
qua lại bằng `>aicw_host=llm` / `>aicw_host=<bridge>` hoặc ô tích trên trang web.

## Build và nạp

Cần ESP-IDF **v6.0.3** như firmware gốc (xem [esp32/README.md](../esp32/README.md)).

```sh
scripts/build-sticks3.sh llm flash     # build + nạp bản LLM Direct cho StickS3
python3 scripts/stick.py wifi          # tên + mật khẩu Wi-Fi
python3 scripts/stick.py llm status    # in ra địa chỉ trang web, ví dụ http://192.168.1.23/
```

Bản LLM thêm file cấu hình `esp32/devices/sdkconfig.aicw-llm`
(`CONFIG_DOU_LLM_DIRECT=y`, `aicw_host` mặc định là `llm`). Muốn nhúng sẵn key
lúc build (không khuyến khích nếu chia sẻ file .bin):
`idf.py menuconfig` → Dou → *LLM Direct* → *Default API key*.

## Nhập API

**Cách 1: trang web (giống ESP-Claw).** Mở `http://<ip-của-stick>/` trên
điện thoại cùng mạng Wi-Fi. Địa chỉ hiện ở dòng trạng thái trong Settings của
Dou, trong log serial, và qua `stick.py llm status`.

- Tab **⚙️ API**: chọn mẫu nhà cung cấp (OpenAI, DeepSeek, Qwen, Gemini, Groq,
  OpenRouter, Anthropic, Ollama), dán API key, chọn model, sửa tính cách Dou
  (system prompt), bấm **Lưu**, rồi **Thử**.
- Tab **💬 Chat**: nhắn tin với Dou. Lịch sử hội thoại dùng chung với giọng nói,
  nên Dou nhớ cả điều bạn vừa nói qua nút bấm.

API key chỉ ghi vào được, không đọc ra được: trang web chỉ thấy bản che
(`sk-p…9xQz`).

**Cách 2: cổng serial.**

```sh
python3 scripts/stick.py llm                  # hỏi URL, model, key (ẩn) rồi bật chế độ llm
python3 scripts/stick.py llm set model deepseek-chat
python3 scripts/stick.py chat "Chào Dou"      # chat bằng chữ qua USB
```

Lệnh gốc (gửi dòng bắt đầu bằng `>`): `>llm_<trường>=<giá trị>`,
`>llm_status`, `>llm_reset` (xoá lịch sử), `>aicw_host=llm`.

| Trường | Ý nghĩa | Mặc định |
|---|---|---|
| `prov` | `openai` (mọi API tương thích OpenAI) hoặc `anthropic` | `openai` |
| `url` | Base URL chat | `https://api.openai.com/v1` |
| `key` | API key chat | (trống) |
| `model` | Model chat | `gpt-4o-mini` |
| `sys` | System prompt, tính cách Dou | Dou nói tiếng Việt, ngắn gọn |
| `lang` | Gợi ý ngôn ngữ cho STT | `vi` |
| `stt_url`, `stt_key` | API nhận dạng giọng nói (trống = giống chat) | |
| `stt_model` | | `whisper-1` |
| `tts_url`, `tts_key` | API đọc thành tiếng (trống = giống chat) | |
| `tts_model` | `off` = chỉ hiện chữ, không đọc | `gpt-4o-mini-tts` |
| `tts_voice` | | `alloy` |
| `tts_rate` | Tần số PCM mà TTS trả về | `24000` |
| `tts_fmt` | Định dạng xin TTS trả: `pcm`, `mp3`, `wav` (đều giải mã được) | `pcm` |
| `tz` | Múi giờ POSIX, để Dou biết giờ hiện tại | `<+07>-7` (Việt Nam) |
| `max_tokens`, `history` | Độ dài câu trả lời, số tin nhắn nhớ | `300`, `12` |
| `tg_token` | Token bot Telegram (`""` = tắt) | |
| `tg_allow` | Chat id được phép, cách nhau dấu phẩy (`""` = ghép đôi người đầu tiên) | |

## Ví dụ cấu hình

**Chỉ một key Gemini** (chat + nghe + nói): chọn mẫu *Gemini (chat + nghe + nói)*,
dán key từ Google AI Studio, bấm Lưu. Hoặc qua serial: `stick.py llm`, nhập URL
`https://generativelanguage.googleapis.com/v1beta/openai` và model `gemini-3.8-flash`.

Vì API kiểu OpenAI của Gemini không có `/audio/transcriptions` và `/audio/speech`,
firmware tự đổi cách gọi khi thấy địa chỉ Gemini:
- **Nghe:** gửi file WAV trong một lượt chat (`input_audio`), nhờ model chép lại lời nói.
- **Nói:** gọi API gốc `/v1beta/interactions` với model `gemini-3.8-flash-tts`
  (giọng mặc định `Kore`), xin PCM 16 kHz; nếu bị từ chối thì nhận WAV 24 kHz.

```
prov=openai  url=https://generativelanguage.googleapis.com/v1beta/openai  key=<gemini>
model=gemini-3.8-flash  stt_model=gemini-3.8-flash  tts_model=gemini-3.8-flash-tts  tts_voice=Kore
```

**Chỉ một key OpenAI** (chat + nghe + nói): chọn mẫu *OpenAI*, dán key, xong.

**DeepSeek để chat, Groq để nghe (STT miễn phí), không đọc:**

```
prov=openai  url=https://api.deepseek.com/v1  model=deepseek-chat  key=<deepseek>
stt_url=https://api.groq.com/openai/v1  stt_key=<groq>  stt_model=whisper-large-v3-turbo
tts_model=off
```

**Claude để chat, OpenAI để nghe và nói:**

```
prov=anthropic  url=https://api.anthropic.com/v1  model=claude-haiku-4-5  key=<anthropic>
stt_url=https://api.openai.com/v1  stt_key=<openai>
tts_url=https://api.openai.com/v1  tts_key=<openai>
```

**Ollama trên máy trong nhà:** `url=http://192.168.1.10:11434/v1`,
`model=qwen2.5:3b`, không cần key (vẫn cần STT ở nơi khác cho giọng nói).

TTS nhận **PCM, WAV hoặc MP3** (tự nhận dạng; MP3 giải mã bằng minimp3 có sẵn
trong firmware), nên dùng được OpenAI và các server tương thích OpenAI.

Dou biết **ngày giờ hiện tại**: thiết bị đồng bộ giờ qua NTP khi có Wi-Fi và
thêm thời gian vào system prompt mỗi lượt.

## Các file đã thay đổi

| File | Nội dung |
|---|---|
| `esp32/components/dou/llm_direct.c/.h` | Client STT, chat (OpenAI + Anthropic), TTS (stream PCM, đổi tần số về 16 kHz), cấu hình NVS `llm`, lịch sử hội thoại |
| `esp32/components/dou/llm_web.c` | Web server trên thiết bị: chat, API, Wi-Fi, Telegram; `/api/config`, `/api/chat`, `/api/wifi`, `/api/history`, `/api/reset` |
| `esp32/components/dou/llm_telegram.c` | Bot Telegram: long-poll `getUpdates`, ghép đôi chủ, lệnh `/start /status /reset /id` |
| `esp32/components/dou/llm_portal.c` | Điểm phát `Dou-Setup-XXXX` + DNS captive portal, tự bật khi mất mạng, tự tắt khi có mạng |
| `esp32/components/dou/llm_session.inc` | Gắn vào phiên giọng nói: gom mic, worker STT → chat → TTS, đẩy sự kiện cho Dou |
| `esp32/components/dou/aicw_chat_session.c` | 3 hook nhỏ (`#if CONFIG_DOU_LLM_DIRECT`), không đổi đường bridge |
| `esp32/components/dou/Kconfig`, `CMakeLists.txt` | Tuỳ chọn `DOU_LLM_DIRECT`, thêm `esp_http_server` |
| `esp32/main/sdk_token_console.c` | Lệnh serial `>llm_*` |
| `esp32/devices/sdkconfig.aicw-llm` | Overlay build bản LLM |
| `scripts/build-sticks3.sh`, `scripts/stick.py` | Tham số `llm`, lệnh `llm` / `chat` |

## Lưu ý

- **Điểm phát `Dou-Setup` không có mật khẩu** và chỉ bật khi Dou chưa có mạng; trong
  lúc đó ai ở gần cũng vào được trang cài đặt. Cài xong thì nó tự tắt.
- **Telegram:** ai biết tên bot sớm hơn bạn có thể thành chủ, nên hãy nhắn cho bot
  ngay sau khi dán token (hoặc điền sẵn chat id vào `tg_allow`).
- **Bảo mật:** trang web không có mật khẩu. Ai cùng mạng Wi-Fi cũng có thể chat
  và đổi cấu hình (nhưng không đọc được key). Đừng để thiết bị trên Wi-Fi công cộng.
  Trang web khác (mở trên điện thoại) không thể ngầm gửi lệnh tới stick: mọi lệnh
  ghi phải là JSON cùng nguồn, truy cập qua IP hoặc tên `.local`. Đổi Base URL
  mà không nhập lại key thì key cũ bị xoá, nên key không thể bị chuyển hướng sang
  máy chủ lạ.
- API key lưu trong NVS dạng thường (không mã hoá); ai cầm được thiết bị và cáp USB
  có thể đọc ra. Bật NVS encryption của ESP-IDF nếu cần.
- **Độ trễ:** mỗi lượt nói gọi 3 API nối tiếp (STT → chat → TTS), thường 3–8 giây
  tuỳ nhà cung cấp. Dou hiện mặt "đang nghĩ" trong lúc chờ. Bấm nút lần nữa để ngắt.
- Một lần giữ nút ghi tối đa 30 giây.
- Phần "Chat Coding" của ESP-Claw (Lua, MCP, bộ nhớ dài hạn) **chưa**
  được đưa sang: hai dự án dùng ESP-IDF khác bản (6.0 và 5.5) và kiến trúc khác hẳn.
  Bản này lấy cách ESP-Claw gọi LLM và cấu hình qua web, đặt vào firmware Dou.
