# 瓦斯爐忘關守護 Stove Left-On Guard

給長輩廚房的「忘關爐」警示系統：ESP32 同時看**爐溫**、**廚房有沒有人**、**瓦斯濃度趨勢**，
爐還熱著卻長時間沒人在廚房時，立刻蜂鳴並透過 MQTT 通知家屬。

> ⚠️ **安全聲明（請先讀）**
> 本系統**僅供警示提醒，不會、也不能自動關閉瓦斯**，沒有任何瓦斯閥門控制功能，
> 不得宣傳為自動斷氣裝置。它不取代瓦斯公司安檢、合格的瓦斯漏氣警報器與人員現場確認。
> 聞到瓦斯味時：勿開關任何電器、開窗通風、離開現場，撥打 **119** 或瓦斯公司緊急專線。

## 功能

- 🌡️ **爐溫近似量測**：DS18B20 量測鍋壁／爐具附近表面溫度（上限 125°C，勿直接碰火焰）；
  需要更高溫時可換熱電偶模組（MAX6675／MAX31855），韌體已留 `readTemperatureC()` 替換點。
- 🚶 **廚房有人偵測**：HC-SR501 PIR 紅外線移動偵測，60 秒內有活動視為有人（PIR 看的是移動，靜止站著可能無訊號，故以「最近活動」判斷）。
- 💨 **瓦斯濃度趨勢**：MQ 系列感測（MQ-2／MQ-5 等）相對濃度，未校正值僅供趨勢與異常判斷，不是合格 ppm 量測。
- ⏱️ **離席逾時警示**：爐溫 > 80°C 且廚房無人超過 180 秒（可調）→ 蜂鳴 + MQTT 警示。
- 🧠 **AI 風險分數（邊緣運算）**：溫度、離席時間、瓦斯濃度三因子加權 0–100 分；
  ≥ 60 提醒、≥ 85 緊急警示。全部在 ESP32 本地計算，斷網仍可蜂鳴。
- 📡 **MQTT JSON**：遙測、警示、上下線狀態三個主題，QoS 1、保留最後狀態。
- 🖥️ **儀表板**：`index.html` 單檔（CSS/JS 內嵌，MQTT.js 由 CDN 載入），**真實模式預設**訂閱 MQTT 等待裝置、不顯示假數據；四種情境為手動開啟的示範模擬，明確標示。

## 系統架構

```
DS18B20 / 熱電偶 ─┐
HC-SR501 PIR ─────┼─► ESP32 ──► 本地判斷（離席計時 + 風險分數）──► 蜂鳴器 / LED
MQ 瓦斯感測 ──────┘        │
                           └──► MQTT (JSON) ──► 儀表板 / 家屬推播（LINE、App 等，依部署）
                                                        ▲
                                              僅警示，不控制瓦斯閥門
```

## 硬體與接線

| 元件 | ESP32 接腳 | 備註 |
|---|---|---|
| DS18B20 資料線 | GPIO 4 | 需 4.7kΩ 上拉至 3.3V；探頭固定於鍋壁／爐具側面近似量測，勿入火焰 |
| HC-SR501 PIR OUT | GPIO 27 | 5V 供電（多數模組可 5–20V），OUT 為 3.3V 邏輯；開機需 30–60 秒暖機 |
| MQ 感測 AO | GPIO 34 (ADC1) | 5V 供電、需預熱；AO 若超過 3.3V 必須分壓後再進 ADC |
| 蜂鳴器（有源） | GPIO 26 | 大電流蜂鳴器請經電晶體驅動，不要直連 GPIO 取電 |
| 狀態 LED | GPIO 2 | 板載 LED，風險 ≥ 60 亮起 |
| 電源 | 5V / USB | 建議獨立供電，避免與瓦斯設備共用不穩定電源 |

> MQ 感測器對酒精、烹煮油煙也會有反應，門檻務必在實際廚房環境校準後再啟用警示，
> 避免誤報讓長輩直接拔掉裝置——誤報率比靈敏度更影響長期使用意願。

## 韌體

檔案：[`firmware/stove-left-on-guard.ino`](firmware/stove-left-on-guard.ino)

- 開發板：ESP32 Dev Module；函式庫：PubSubClient、OneWire、DallasTemperature（WiFi 為內建）。
- 修改檔案開頭設定：Wi-Fi 與 MQTT broker。範例只放佔位字串，**切勿把真實密碼 commit 進 repo**：

```cpp
const char* WIFI_SSID     = "YOUR_WIFI_SSID";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
const char* MQTT_HOST     = "broker.emqx.io";  // 改成自己的 broker
```

- 主要門檻（韌體開頭可調）：`TEMP_HOT_C = 80`、`TEMP_DANGER_C = 220`、
  `GAS_WARN_PPM = 800`、`GAS_DANGER_PPM = 1400`、`AWAY_LIMIT_MS = 180000`（離席 180 秒）。

## MQTT 主題與 JSON

| 主題 | 方向 | 說明 |
|---|---|---|
| `home/kitchen/stove_guard/telemetry` | ESP32 → 訂閱者 | 每 5 秒遙測（retained） |
| `home/kitchen/stove_guard/alert` | ESP32 → 訂閱者 | 警示事件（retained、去重複） |
| `home/kitchen/stove_guard/status` | ESP32 → 訂閱者 | `{"online":true/false}`，含 LWT 遺囑 |

遙測範例：

```json
{
  "device": "stove-guard-01",
  "temp_c": 186.5,
  "temp_ok": true,
  "gas_ppm_approx": 420,
  "pir_present": false,
  "away_sec": 195,
  "risk_score": 78,
  "risk_factors": { "temp": 25, "away": 40, "gas": 8 },
  "stove_hot": true,
  "auto_shutoff": false,
  "ts_ms": 123456789
}
```

警示範例（`code`：`absence_timeout`／`gas_high`／`overheat`／`risk_emergency`）：

```json
{
  "device": "stove-guard-01",
  "level": "danger",
  "code": "absence_timeout",
  "message": "Stove hot and kitchen empty over limit. Return and turn off manually. Alert only - no auto shutoff.",
  "temp_c": 205.0,
  "gas_ppm_approx": 430,
  "away_sec": 182,
  "risk_score": 86,
  "auto_shutoff": false,
  "ts_ms": 123456789
}
```

`auto_shutoff` 恆為 `false`，是刻意的設計宣告：本裝置不控制瓦斯。

## 風險分數計算

| 因子 | 權重 | 計算方式 |
|---|---|---|
| 溫度 | 0–40 | `clamp((temp_c − 60) / 200, 0, 1) × 40` |
| 離席 | 0–40 | 爐熱且無人時 `clamp(away_sec / 180, 0, 1) × 40`，有人或爐冷為 0 |
| 瓦斯 | 0–35 | `clamp((gas_ppm_approx − 300) / 1400, 0, 1) × 35` |

總分上限 100。儀表板模擬與韌體使用同一套公式，方便先用模擬調門檻、再燒錄實機。

## 儀表板與示範展示

線上版：https://tsengmo.github.io/stove-left-on-guard/（也可直接用瀏覽器開啟 [`index.html`](index.html)）。
預設為真實模式：訂閱 MQTT 等待裝置數據，未收到前只顯示等待與 `--`。
沒有硬體時切換到示範模式，上方四顆情境按鈕可切換模擬情境（明確標示為示範數據）：

1. **正常烹煮**：有人在廚房，風險低。
2. **離開廚房忘關爐**：離席計時加速（模擬 10 倍速），超過 180 秒觸發危險警示。
3. **瓦斯濃度上升**：濃度衝過危險門檻，顯示正確處置步驟。
4. **已關爐／冷卻中**：溫度回落、計時歸零、事件留痕。

實機部署時儀表板真實模式已內建 MQTT over WebSocket 訂閱
`home/kitchen/stove_guard/{telemetry,alert,status}`，欄位與韌體對齊；示範模式僅供無硬體時手動開啟。

## 部署建議

- PIR 對準廚房主要活動區，避開爐火熱氣直吹（熱氣流可能造成誤觸發）。
- 溫度探頭位置先用實際烹煮驗證：小火／大火／關火餘熱各記錄一次，再定 `TEMP_HOT_C`。
- 警示通知建議至少兩路：現場蜂鳴（提醒長輩本人）+ 家屬推播（遠端確認）。
- 每月測試一次：開爐、離開廚房，確認警示與推播都正常；MQ 感測器依廠商壽命定期更換。

## 限制

- DS18B20 上限 125°C，只能量「熱不熱」的近似趨勢；要量爐心高溫請用熱電偶。
- MQ 為未校正相對值，受溫濕度、油煙、酒精影響，不能當合格漏氣警報器。
- PIR 偵測不到靜止的人；長輩久坐廚房不動可能被判離席，靠 60 秒活動窗與 180 秒逾時緩衝。
- 本專案為展示／研究用途，未通過任何消防或瓦斯安全認證。

## 授權

MIT License © 2026 曾默 / tsengmo，詳見 [LICENSE](LICENSE)。
