# CubiAI — An IoT-Based Intelligent Voice Assistant

CubiAI is a voice assistant built from an ESP32, an INMP441 microphone, a 16×2 LCD
and a Python (Flask) backend powered by Google's Gemini AI.

```
button OR say "Cubi" -> ESP32 records 5 s (INMP441, 16 kHz) -> Wi-Fi -> Flask /voice
       -> Gemini understands the speech and answers -> ESP32 -> LCD shows the answer
```

No speaker or amplifier is used: the answer is **shown on the LCD** instead of spoken.

---

## 1. Hardware

| Component                               | ESP32 pin        |
| --------------------------------------- | ---------------- |
| Push button                             | GPIO 27          |
| Red LED (error)                         | GPIO 17          |
| Yellow LED (recording / waiting for AI) | GPIO 18          |
| Green LED (answer received)             | GPIO 19          |
| LCD SDA                                 | GPIO 21          |
| LCD SCL                                 | GPIO 22          |
| INMP441 SCK                             | GPIO 26          |
| INMP441 WS                              | GPIO 25          |
| INMP441 SD                              | GPIO 33          |
| INMP441 VDD / GND / L/R                 | 3.3V / GND / GND |
| LCD I2C address                         | `0x27`           |

## 2. Software

- Windows 10/11, Python 3.13, Arduino IDE with the **esp32** board package (3.3.x)
- Arduino library **LiquidCrystal_I2C** (by Marco Schwartz / Frank de Brabander)
- Board selected in Arduino IDE: **ESP32 Dev Module**

## 3. Project layout

```
D:\CubiAi
├── venv\                  Python virtual environment
├── app.py                 Flask backend (/health, /test-gemini, /voice)
├── .env                   your secrets (never share / commit)
├── .gitignore
├── requirements.txt
├── README.md
└── cubiai\
    └── voice_lcd\
        └── voice_lcd.ino   ← the main ESP32 sketch (flash this one)
    (diagnostic sketches kept for troubleshooting:
     cubiai.ino, diagnostic_wifi, diag_wpa3, voice_test, Zz_diag)
```

## 4. First-time setup

### Python backend

```powershell
python -m venv venv
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass
.\venv\Scripts\Activate.ps1

# Use "python -m pip" — on some PCs the pip.exe launcher is blocked by policy.
python -m pip install flask python-dotenv google-genai
```

Copy `.env.example` to `.env` and put your real Gemini API key in it:

```env
GEMINI_API_KEY=your_key_from_https://aistudio.google.com/apikey
GEMINI_MODEL=gemini-3.5-flash-lite
```

### ESP32

1. Open `cubiai\voice_lcd\voice_lcd.ino` in Arduino IDE
2. Set `WIFI_SSID`, `WIFI_PASSWORD` and **`SERVER_IP`** (your PC's LAN IP, see below)
3. Tools → Board → **ESP32 Dev Module**; Tools → Port → your COM port
4. Upload, then open Serial Monitor at **115200 baud**

## 5. Running the system

1. **Find your PC's IP** (it can change when the router reassigns it):

   ```powershell
   ipconfig
   ```

   Use the IPv4 address of your Wi-Fi adapter (e.g. `192.168.1.14`) in `SERVER_IP`.

2. **Allow the port through Windows Firewall** (once, in an **Administrator** PowerShell):

   ```powershell
   New-NetFirewallRule -DisplayName "CubiAI Flask 5000" -Direction Inbound -Protocol TCP -LocalPort 5000 -Action Allow -Profile Any
   ```

3. **Start the backend**:

   ```powershell
   python app.py
   ```

   Test it in another terminal:

   ```powershell
   Invoke-RestMethod http://127.0.0.1:5000/health
   ```

4. Power the ESP32, wait for `CubiAI ready / Say Cubi!` on the LCD.
5. **Ask a question** either way:
   - press the button and speak, **or**
   - say **"Cubi"** clearly; when the LCD shows `Cubi? Yes! / Ask a question`,
     start your question.
6. **Recording stops automatically** when you stop speaking (about 0.7 s of
   silence), or immediately if you press the button again, or at the 6-second
   safety limit. You do not need to count seconds or time your speech.

### About the wake word

The ESP32 cannot recognise speech by itself, so the wake word is checked on the
the backend. While idle, the sketch watches the microphone loudness; when it
hears speech it records a clip (until you stop speaking, max 2 s) and sends it
to `/wake`. Gemini answers YES/NO for "Cubi". If YES, the question recording
starts immediately (no pause).

- There is a **4-second cooldown** between wake checks to save API calls.
- Tune `WAKE_LEVEL` in the sketch if the watcher triggers on background noise
  (raise it) or misses your voice (lower it).
- Tune `QUESTION_SILENCE_MS` (default 700) / `WAKE_SILENCE_MS` (default 450) if
  recording stops too early or too late.
- The **button always works**, regardless of the wake word — press it to start,
  press it again to stop recording early.
- The wake feature uses one small Gemini call per detected sound; if you want to
  save free-tier quota, use the button instead.

## 6. Backend API

| Endpoint       | Method                                                      | Purpose                                                                 |
| -------------- | ----------------------------------------------------------- | ----------------------------------------------------------------------- |
| `/health`      | GET                                                         | Is the backend alive? Shows the model and whether the key is configured |
| `/test-gemini` | GET                                                         | Ask Gemini a fixed question to test the API key                         |
| `/voice`       | POST (multipart/form-data, field `audio`, file `audio.wav`) | Receive a WAV recording, answer with Gemini                             |
| `/wake`        | POST (same format as `/voice`)                              | Short clip; returns `{"wake": true}` if the word "Cubi" was spoken      |

`/voice` returns:

```json
{
  "status": "ok",
  "response": "The capital of France is Paris.",
  "model_used": "gemini-3.1-flash-lite",
  "audio": {
    "channels": 1,
    "duration_s": 5.0,
    "frames": 80000,
    "sample_rate": 16000,
    "sample_width": 2
  }
}
```

Errors return `{"status": "error", "message": "..."}` with HTTP 400/500.

## 7. LED behaviour

| State                       | LED     | LCD                                                                              |
| --------------------------- | ------- | -------------------------------------------------------------------------------- |
| Idle / listening            | all off | `CubiAI ready / Press button` or `Listening... / Speak now`                      |
| Processing / waiting for AI | Yellow  | `Thinking... / Waiting for AI`                                                   |
| AI response received        | Green   | the answer (auto-scrolls if longer than 2 lines)                                 |
| Error                       | Red     | reason: `Wi-Fi problem`, `No backend`, `Mic error`, `No voice heard`, `AI error` |

## 8. Important notes from development

- **Wi-Fi security**: this router is WPA2/WPA3 mixed, which causes ESP32
  `4WAY_HANDSHAKE_TIMEOUT` (reason 15). The sketch forces plain WPA2 with
  `WiFi.setMinSecurity(WIFI_AUTH_WPA2_PSK)` — keep that line.
- **Microphone gain**: the INMP441 is very sensitive. Samples are shifted by
  `>>19` (not `>>16`) and clamped so speech is not clipped.
- **ESP32 RAM**: the audio is streamed to the server in small chunks while
  recording, so the sketch works on a plain ESP32 with no PSRAM.
- **Laptop IP**: `SERVER_IP` is the PC's Wi-Fi address. If the router gives it a
  new address, update the sketch (or reserve the IP in the router's DHCP settings).
- **Model**: `gemini-3.5-flash-lite` is the default (fastest, ~1 s).
  `gemini-3.1-flash-lite` is the fallback; `gemini-3.8-flash` is often
  overloaded (503) and is avoided. Each model attempt fails fast (one try,
  30 s timeout) so a busy model never stalls a request.

## 9. Troubleshooting

| Symptom                                    | Fix                                                                                         |
| ------------------------------------------ | ------------------------------------------------------------------------------------------- |
| `Wi-Fi FAILED` in Serial Monitor           | Correct password, 2.4 GHz SSID, keep `setMinSecurity(WPA2)`                                 |
| `Backend connection failed`                | Is `python app.py` running? Is `SERVER_IP` the PC's current IP? Is the firewall rule added? |
| LCD shows `Error / Init failed` at boot    | Press the board's RESET button; check wiring                                                |
| LCD blank                                  | Check SDA=21/SCL=22, address `0x27`, turn the contrast screw on the LCD backpack            |
| `Peak level: 32767`                        | Mic clipping — tell me; shift the sample further (e.g. `>>20`)                              |
| `No voice heard`                           | Speak louder/closer; the threshold is 400 on the `>>19` scale                               |
| `response: "Sorry, I did not catch that."` | The audio had no clear speech — check mic wiring (`SD`=33, `L/R`=GND)                       |
