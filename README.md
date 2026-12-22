# ESP32-S3 Wi-Fi 遙控小車

嵌入式系統設計課程期末專題。使用 ESP32-S3-DevKitC-1 建立 Wi-Fi AP 與網頁伺服器，透過手機瀏覽器控制 L298N 驅動的雙輪小車，不需額外安裝 App 或使用外部路由器。

## 功能

- 前進、後退、左轉、右轉與停止。
- PWM 速度調整、漸進加速及反轉等待。
- 按住方向鍵移動，放開後停止；指令逾時自動停止。
- FreeRTOS Queue 傳遞最新版指令，分離網路通訊與馬達控制任務。
- 序列監控顯示 HTTP、指令解析、Queue、GPIO 與 PWM 診斷結果。

## 開發環境與硬體

- Arduino IDE 1.8.19
- Arduino-ESP32 Core 2.0.14（ESP32S3 Dev Module）
- ESP32-S3-DevKitC-1、L298N、直流減速馬達 × 2
- 行動電源、7.2V 標稱串聯電池盒、麵包板及接線

| ESP32-S3 | L298N | 用途 |
| --- | --- | --- |
| GPIO4 | ENA | 左馬達 PWM |
| GPIO5 | IN1 | 左馬達方向 |
| GPIO6 | IN2 | 左馬達方向 |
| GPIO7 | IN3 | 右馬達方向 |
| GPIO8 | IN4 | 右馬達方向 |
| GPIO9 | ENB | 右馬達 PWM |
| GND | GND | 共同接地 |

ESP32 使用行動電源獨立供電，L298N 與馬達由電池盒供電。兩者須共地，正電源不相接。使用 PWM 時須移除 ENA、ENB 跳線帽並確認信號腳，不得將固定 5V 接到 ESP32 GPIO。首次測試以斷開馬達電源、確認接線及低速架空車輪為原則。

## 使用方式

1. 開啟 Arduino 專題的 `.ino` 程式，選擇 ESP32S3 Dev Module 及正確的 COM 埠，編譯並上傳。
2. ESP32 啟動後，手機連接 Wi-Fi `ESP32_CAR`，密碼依程式內 `PASSWORD` 設定。
3. 在瀏覽器開啟 [http://192.168.4.1](http://192.168.4.1)。
4. 使用方向按鈕及速度滑桿操控小車。
5. 若需除錯，開啟序列監控視窗，鮑率設為 115200。

## 程式架構

```text
手機網頁 → HTTP Server → 指令解析與映射
                              ↓
                        FreeRTOS Queue
                              ↓
                          Motor Task
                              ↓
                        GPIO / PWM → L298N → 馬達
```

- `handleCommand()`：驗證指令及計算左右馬達的目標 PWM。
- `motorTask()`：接收最新指令，處理逾時、加減速及反轉等待。
- `writeMotor()`：輸出方向訊號及 PWM。
- `verifyOutput()`：讀回 GPIO 與 PWM 設定值以進行診斷（非實體波形量測）。

## 主要參數

目前實作的 PWM 上限如下；其他時序沿用診斷版設定：

| 參數 | 設定 |
| --- | --- |
| MAX_PWM | 200 |
| TURN_PWM | 180 |
| PWM_FREQ | 1000 Hz |
| PWM_BITS | 8 bit |
| RAMP_STEP / RAMP_MS | 2 / 50 ms |
| REVERSE_MS | 300 ms |
| TIMEOUT_MS | 500 ms |

## 測試成果

已完成 Wi-Fi 連線、網頁控制、前進、後退及轉向測試。
