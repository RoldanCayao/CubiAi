
/*
 * CubiAI: An IoT-Based Intelligent Voice Assistant
 * ESP32 Full Sketch - Stage 6 (LCD Response)
 *
 * Hardware:
 * Push Button  -> GPIO 27
 * Red LED      -> GPIO 17
 * Yellow LED   -> GPIO 18
 * Green LED    -> GPIO 19
 *
 * LCD SDA      -> GPIO 21
 * LCD SCL      -> GPIO 22
 * LCD Address  -> 0x27
 *
 * INMP441:
 * SCK          -> GPIO 26
 * WS           -> GPIO 25
 * SD           -> GPIO 33
 *
 * Flow:
 * Button pressed -> Record 5 seconds -> Send WAV to Flask
 * -> Gemini processes audio -> Receive response -> Display on LCD
 *
 * LEDs:
 * Red    = Error
 * Yellow = Recording / Processing
 * Green  = AI response received
 * Off    = Idle
 */

#include <WiFi.h>
#include <ESP_I2S.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// ================= WIFI SETTINGS =================

const char *WIFI_SSID = "PLDTHOMEFIBReaed0";
const char *WIFI_PASSWORD = "PLDTWIFIkz4gv";

const char *SERVER_IP = "192.168.1.14";
const uint16_t SERVER_PORT = 5000;

// ================= PIN SETTINGS =================

const int PIN_BUTTON = 27;

const int LED_RED = 17;
const int LED_YELLOW = 18;
const int LED_GREEN = 19;

// INMP441 microphone
const int PIN_MIC_SCK = 26;
const int PIN_MIC_WS = 25;
const int PIN_MIC_SD = 33;

// LCD
const int LCD_SDA = 21;
const int LCD_SCL = 22;
const uint8_t LCD_ADDR = 0x27;

// ================= AUDIO SETTINGS =================

const uint32_t SAMPLE_RATE = 16000;

// There is no fixed recording time any more. The ESP32 records while you
// speak and stops when you stop:
//   - recording ends after silenceMs of quiet, OR
//   - immediately if you press the button again, OR
//   - at MAX_*_SECONDS as a safety limit (the WAV is padded with silence
//     up to this length so the HTTP Content-Length is known in advance).
//
// The max is kept small on purpose: every byte of padding still has to be
// uploaded, so a big max makes the whole system feel slow.
const int MAX_QUESTION_SECONDS = 6;
const uint32_t DATA_BYTES = SAMPLE_RATE * MAX_QUESTION_SECONDS * 2;

const int MAX_WAKE_SECONDS = 2;
const uint32_t WAKE_BYTES = SAMPLE_RATE * MAX_WAKE_SECONDS * 2;

// A chunk is "quiet" when its loudest sample is below this (>>19 scale:
// quiet room ~50-100, normal voice ~1000-4000).
const long VOICE_LEVEL = 400;

// How long to wait for silence before ending a recording.
// Question: a short pause lets you think, but not so long that it feels
// stuck. Wake word: a spoken "Cubi" is short, so end the clip quickly.
const unsigned long QUESTION_SILENCE_MS = 700;
const unsigned long WAKE_SILENCE_MS = 450;

// Wake-word listening: continuously watch mic loudness; when speech is
// heard, record a clip and ask the backend if it was "Cubi".
const long WAKE_LEVEL = 700;
const float MIC_GAIN = 4.0f;
// Don't re-trigger within this time after a check (saves API calls).
const unsigned long WAKE_COOLDOWN_MS = 2500;
// If nobody spoke during a wake clip (background noise), stop recording
// quickly instead of waiting for the full clip length.
const unsigned long WAKE_NO_VOICE_MS = 800;

// ================= GLOBAL VARIABLES =================

I2SClass i2s;
LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);

bool microphoneReady = false;

// When true, the button still works but the wake-word watcher is paused
// (used while a question is being recorded/answered).
bool wakePaused = false;

// ================= ERROR CODES =================

const int ERR_NONE = 0;
const int ERR_WIFI = 1;
const int ERR_BACKEND = 2;
const int ERR_MIC = 3;
const int ERR_NO_VOICE = 4;
const int ERR_SERVER = 5;

int lastError = ERR_NONE;

// ================= LED CONTROL =================

void setLeds(bool red, bool yellow, bool green) {
  digitalWrite(LED_RED, red ? HIGH : LOW);
  digitalWrite(LED_YELLOW, yellow ? HIGH : LOW);
  digitalWrite(LED_GREEN, green ? HIGH : LOW);
}

// ================= LCD HELPERS =================

void lcdShow(const char *line1, const char *line2) {
  lcd.clear();

  char buf[17];

  snprintf(buf, sizeof(buf), "%-16s", line1);
  lcd.setCursor(0, 0);
  lcd.print(buf);

  snprintf(buf, sizeof(buf), "%-16s", line2);
  lcd.setCursor(0, 1);
  lcd.print(buf);
}

int wrapText(
    const String &text,
    String lines[],
    int maxLines,
    int maxChars
) {
  int count = 0;
  int start = 0;
  int len = text.length();

  while (start < len && count < maxLines) {
    int remaining = len - start;

    if (remaining <= maxChars) {
      lines[count++] = text.substring(start);
      break;
    }

    int cut = start + maxChars;
    int space = -1;

    for (int i = cut; i > start; i--) {
      if (text[i] == ' ') {
        space = i;
        break;
      }
    }

    if (space == -1) {
      space = cut;
    }

    lines[count++] = text.substring(start, space);

    start = space;

    while (start < len && text[start] == ' ') {
      start++;
    }
  }

  return count;
}

void displayAnswer(const String &text) {
  String lines[24];

  int total = wrapText(text, lines, 24, 16);

  if (total <= 2) {
    lcdShow(
      total > 0 ? lines[0].c_str() : "",
      total > 1 ? lines[1].c_str() : ""
    );
    return;
  }

  unsigned long pageDelay = 1800;

  if (total > 6) pageDelay = 1200;
  if (total > 12) pageDelay = 800;

  for (int i = 0; i < total; i += 2) {
    lcdShow(
      lines[i].c_str(),
      (i + 1 < total) ? lines[i + 1].c_str() : ""
    );

    delay(pageDelay);
  }
}

// ================= WIFI CONNECTION =================

bool connectWiFi() {
  Serial.printf("Connecting to Wi-Fi: %s\n", WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.setMinSecurity(WIFI_AUTH_WPA2_PSK);

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long start = millis();

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - start < 20000
  ) {
    delay(500);
    Serial.print(".");
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("Wi-Fi connected!");

    Serial.print("ESP32 IP: ");
    Serial.println(WiFi.localIP());

    Serial.print("Signal strength: ");
    Serial.print(WiFi.RSSI());
    Serial.println(" dBm");

    return true;
  }

  Serial.println("Wi-Fi connection failed!");
  return false;
}

// ================= MICROPHONE INITIALIZATION =================

bool startMicrophone() {
  i2s.setPins(
    PIN_MIC_SCK,
    PIN_MIC_WS,
    -1,
    PIN_MIC_SD
  );

  bool success = i2s.begin(
    I2S_MODE_STD,
    SAMPLE_RATE,
    I2S_DATA_BIT_WIDTH_32BIT,
    I2S_SLOT_MODE_MONO,
    I2S_STD_SLOT_LEFT
  );

  if (!success) {
    Serial.println("I2S microphone initialization FAILED!");
    return false;
  }

  Serial.println("INMP441 microphone ready!");
  return true;
}

// ================= WAV HEADER =================

void writeWavHeader(uint8_t *buf, uint32_t dataBytes) {
  uint32_t chunkSize = dataBytes + 36;

  uint16_t audioFormat = 1;
  uint16_t channels = 1;
  uint16_t bitsPerSample = 16;

  uint32_t byteRate =
      SAMPLE_RATE * channels * (bitsPerSample / 8);

  uint16_t blockAlign =
      channels * (bitsPerSample / 8);

  uint32_t fmtSize = 16;

  memcpy(buf + 0, "RIFF", 4);
  memcpy(buf + 4, &chunkSize, 4);
  memcpy(buf + 8, "WAVE", 4);

  memcpy(buf + 12, "fmt ", 4);
  memcpy(buf + 16, &fmtSize, 4);
  memcpy(buf + 20, &audioFormat, 2);
  memcpy(buf + 22, &channels, 2);
  memcpy(buf + 24, &SAMPLE_RATE, 4);
  memcpy(buf + 28, &byteRate, 4);
  memcpy(buf + 32, &blockAlign, 2);
  memcpy(buf + 34, &bitsPerSample, 2);

  memcpy(buf + 36, "data", 4);
  memcpy(buf + 40, &dataBytes, 4);
}

// ================= RELIABLE TCP WRITE =================

bool writeAll(
    WiFiClient &client,
    const uint8_t *data,
    size_t length
) {
  size_t sent = 0;
  unsigned long start = millis();

  while (sent < length) {
    if (!client.connected()) {
      return false;
    }

    size_t written = client.write(
      data + sent,
      length - sent
    );

    sent += written;

    if (written == 0) {
      if (millis() - start > 10000) {
        Serial.println("TCP write timeout!");
        return false;
      }

      delay(1);
    } else {
      start = millis();
    }
  }

  return true;
}

// ================= READ MICROPHONE =================

// Reads one chunk of INMP441 samples, converts to 16-bit mono PCM.
// Returns number of PCM bytes written to pcmOut, and sets peakOut to
// the loudest sample in this chunk (used by wake detection).

size_t readMicChunk(
    uint8_t *pcmOut,
    size_t maxSamples,
    long *peakOut = nullptr
) {
  static int32_t raw[1024];

  if (maxSamples > 1024) {
    maxSamples = 1024;
  }

  size_t bytesRequested =
      maxSamples * sizeof(int32_t);

  size_t got = i2s.readBytes(
    (char *)raw,
    bytesRequested
  );

  size_t gotSamples =
      got / sizeof(int32_t);

  for (size_t i = 0; i < gotSamples; i++) {

    // Convert INMP441 32-bit reading to 16-bit audio
    long sample = ((long)raw[i]) >> 19;

    // Apply microphone gain
    sample = (long)(sample * MIC_GAIN);

    // Prevent audio clipping
    if (sample > 32767) sample = 32767;
    if (sample < -32768) sample = -32768;

    int16_t pcmSample = (int16_t)sample;

    uint16_t unsignedSample = (uint16_t)pcmSample;

    pcmOut[i * 2] =
        (uint8_t)(unsignedSample & 0xFF);

    pcmOut[i * 2 + 1] =
        (uint8_t)((unsignedSample >> 8) & 0xFF);

    if (peakOut) {
      long amplitude =
          pcmSample < 0 ? -(long)pcmSample : pcmSample;

      if (amplitude > *peakOut) {
        *peakOut = amplitude;
      }
    }
  }

  return gotSamples * 2;
}

// ================= JSON RESPONSE EXTRACTOR =================

// Extracts the value of the JSON "response" field.
// Handles common JSON escape sequences.
String extractResponse(const String &json) {
  int key = json.indexOf("\"response\"");

  if (key < 0) return "";

  int colon = json.indexOf(':', key);

  if (colon < 0) return "";

  int start = json.indexOf('"', colon + 1);

  if (start < 0) return "";

  String output;
  output.reserve(256);

  bool closed = false;

  for (unsigned int i = start + 1; i < json.length(); i++) {
    char c = json[i];

    if (c == '"') {
      closed = true;
      break;
    }

    if (c == '\\') {
      if (i + 1 >= json.length()) {
        return "";
      }

      char next = json[++i];

      switch (next) {
        case '"':
          output += '"';
          break;

        case '\\':
          output += '\\';
          break;

        case '/':
          output += '/';
          break;

        case 'b':
          output += ' ';
          break;

        case 'f':
          output += ' ';
          break;

        case 'n':
          output += ' ';
          break;

        case 'r':
          output += ' ';
          break;

        case 't':
          output += ' ';
          break;

        case 'u':
          // Skip four hexadecimal digits.
          // The LCD output is kept ASCII-friendly.
          if (i + 4 >= json.length()) {
            return "";
          }

          i += 4;
          output += '?';
          break;

        default:
          output += next;
          break;
      }
    } else {
      output += c;
    }
  }

  if (!closed) {
    return "";
  }

  output.trim();
  return output;
}

// ================= HTTP RESPONSE READER =================

// Reads one HTTP line, ending at newline.
String readHttpLine(WiFiClient &client, unsigned long timeoutMs) {
  String line;
  unsigned long start = millis();

  while (millis() - start < timeoutMs) {
    while (client.available()) {
      char c = (char)client.read();

      if (c == '\n') {
        return line;
      }

      if (c != '\r') {
        line += c;
      }
    }

    if (!client.connected() && !client.available()) {
      break;
    }

    delay(2);
  }

  return line;
}

// ================= SEND AUDIO TO BACKEND =================

// Records audio that stops when you stop speaking, streams it as a WAV
// multipart POST to `endpoint` ("/voice" or "/wake"), and fills bodyOut with
// the JSON response. Returns true on HTTP 200.
//
// totalAudioBytes is the MAXIMUM size of the recording (the HTTP
// Content-Length must be known before the body is sent). If you stop talking
// early, the rest is filled with silence.
//
// silenceMs       – end the recording after this long of quiet speech.
// requireVoice    – if true, abort (lastError = ERR_NO_VOICE) when nobody spoke.
// noVoiceGiveUpMs – if > 0 and nobody has spoken after this long, stop early
//                   (used for the wake clip so background noise does not
//                   make us wait for the whole clip).
bool uploadAudio(
    const char *endpoint,
    uint32_t totalAudioBytes,
    unsigned long silenceMs,
    bool requireVoice,
    unsigned long noVoiceGiveUpMs,
    String &bodyOut
) {
  lastError = ERR_NONE;

  if (!microphoneReady) {
    Serial.println("Microphone is not ready!");
    lastError = ERR_MIC;
    return false;
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Wi-Fi disconnected! Reconnecting...");

    if (!connectWiFi()) {
      lastError = ERR_WIFI;
      return false;
    }
  }

  WiFiClient wifiClient;
  wifiClient.setTimeout(30000);

  Serial.println("Connecting to Python backend...");

  if (!wifiClient.connect(SERVER_IP, SERVER_PORT)) {
    Serial.println("Backend connection failed, retrying...");
    delay(500);

    if (!wifiClient.connect(SERVER_IP, SERVER_PORT)) {
      Serial.println("Backend connection failed!");
      lastError = ERR_BACKEND;
      return false;
    }
  }

  Serial.println("Backend connected!");

  const char *boundary = "----CubiAIBoundary";

  String head =
      String("--") + boundary + "\r\n" +
      "Content-Disposition: form-data; name=\"audio\"; filename=\"audio.wav\"\r\n" +
      "Content-Type: audio/wav\r\n\r\n";

  String tail =
      String("\r\n--") + boundary + "--\r\n";

  uint32_t bodyLength =
      44 + totalAudioBytes + head.length() + tail.length();

  // HTTP request
  wifiClient.print(String("POST ") + endpoint + " HTTP/1.1\r\n");

  wifiClient.print(
    String("Host: ") +
    SERVER_IP + ":" + String(SERVER_PORT) +
    "\r\n"
  );

  wifiClient.print(
    String("Content-Type: multipart/form-data; boundary=") +
    boundary + "\r\n"
  );

  wifiClient.print(
    String("Content-Length: ") +
    String(bodyLength) + "\r\n"
  );

  wifiClient.print("Connection: close\r\n\r\n");

  wifiClient.print(head);

  // WAV header
  uint8_t wavHeader[44];
  writeWavHeader(wavHeader, totalAudioBytes);

  if (!writeAll(wifiClient, wavHeader, 44)) {
    Serial.println("Failed to send WAV header!");
    wifiClient.stop();
    lastError = ERR_WIFI;
    return false;
  }

  // Record audio. Recording stops when the speaker stops (SILENCE_MS of
  // quiet) or when the button is pressed again, or at the maximum length.
  setLeds(false, true, false);

  Serial.println();
  Serial.println("Recording... SPEAK NOW (stop talking to finish)");

  uint8_t pcmBuffer[2048];

  uint32_t sentBytes = 0;
  long peak = 0;               // loudest sample of the whole clip
  unsigned long lastVoiceMs = 0;  // when we last heard something loud
  bool heardVoice = false;
  // For "press the button again to stop": ignore the button until it has
  // been released once (it is still held from the press that started us).
  bool buttonReleased = false;

  unsigned long recordingStart = millis();

  while (sentBytes < totalAudioBytes) {
    size_t wantedSamples = 1024;

    if (sentBytes + wantedSamples * 2 > totalAudioBytes) {
      wantedSamples =
          (totalAudioBytes - sentBytes) / 2;
    }

    size_t pcmBytes = readMicChunk(
      pcmBuffer,
      wantedSamples
    );

    if (pcmBytes == 0) {
      Serial.println("Microphone returned zero bytes!");

      wifiClient.stop();
      lastError = ERR_MIC;
      return false;
    }

    // Measure peak audio level of this chunk
    long chunkPeak = 0;
    for (size_t i = 0; i + 1 < pcmBytes; i += 2) {
      int16_t sample =
          (int16_t)(pcmBuffer[i] | (pcmBuffer[i + 1] << 8));

      long amplitude =
          sample < 0 ? -(long)sample : (long)sample;

      if (amplitude > chunkPeak) chunkPeak = amplitude;
    }
    if (chunkPeak > peak) peak = chunkPeak;

    if (chunkPeak >= VOICE_LEVEL) {
      heardVoice = true;
      lastVoiceMs = millis();
    }

    if (!writeAll(wifiClient, pcmBuffer, pcmBytes)) {
      Serial.println("Audio transmission failed!");

      wifiClient.stop();
      lastError = ERR_WIFI;
      return false;
    }

    sentBytes += pcmBytes;

    // ---- Decide whether to keep recording ----
    // Stop when: we heard a voice AND it has been silent for silenceMs,
    // or the button was pressed again (push-to-stop).
    bool silenceReached = heardVoice &&
                          (millis() - lastVoiceMs >= silenceMs);
    if (!buttonReleased && digitalRead(PIN_BUTTON) == HIGH) {
      buttonReleased = true;
    }
    bool buttonStop = buttonReleased && digitalRead(PIN_BUTTON) == LOW;

    // Nobody spoke at all and the "give up" window passed (wake clip only).
    bool noVoiceTimeOut = !heardVoice && noVoiceGiveUpMs > 0 &&
                          (millis() - recordingStart >= noVoiceGiveUpMs);

    if (silenceReached || buttonStop || noVoiceTimeOut) {
      Serial.println(silenceReached ? "Silence -> stop recording."
                                    : buttonStop ? "Button -> stop recording."
                                                 : "No voice -> stop recording.");
      break;
    }
  }

  unsigned long elapsed =
      millis() - recordingStart;

  Serial.println("Recording complete!");

  Serial.printf(
    "Recording time: %lu ms\n",
    elapsed
  );

  Serial.printf(
    "Peak level: %ld (0-32767)\n",
    peak
  );

  if (requireVoice && !heardVoice) {
    Serial.println("Recording too quiet!");

    wifiClient.stop();
    lastError = ERR_NO_VOICE;
    return false;
  }

  // Pad the rest of the WAV with silence (the Content-Length we already sent
  // is the maximum size, so the server needs the full body).
  if (sentBytes < totalAudioBytes) {
    uint8_t silence[512] = {0};
    while (sentBytes < totalAudioBytes) {
      size_t n = totalAudioBytes - sentBytes;
      if (n > sizeof(silence)) n = sizeof(silence);
      if (!writeAll(wifiClient, silence, n)) {
        Serial.println("Audio padding failed!");
        wifiClient.stop();
        lastError = ERR_WIFI;
        return false;
      }
      sentBytes += n;
    }
  }

  Serial.printf(
    "Audio bytes sent: %lu\n",
    (unsigned long)sentBytes
  );

  // Finish multipart request
  if (!writeAll(
    wifiClient,
    (const uint8_t *)tail.c_str(),
    tail.length()
  )) {
    Serial.println("Failed to send multipart footer!");

    wifiClient.stop();
    lastError = ERR_WIFI;
    return false;
  }

  // Wait for backend
  setLeds(false, true, false);
  lcdShow("Thinking...", "Wait for it!");

  Serial.println("Waiting for AI response...");

  // Read HTTP status
  String statusLine = readHttpLine(wifiClient, 30000);

  Serial.print("HTTP Status: ");
  Serial.println(statusLine);

  if (statusLine.length() == 0) {
    Serial.println("No HTTP response received!");

    wifiClient.stop();
    lastError = ERR_SERVER;
    return false;
  }

  // Read HTTP headers and Content-Length
  int contentLength = -1;

  unsigned long headerStart = millis();

  while (millis() - headerStart < 30000) {
    String line = readHttpLine(wifiClient, 10000);

    if (line.length() == 0) {
      break;
    }

    String lowerLine = line;
    lowerLine.toLowerCase();

    if (lowerLine.startsWith("content-length:")) {
      contentLength = lowerLine.substring(15).toInt();
    }
  }

  Serial.print("Response Content-Length: ");
  Serial.println(contentLength);

  // Read response body
  String body;
  body.reserve(contentLength > 0 ? contentLength : 1024);

  unsigned long responseStart = millis();

  if (contentLength >= 0) {
    while (
      body.length() < (unsigned int)contentLength &&
      millis() - responseStart < 60000
    ) {
      while (
        wifiClient.available() &&
        body.length() < (unsigned int)contentLength
      ) {
        body += (char)wifiClient.read();
      }

      if (!wifiClient.connected() && !wifiClient.available()) {
        break;
      }

      delay(5);
    }
  } else {
    while (
      wifiClient.connected() || wifiClient.available()
    ) {
      while (wifiClient.available()) {
        body += (char)wifiClient.read();
      }

      if (millis() - responseStart > 60000) {
        break;
      }

      delay(5);
    }
  }

  wifiClient.stop();

  Serial.println("Backend response:");
  Serial.println(body);

  // Check HTTP status
  if (statusLine.indexOf("200") < 0) {
    Serial.println("Backend returned an error!");
    lastError = ERR_SERVER;
    return false;
  }

  if (
    contentLength >= 0 &&
    body.length() != (unsigned int)contentLength
  ) {
    Serial.println("Incomplete HTTP response body!");
    lastError = ERR_SERVER;
    return false;
  }

  bodyOut = body;
  return true;
}

// Records a question and asks Gemini for an answer (button / wake flow).
bool streamVoiceToServer(String &answerOut) {
  lcdShow("Listening...", "Speak now");

  String body;
  if (!uploadAudio("/voice", DATA_BYTES, QUESTION_SILENCE_MS, true, 0, body)) {
    return false;
  }

  String answer = extractResponse(body);

  if (answer.length() == 0) {
    Serial.println("Could not extract response from JSON!");
    lastError = ERR_SERVER;
    return false;
  }

  Serial.println();
  Serial.println("========== AI RESPONSE ==========");
  Serial.println(answer);
  Serial.println("=================================");

  answerOut = answer;
  return true;
}

// ================= WAKE WORD =================

// Extracts the JSON boolean value of a key, e.g. "wake":true -> true.
bool extractJsonBool(const String &json, const char *key) {
  String needle = String("\"") + key + "\"";
  int k = json.indexOf(needle);
  if (k < 0) return false;
  int colon = json.indexOf(':', k);
  if (colon < 0) return false;

  int t = json.indexOf("true", colon);
  int f = json.indexOf("false", colon);
  if (t < 0 && f < 0) return false;
  if (t >= 0 && (f < 0 || t < f)) return true;
  return false;
}

// Records a clip and asks the backend whether the wake word was spoken.
bool detectWake() {
  Serial.println("[wake] Sound detected -> checking wake word...");

  String body;
  if (!uploadAudio("/wake", WAKE_BYTES, WAKE_SILENCE_MS, false,
                   WAKE_NO_VOICE_MS, body)) {
    return false;
  }

  bool heard = extractJsonBool(body, "wake");
  Serial.printf("[wake] result: %s\n", heard ? "YES" : "no");
  return heard;
}

// Watches the microphone for speech while idle (non-blocking, called from loop).
// When loudness passes WAKE_LEVEL, records a short clip and checks for "Cubi".
// Returns true if the wake word was detected (caller should then run the
// normal question flow).
bool checkWakeWord() {
  static unsigned long lastWakeAttempt = 0;
  static unsigned long lastSoundCheck = 0;

  if (wakePaused) return false;

  unsigned long now = millis();
  if (now - lastSoundCheck < 50) return false;
  lastSoundCheck = now;

  // Peek at a small chunk of mic samples to see if there is a loud sound.
  // We cannot "unread" samples, so grab 512 samples; if it's quiet we accept
  // losing them (50 ms of audio) and continue listening.
  static uint8_t peekBuf[1024];
  long peak = 0;
  size_t n = readMicChunk(peekBuf, 512, &peak);
  if (n == 0) return false;

  if (peak < WAKE_LEVEL) return false;  // quiet, keep listening

  // Cooldown so we don't fire on every syllable
  if (now - lastWakeAttempt < WAKE_COOLDOWN_MS) return false;
  lastWakeAttempt = now;

  wakePaused = true;  // pause watcher while we check
  bool woke = detectWake();
  wakePaused = false;

  // If this was NOT the wake word, uploadAudio() has left the LCD on
  // "Thinking..." and the yellow LED on. Restore the idle screen so the
  // device never looks stuck.
  if (!woke) {
    setLeds(false, false, false);
    lcdShow("CubiAI ready", "Say Cubi!");
  }

  return woke;
}

// ================= SETUP =================

void setup() {
  Serial.begin(115200);
  delay(500);

  Serial.println();
  Serial.println("=== CubiAI: ESP32 Voice Assistant ===");

  pinMode(LED_RED, OUTPUT);
  pinMode(LED_YELLOW, OUTPUT);
  pinMode(LED_GREEN, OUTPUT);

  pinMode(PIN_BUTTON, INPUT_PULLUP);

  setLeds(false, false, false);

  // LCD
  Wire.begin(LCD_SDA, LCD_SCL);

  lcd.init();
  lcd.backlight();

  lcdShow("CubiAI", "Starting...");

  Serial.println("LCD ready");

  // Wi-Fi
  lcdShow("Wi-Fi", "Connecting...");

  bool wifiReady = connectWiFi();

  // Microphone
  microphoneReady = startMicrophone();

  if (!wifiReady || !microphoneReady) {
    setLeds(true, false, false);
    lcdShow("Error", "Init failed");

    Serial.println("Initialization failed!");
    return;
  }

  setLeds(false, false, false);

  lcdShow("CubiAI ready", "Say Cubi!");

  Serial.println();
  Serial.println("CubiAI is ready!");
  Serial.println("Say 'Cubi' (wake word) OR press the button.");
}

// ================= ERROR MESSAGES =================

void showError() {
  switch (lastError) {
    case ERR_WIFI:
      lcdShow("Wi-Fi problem", "Check router");
      break;

    case ERR_BACKEND:
      lcdShow("No backend", "Start Flask?");
      break;

    case ERR_MIC:
      lcdShow("Mic error", "Check wires");
      break;

    case ERR_NO_VOICE:
      lcdShow("No voice heard", "Speak louder");
      break;

    case ERR_SERVER:
      lcdShow("AI error", "Try again");
      break;

    default:
      lcdShow("Error", "Try again");
      break;
  }
}

// ================= WIFI WATCHDOG =================

unsigned long lastWifiCheck = 0;

void checkWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    lastWifiCheck = millis();
    return;
  }

  if (millis() - lastWifiCheck < 5000) {
    return;
  }

  lastWifiCheck = millis();

  Serial.println("Wi-Fi lost, reconnecting...");

  setLeds(true, false, false);
  lcdShow("Wi-Fi", "Reconnecting...");

  if (connectWiFi()) {
    setLeds(false, false, false);
    lcdShow("CubiAI ready", "Say Cubi!");
  } else {
    lcdShow("Wi-Fi failed", "Retrying...");
  }
}

// ================= MAIN LOOP =================

// After a question is answered (by button or wake word), show the idle screen.
void showIdle() {
  setLeds(false, false, false);
  lcdShow("CubiAI ready", "Say Cubi!");
  Serial.println();
  Serial.println("Ready. Say 'Cubi' or press the button again.");
}

void loop() {
  if (!microphoneReady) {
    delay(100);
    return;
  }

  checkWiFi();

  // ----- Path 1: button (unchanged) -----
  if (digitalRead(PIN_BUTTON) == LOW) {
    delay(50);

    // Confirm button press
    if (digitalRead(PIN_BUTTON) == LOW) {
      Serial.println();
      Serial.println("Button pressed!");

      String answer;

      if (streamVoiceToServer(answer)) {
        // Green = AI response received
        setLeds(false, false, true);

        displayAnswer(answer);

        setLeds(false, true, false);
        lcdShow("Response shown", "Say Cubi!");

      } else {
        // Red = error
        setLeds(true, false, false);

        showError();

        delay(2000);
      }

      setLeds(false, false, false);

      // Wait for button release
      while (digitalRead(PIN_BUTTON) == LOW) {
        delay(20);
      }

      showIdle();
    }

    delay(20);
    return;
  }

  // ----- Path 2: wake word "Cubi" -----
  // The mic is watched continuously. When someone speaks a short clip goes
  // to the backend; if Gemini hears "Cubi", we run the normal question flow.
  if (checkWakeWord()) {
    Serial.println();
    Serial.println("Wake word 'Cubi' heard!");

    setLeds(false, false, true);
    lcdShow("Cubi? Yes!", "Ask a question");

    // No pause: the user is already speaking, so start recording the
    // question right away. Recording still stops after 0.7 s of silence.
    String answer;

    if (streamVoiceToServer(answer)) {
      setLeds(false, false, true);

      displayAnswer(answer);

      setLeds(false, true, false);
      lcdShow("Response shown", "Say Cubi again");

    } else {
      setLeds(true, false, false);

      showError();

      delay(2000);
    }

    showIdle();
  }

  delay(20);
}
