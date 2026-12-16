
/*
 * CubiAI: An IoT-Based Intelligent Voice Assistant
 * ESP32 Full Sketch - Corrected Stage 6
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
 * Say "Cubi" -> Gemini confirms wake word
 * -> LCD signals readiness -> Record question
 * -> Send actual WAV length -> Gemini responds -> LCD displays answer
 *
 * Button is also supported as an alternative.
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
#include <esp_heap_caps.h>

// ================= WIFI SETTINGS =================

// Enter your own Wi-Fi credentials here.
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

const int MAX_QUESTION_SECONDS = 3;
const uint32_t DATA_BYTES = 96000;

const int MAX_WAKE_SECONDS = 2;
const uint32_t WAKE_BYTES =
    SAMPLE_RATE * MAX_WAKE_SECONDS * 2;

// --- Loudness scale (after >>19 and x MIC_GAIN) ---
// Measured on this board: quiet room ~230, normal speech ~1500-4000.
// Keep these ABOVE the quiet-room floor (~230), or the quiet room itself
// counts as "loud". If you want the wake word heard from farther away,
// lower WAKE_LEVEL a little (e.g. 450) - but never below ~350.
const long VOICE_LEVEL = 450;   // "someone is talking" during a question
const long WAKE_LEVEL = 450;    // "sound worth checking" while idle
const float MIC_GAIN = 4.0f;

const unsigned long QUESTION_SILENCE_MS = 700;
const unsigned long WAKE_SILENCE_MS = 450;

const unsigned long WAKE_COOLDOWN_MS = 2500;
const unsigned long WAKE_NO_VOICE_MS = 800;

// ================= GLOBAL VARIABLES =================

I2SClass i2s;
LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);

bool microphoneReady = false;
bool wakePaused = false;

unsigned long lastWifiCheck = 0;

// ================= ERROR CODES =================

const int ERR_NONE = 0;
const int ERR_WIFI = 1;
const int ERR_BACKEND = 2;
const int ERR_MIC = 3;
const int ERR_NO_VOICE = 4;
const int ERR_SERVER = 5;
const int ERR_MEMORY = 6;

int lastError = ERR_NONE;

// ================= FUNCTION DECLARATIONS =================

bool sendWavBytes(
    const char *endpoint,
    const uint8_t *pcm,
    uint32_t pcmLen,
    String &bodyOut
);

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

// How long to keep the final answer screen visible before going back to idle.
const unsigned long ANSWER_HOLD_MS = 5000;

void displayAnswer(const String &text) {
  String lines[24];

  int total = wrapText(text, lines, 24, 16);

  if (total <= 2) {
    lcdShow(
      total > 0 ? lines[0].c_str() : "",
      total > 1 ? lines[1].c_str() : ""
    );
    // Short answer: keep it on screen so it can actually be read.
    delay(ANSWER_HOLD_MS);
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

  // Hold the last page a little longer so the ending can be read.
  delay(ANSWER_HOLD_MS);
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

    lastWifiCheck = millis();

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
    long sample = ((long)raw[i]) >> 19;

    sample = (long)(sample * MIC_GAIN);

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
      if (i + 1 >= json.length()) return "";

      char next = json[++i];

      switch (next) {
        case '"': output += '"'; break;
        case '\\': output += '\\'; break;
        case '/': output += '/'; break;
        case 'b': output += ' '; break;
        case 'f': output += ' '; break;
        case 'n': output += ' '; break;
        case 'r': output += ' '; break;
        case 't': output += ' '; break;

        case 'u':
          if (i + 4 >= json.length()) return "";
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

  if (!closed) return "";

  output.trim();
  return output;
}

// ================= HTTP RESPONSE READER =================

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

// ================= SEND RECORDED WAV TO BACKEND =================

bool sendWavBytes(
    const char *endpoint,
    const uint8_t *pcm,
    uint32_t pcmLen,
    String &bodyOut
) {
  if (WiFi.status() != WL_CONNECTED) {
    if (!connectWiFi()) {
      lastError = ERR_WIFI;
      return false;
    }
  }

  WiFiClient wifiClient;
  wifiClient.setTimeout(60000);

  Serial.println("Connecting to Python backend...");

  if (!wifiClient.connect(SERVER_IP, SERVER_PORT)) {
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
      44 + pcmLen + head.length() + tail.length();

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

  uint8_t wavHeader[44];
  writeWavHeader(wavHeader, pcmLen);

  if (!writeAll(wifiClient, wavHeader, 44) ||
      !writeAll(wifiClient, pcm, pcmLen) ||
      !writeAll(
        wifiClient,
        (const uint8_t *)tail.c_str(),
        tail.length()
      )) {
    Serial.println("Failed to upload audio!");
    wifiClient.stop();
    lastError = ERR_WIFI;
    return false;
  }

  Serial.printf("Audio bytes sent: %lu\n", (unsigned long)pcmLen);

  // Wait for HTTP response
  Serial.println("Waiting for AI response...");

  String statusLine = readHttpLine(wifiClient, 60000);

  Serial.print("HTTP Status: ");
  Serial.println(statusLine);

  if (statusLine.length() == 0) {
    wifiClient.stop();
    lastError = ERR_SERVER;
    return false;
  }

  int contentLength = -1;

  unsigned long headerStart = millis();

  while (millis() - headerStart < 30000) {
    String line = readHttpLine(wifiClient, 10000);

    if (line.length() == 0) break;

    String lower = line;
    lower.toLowerCase();

    if (lower.startsWith("content-length:")) {
      contentLength = lower.substring(15).toInt();
    }
  }

  String body;
  body.reserve(contentLength > 0 ? contentLength : 1024);

  unsigned long responseStart = millis();

  while (millis() - responseStart < 60000) {
    while (wifiClient.available()) {
      body += (char)wifiClient.read();
    }

    if (contentLength >= 0 &&
        body.length() >= (unsigned int)contentLength) {
      break;
    }

    if (!wifiClient.connected() && !wifiClient.available()) {
      break;
    }

    delay(5);
  }

  wifiClient.stop();

  Serial.println("Backend response:");
  Serial.println(body);

  if (statusLine.indexOf("200") < 0) {
    Serial.println("Backend returned an error!");
    lastError = ERR_SERVER;
    return false;
  }

  if (contentLength >= 0 &&
      body.length() != (unsigned int)contentLength) {
    Serial.println("Incomplete HTTP response body!");
    lastError = ERR_SERVER;
    return false;
  }

  bodyOut = body;
  return true;
}

// ================= RECORD AUDIO THEN UPLOAD =================

// Records audio into RAM first.
// Uploads ONLY the actual recorded bytes.
// No fixed-length silence padding is sent.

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
    Serial.println("Wi-Fi disconnected!");

    if (!connectWiFi()) {
      lastError = ERR_WIFI;
      return false;
    }
  }

  // Allocate audio buffer.
  // A six-second recording at 16 kHz / 16-bit needs 192,000 bytes.
  uint8_t *audioBuffer = (uint8_t *)heap_caps_malloc(
    totalAudioBytes,
    MALLOC_CAP_8BIT
  );

  if (!audioBuffer) {
    Serial.println("Not enough RAM for audio recording!");
    Serial.printf(
      "Requested: %lu bytes | Free heap: %lu bytes\n",
      (unsigned long)totalAudioBytes,
      (unsigned long)ESP.getFreeHeap()
    );

    lastError = ERR_MEMORY;
    return false;
  }

  Serial.printf(
    "Audio buffer allocated: %lu bytes\n",
    (unsigned long)totalAudioBytes
  );

  setLeds(false, true, false);

  Serial.println();
  Serial.println("Recording... SPEAK NOW");
  lcdShow("Listening...", "Speak now");

  uint32_t recordedBytes = 0;

  long peak = 0;
  unsigned long lastVoiceMs = 0;

  bool heardVoice = false;
  bool buttonReleased = false;

  unsigned long recordingStart = millis();

  uint8_t pcmBuffer[2048];

  while (recordedBytes < totalAudioBytes) {
    size_t wantedSamples = 1024;

    if (recordedBytes + wantedSamples * 2 > totalAudioBytes) {
      wantedSamples =
          (totalAudioBytes - recordedBytes) / 2;
    }

    long chunkPeak = 0;

    size_t pcmBytes = readMicChunk(
      pcmBuffer,
      wantedSamples,
      &chunkPeak
    );

    if (pcmBytes == 0) {
      Serial.println("Microphone returned zero bytes!");
      free(audioBuffer);
      lastError = ERR_MIC;
      return false;
    }

    if (chunkPeak > peak) {
      peak = chunkPeak;
    }

    if (chunkPeak >= VOICE_LEVEL) {
      heardVoice = true;
      lastVoiceMs = millis();
    }

    // Store actual microphone audio in RAM.
    memcpy(
      audioBuffer + recordedBytes,
      pcmBuffer,
      pcmBytes
    );

    recordedBytes += pcmBytes;

    // Detect release of the original button press.
    if (!buttonReleased && digitalRead(PIN_BUTTON) == HIGH) {
      buttonReleased = true;
    }

    // Stop when the user presses the button again.
    bool buttonStop =
        buttonReleased && digitalRead(PIN_BUTTON) == LOW;

    // Stop after the configured silence duration.
    bool silenceReached =
        heardVoice &&
        (millis() - lastVoiceMs >= silenceMs);

    // Wake recording can stop early if no voice was detected.
    bool noVoiceTimeout =
        !heardVoice &&
        noVoiceGiveUpMs > 0 &&
        (millis() - recordingStart >= noVoiceGiveUpMs);

    if (buttonStop || silenceReached || noVoiceTimeout) {
      if (buttonStop) {
        Serial.println("Button pressed -> stop recording.");
      } else if (silenceReached) {
        Serial.println("Silence detected -> stop recording.");
      } else {
        Serial.println("No voice detected -> stop recording.");
      }

      break;
    }
  }

  unsigned long elapsed = millis() - recordingStart;

  Serial.println("Recording complete!");

  Serial.printf(
    "Recording time: %lu ms\n",
    elapsed
  );

  Serial.printf(
    "Peak level: %ld\n",
    peak
  );

  Serial.printf(
    "Actual audio bytes: %lu\n",
    (unsigned long)recordedBytes
  );

  // Reject empty or quiet recordings.
  if (requireVoice && !heardVoice) {
    Serial.println("Recording too quiet!");

    free(audioBuffer);
    lastError = ERR_NO_VOICE;
    return false;
  }

  if (recordedBytes < 800) {
    Serial.println("Audio recording is too short!");

    free(audioBuffer);
    lastError = ERR_NO_VOICE;
    return false;
  }

  // Upload only the actual recorded audio.
  // WAV header and Content-Length are generated using recordedBytes.
  lcdShow("Thinking...", "Wait for it!");
  setLeds(false, true, false);

  Serial.println("Uploading actual recorded audio...");

  bool success = sendWavBytes(
    endpoint,
    audioBuffer,
    recordedBytes,
    bodyOut
  );

  // Release RAM after upload.
  free(audioBuffer);

  if (!success) {
    return false;
  }

  return true;
}

// ================= QUESTION / VOICE FLOW =================

bool streamVoiceToServer(String &answerOut) {
  lcdShow("Listening...", "Speak now");

  String body;

  if (!uploadAudio(
        "/voice",
        DATA_BYTES,
        QUESTION_SILENCE_MS,
        true,
        0,
        body
      )) {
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

bool extractJsonBool(const String &json, const char *key) {
  String needle = String("\"") + key + "\"";

  int k = json.indexOf(needle);
  if (k < 0) return false;

  int colon = json.indexOf(':', k);
  if (colon < 0) return false;

  int t = json.indexOf("true", colon);
  int f = json.indexOf("false", colon);

  if (t < 0 && f < 0) return false;

  return (t >= 0 && (f < 0 || t < f));
}

// Record a wake clip first, then send it to Gemini.
bool sendWakeClip(
    String &bodyOut,
    const uint8_t *prefix = nullptr,
    size_t prefixLen = 0
) {
  if (!microphoneReady) {
    lastError = ERR_MIC;
    return false;
  }

  uint8_t *clip = (uint8_t *)malloc(WAKE_BYTES);

  if (!clip) {
    Serial.println("[wake] Out of memory for wake clip!");
    lastError = ERR_MEMORY;
    return false;
  }

  uint32_t used = 0;

  long peak = 0;
  unsigned long lastVoiceMs = millis();

  bool heardVoice = false;

  unsigned long start = millis();

  // Include the samples that triggered detection.
  if (prefix && prefixLen && prefixLen <= WAKE_BYTES) {
    memcpy(clip, prefix, prefixLen);
    used = prefixLen;
    heardVoice = true;
  }

  Serial.println("[wake] Recording wake clip...");

  setLeds(false, true, false);

  while (used < WAKE_BYTES) {
    size_t wantedSamples = 1024;

    if (used + wantedSamples * 2 > WAKE_BYTES) {
      wantedSamples = (WAKE_BYTES - used) / 2;
    }

    uint8_t pcm[2048];

    long chunkPeak = 0;

    size_t pcmBytes = readMicChunk(
      pcm,
      wantedSamples,
      &chunkPeak
    );

    if (pcmBytes == 0) break;

    if (chunkPeak > peak) {
      peak = chunkPeak;
    }

    if (chunkPeak >= VOICE_LEVEL) {
      heardVoice = true;
      lastVoiceMs = millis();
    }

    memcpy(clip + used, pcm, pcmBytes);
    used += pcmBytes;

    if (heardVoice &&
        millis() - lastVoiceMs >= WAKE_SILENCE_MS) {
      Serial.println("[wake] Silence detected -> clip complete.");
      break;
    }
  }

  Serial.printf(
    "[wake] Clip: %lu bytes, peak=%ld, time=%lu ms\n",
    (unsigned long)used,
    peak,
    (unsigned long)(millis() - start)
  );

  if (!heardVoice || used < 800) {
    Serial.println("[wake] No voice in clip!");

    free(clip);
    setLeds(false, false, false);

    return false;
  }

  lcdShow("Checking Cubi...", "Please wait");

  bool success = sendWavBytes(
    "/wake",
    clip,
    used,
    bodyOut
  );

  free(clip);

  return success;
}

// A clap is a very short, very loud impulse. Speech ("Cubi") is a
// sustained sound that lasts a few hundred milliseconds.
//
// To stop claps from waking the AI, we require the loudness to be
// continuous for at least VOICE_SUSTAIN_MS (250 ms) before we even ask
// Gemini. One chunk is 32 ms of audio, so that is about 8 loud chunks in a
// row, spread over real time.
const unsigned long VOICE_SUSTAIN_MS = 250;

// Very loud, very sharp peaks are usually claps/pops. If a chunk is louder
// than this and is NOT followed by sustained sound, we ignore it.
const long CLAP_PEAK_LEVEL = 20000;

// Continuously checks for speech and sends a short clip to Gemini.
bool checkWakeWord() {
  static unsigned long lastWakeAttempt = 0;
  static unsigned long lastSoundCheck = 0;

  // When the current loud run started.
  static unsigned long loudRunStart = 0;
  static bool loudRunActive = false;

  // Preserve the beginning of the spoken wake word (up to 500 ms = 16 KB).
  static uint8_t prefixBuffer[16384];
  static size_t prefixLength = 0;

  if (wakePaused) return false;

  unsigned long now = millis();

  // Read at most once every 32 ms: that matches the 512-sample chunk
  // (512 / 16000 = 32 ms), so the mic buffer never gets behind real time.
  if (now - lastSoundCheck < 32) {
    return false;
  }

  lastSoundCheck = now;

  static uint8_t peekBuf[1024];

  long peak = 0;

  size_t n = readMicChunk(
    peekBuf,
    512,
    &peak
  );

  if (n == 0) return false;

  bool isLoud = (peak >= WAKE_LEVEL);

  // Count how long the loud sound has lasted.
  if (isLoud) {
    if (!loudRunActive) {
      loudRunActive = true;
      loudRunStart = now;
      prefixLength = 0;
    }
  } else {
    // Quiet chunk = the loud run ended. Reset everything.
    loudRunActive = false;
    prefixLength = 0;
    return false;
  }

  // Keep the beginning of the loud run (up to the buffer size).
  if (prefixLength + n <= sizeof(prefixBuffer)) {
    memcpy(prefixBuffer + prefixLength, peekBuf, n);
    prefixLength += n;
  }

  unsigned long loudFor = now - loudRunStart;

  // A clap is loud for only ~10-30 ms. Speech lasts longer.
  if (loudFor < VOICE_SUSTAIN_MS) {
    return false;
  }

  // Prevent repeated wake checks during cooldown.
  if (now - lastWakeAttempt < WAKE_COOLDOWN_MS) {
    return false;
  }

  // If the loud run started with a very sharp clap-level peak and the
  // whole run is still very short, treat it as noise.
  if (peak >= CLAP_PEAK_LEVEL && loudFor < VOICE_SUSTAIN_MS + 120) {
    Serial.println("[wake] sharp sound (clap?) ignored");
    loudRunActive = false;
    prefixLength = 0;
    return false;
  }

  lastWakeAttempt = now;
  loudRunActive = false;

  Serial.println("[wake] Sustained speech detected. Checking with Gemini...");

  wakePaused = true;

  String body;

  bool sent = sendWakeClip(
    body,
    prefixBuffer,
    prefixLength
  );

  bool woke = sent && extractJsonBool(body, "wake");

  Serial.printf(
    "[wake] Result: %s\n",
    woke ? "YES" : "NO"
  );

  prefixLength = 0;
  wakePaused = false;

  if (!woke) {
    setLeds(false, false, false);
    lcdShow("CubiAI ready", "Say Cubi!");
  }

  return woke;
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

    case ERR_MEMORY:
      lcdShow("RAM not enough", "Audio buffer");
      break;

    default:
      lcdShow("Error", "Try again");
      break;
  }
}

// ================= WIFI WATCHDOG =================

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

// ================= IDLE SCREEN =================

void showIdle() {
  setLeds(false, false, false);

  lcdShow("CubiAI ready", "Say Cubi!");

  Serial.println();
  Serial.println("Ready. Say 'Cubi' or press the button.");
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

  // LCD initialization
  Wire.begin(LCD_SDA, LCD_SCL);

  lcd.init();
  lcd.backlight();

  lcdShow("CubiAI", "Starting...");

  Serial.println("LCD ready");

  // Wi-Fi initialization
  lcdShow("Wi-Fi", "Connecting...");

  bool wifiReady = connectWiFi();

  // Microphone initialization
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
  Serial.println("Say 'Cubi' OR press the button.");
}

// ================= MAIN LOOP =================

void loop() {
  if (!microphoneReady) {
    delay(100);
    return;
  }

  checkWiFi();

  // ============================================
  // PATH 1: BUTTON ACTIVATION
  // ============================================

  if (digitalRead(PIN_BUTTON) == LOW) {
    delay(50);

    if (digitalRead(PIN_BUTTON) == LOW) {
      Serial.println();
      Serial.println("Button pressed!");

      String answer;

      if (streamVoiceToServer(answer)) {
        setLeds(false, false, true);

        // Shows the answer and holds it for ANSWER_HOLD_MS.
        displayAnswer(answer);
      } else {
        setLeds(true, false, false);

        showError();

        delay(2000);
      }

      setLeds(false, false, false);

      // Wait for button release.
      while (digitalRead(PIN_BUTTON) == LOW) {
        delay(20);
      }

      showIdle();
    }

    delay(20);
    return;
  }

  // ============================================
  // PATH 2: WAKE WORD "CUBI"
  // ============================================

  if (checkWakeWord()) {
    Serial.println();
    Serial.println("Wake word 'Cubi' recognized!");

    // Confirm wake word to the user.
    setLeds(false, false, true);

    lcdShow("Cubi detected!", "Get ready...");

    // Give the user time to hear/see the signal.
    delay(1000);

    // Start recording the question AFTER the signal.
    String answer;

    if (streamVoiceToServer(answer)) {
      setLeds(false, false, true);

      // Shows the answer and holds it for ANSWER_HOLD_MS.
      displayAnswer(answer);
    } else {
      setLeds(true, false, false);

      showError();

      delay(2000);
    }

    showIdle();
  }

  delay(20);
}
