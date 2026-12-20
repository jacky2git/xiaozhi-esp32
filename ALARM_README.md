# 鬧鐘功能（裝置端 + Docker 伺服器排程）

## 架構

```text
語音設定鬧鐘
  └─ LLM 呼叫 Docker MCP 工具 alarm_create（伺服器登記、產生 audio_url）
       └─ LLM 再呼叫裝置 MCP 工具 self.alarm.create（device_alarm 內容）
            └─ LLM 呼叫 alarm_link_device（把裝置鬧鐘 id 綁回伺服器）

到點（Asia/Taipei）
  ├─ 裝置本地排程觸發（NVS 持久化，斷網照常）
  │    ├─ 有 audio_url → 走獨立 notify 通道抓伺服器 TTS（Ogg Opus）直接播放
  │    │                  不經喚醒詞、不經 ASR、不經 LLM
  │    └─ 抓不到/播失敗/斷網 → 本地輕量 OGG 響鈴兜底（預設 20 次、間隔 3 秒）
  └─ Docker 排程執行緒提前約 90 秒預生成 TTS 快取；
     若設定 ALARM_NOTIFY_WEBHOOK_URL，也會主動推送
     {"type":"notify","audio_url":...,"alarm_id":裝置id}，
     裝置收到後抑制本地響鈴，避免重複播報。
```

只用裝置端也可以：直接叫小智「設定明天早上七點鬧鐘」走
`self.alarm.create`（不帶 `audio_url`），到點本地響鈴、螢幕顯示提醒文字。

## 裝置端（main/alarm/）

| 檔案 | 說明 |
| --- | --- |
| `alarm/alarm_schedule.h` | 純排程邏輯（重複星期解析、下次觸發），可在主機測試 |
| `alarm/alarm_manager.h/.cc` | NVS 持久化、到點/貪睡/錯過處理、SNTP、時區鎖定 |
| `alarm/alarm_mcp_tools.cc` | MCP 工具 `self.alarm.create/list/delete/control` |

行為重點：

- **時區鎖定 Asia/Taipei**：系統時間存真正的 UTC epoch，`TZ=CST-8` 解讀。
  `ota.cc` 已移除把 `timezone_offset` 加進 timestamp 的舊作法，否則
  `localtime()` 會再多加 8 小時。連上網路後也會啟動 SNTP（pool.ntp.org），
  OTA 的 server_time 仍是備援。時間未同步前鬧鐘不會亂響；同步後自動解析
  下次觸發。
- **資料結構一次開齊**：id、時/分、名稱、提醒內容、audio_url、重複星期
  （bit0=週日）、響鈴次數、響鈴間隔、貪睡分鐘、啟用狀態、下次觸發、
  貪睡到期、上次觸發。最多 16 個，每個一筆 NVS entry。
- **刪除**：依 id，或依名稱/內容關鍵字；關鍵字命中多個時預設不刪並回報
  id 清單，`delete_all=true` 才全刪。
- **重複**：`once`（預設）、`daily`、`weekdays`、`weekend`、
  `Mon,Tue,Wed,Thu,Fri`，也接受「每天/平日/週末/星期一、星期三」。
- **到點忙碌**（對話中、升級中）：延後重試最多 5 分鐘；錯過超過 10 分鐘
  的那一次跳過（單次鬧鐘停用），螢幕顯示「錯過鬧鐘」。
- **停止/貪睡**：喚醒詞（響鈴/TTS 播放期間保持喚醒偵測開啟，斷網時也能用喚醒詞停鈴）、按鍵、或語音叫 LLM 用
  `self.alarm.control`（`stop`/`snooze`，`minutes=0` 用鬧鐘自己的貪睡分鐘）。
- **音量**：響鈴/TTS 前音量至少拉到 60，結束後還原原本音量。
- **音樂**：YouTube 播放中到點會先暫停，鬧鐘結束回到待機後自動續播。
- 本地鈴聲用既有 `vibration.ogg`（Ogg Opus、0.8 秒、約 1.6 KB），
  不增加 Flash 佔用。

## Docker 伺服器端（docker/xiaozhi-youtube-mcp/alarm_server.py）

新增 MCP 工具：`alarm_create`、`alarm_list`、`alarm_delete`、
`alarm_control`（enable/disable）、`alarm_link_device`。
REST 端點在 `/alarm/*`，音訊端點（不進 MCP schema）：

- `GET /alarm/audio/{id}.ogg` — 該鬧鐘的提醒 TTS（裝置到點抓取）
- `GET /alarm/tts.ogg?text=...` — 任意文字 TTS

TTS 用 edge-tts（預設 `zh-TW-HsiaoChenNeural`）產生後以 ffmpeg 轉成
**Ogg Opus、單聲道、16 kHz**——這是裝置 notify 播放器唯一接受的格式，
MP3 會播不出來。`include_weather=true` 時會加上台北即時天氣
（Open-Meteo，免金鑰；地點可用 `ALARM_WEATHER_LAT/LON/PLACE` 改）。

環境變數（docker-compose.yml 已接好）：

| 變數 | 預設 | 說明 |
| --- | --- | --- |
| `ALARM_PUBLIC_BASE_URL` | `http://192.168.8.188:8090` | ESP32 抓 TTS 用的位址，改成 Docker 主機的 LAN IP |
| `ALARM_NOTIFY_WEBHOOK_URL` | 空 | 自架小智伺服器接受 notify 推送的端點；空 = 只靠裝置主動抓取 |
| `ALARM_NOTIFY_WEBHOOK_TOKEN` | 空 | webhook 的 Bearer token（若需要） |
| `ALARM_TTS_VOICE` | `zh-TW-HsiaoChenNeural` | edge-tts 語音 |
| `TZ` | `Asia/Taipei` | 容器時區（程式內也固定用 Asia/Taipei） |

鬧鐘資料與 TTS 快取存在 volume `alarm-data`（`/data`），容器重建不消失。

部署：

```bash
cd docker/xiaozhi-youtube-mcp
# 先確認 docker-compose.yml 裡 MCP_ENDPOINT 是你的接入點、
# ALARM_PUBLIC_BASE_URL 是這台主機的 LAN IP
docker compose up -d --build
curl http://localhost:8090/alarm/list
```

注意：和既有 YouTube 端點一樣，這些 API 沒有驗證，只適合放在區網，
不要直接暴露到網際網路。

## 語音使用範例

- 「設定平日早上七點半的鬧鐘，提醒我吃血壓藥」→ 伺服器登記 + 裝置登記，
  到點念出提醒（可加天氣）。
- 「我有哪些鬧鐘？」→ `self.alarm.list` / `alarm_list`
- 「刪除吃藥的鬧鐘」→ 依關鍵字刪除（伺服器與裝置各一份，LLM 會依工具
  回傳的 next_step 兩邊都刪）。
- 響鈴時：「停止」用喚醒詞/按鍵，或喚醒後說「貪睡五分鐘」。

## 測試

```bash
# 排程邏輯（主機，不需 ESP-IDF）
g++ -std=c++23 -I main tests/test_alarm_schedule.cc -o /tmp/test_alarm && /tmp/test_alarm
# 伺服器邏輯（stub FastAPI，不需安裝套件）
python3 tests/test_alarm_server.py
```

韌體本體需在你的 ESP-IDF 環境 `idf.py build`（本次修改環境沒有 IDF，
裝置端只做了主機邏輯測試與 stub 語法檢查，尚未實機驗證）。

## 已知限制

- 鬧鐘在裝置完全斷電/深睡時不會響（沒有 RTC 喚醒整合）；開機後 10 分鐘
  內的錯過鬧鐘會補響，超過就跳過。
- 伺服器與裝置是兩份登記，靠 LLM 依工具指示同步；若其中一邊被手動刪掉，
  另一邊仍會觸發（裝置那份會本地響鈴、伺服器那份只會預生成 TTS/推送）。
- edge-tts 需要連外網；斷網時 TTS 抓取失敗，裝置自動改本地響鈴。
