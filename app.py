"""
CubiAI - Python backend.

Stage 1: Flask app with /health.
Stage 2: Gemini connection with a /test-gemini endpoint.
Stage 3: /voice endpoint that accepts a WAV recording and returns Gemini's answer.

Run with:  python app.py
"""

import io
import os
import wave

from dotenv import load_dotenv
from flask import Flask, jsonify, request
from google import genai
from google.genai import types

# Read variables from the .env file into the system environment.
load_dotenv()

GEMINI_API_KEY = os.getenv("GEMINI_API_KEY")
# Model order: fastest working model first. Measured on this network:
#   gemini-3.5-flash-lite  ~1.2 s
#   gemini-3.1-flash-lite  ~3-14 s (first call slow)
#   gemini-3.8-flash       often overloaded (503), avoided
# The list is de-duplicated so the same model is never tried twice.
_env_model = os.getenv("GEMINI_MODEL", "gemini-3.5-flash-lite")
MODEL_CHAIN = []
for _m in (_env_model, "gemini-3.5-flash-lite", "gemini-3.1-flash-lite"):
    if _m and _m not in MODEL_CHAIN:
        MODEL_CHAIN.append(_m)
GEMINI_MODEL = MODEL_CHAIN[0]

# Create the Gemini client once at startup (if we have a key).
client = None
gemini_error = None
if GEMINI_API_KEY and GEMINI_API_KEY != "your_api_key_here":
    try:
        client = genai.Client(api_key=GEMINI_API_KEY)
    except Exception as exc:  # noqa: BLE001
        gemini_error = str(exc)
else:
    gemini_error = "GEMINI_API_KEY is missing or still the placeholder in .env"

app = Flask(__name__)

# Reject uploads larger than 10 MB (about 1 minute of 16 kHz 16-bit mono audio).
app.config["MAX_CONTENT_LENGTH"] = 10 * 1024 * 1024

SYSTEM_INSTRUCTION = (
    "You are CubiAI, a friendly voice assistant running on an ESP32 whose "
    "answers are shown on a small 16x2 LCD. Keep every answer very short "
    "(one or two sentences, under 120 characters)."
)

AUDIO_PROMPT = (
    "This is a recording from a microphone. First work out what the person said, "
    "then answer their request. Reply with the answer only: no preamble, no "
    "'you said', no quotes. If the audio has no understandable speech, reply "
    "exactly: Sorry, I did not catch that."
)

WAKE_PROMPT = (
    "Listen to this recording. Did the speaker say the wake word 'Cubi' "
    "(it may sound like 'Cubee', 'Cuby', 'Kubi' or 'Cobi')? "
    "Answer with ONLY ONE WORD, either YES or NO, and nothing else."
)




def wav_info(audio_bytes):
    """Read basic details from WAV bytes. Returns a dict or None if not valid WAV."""
    try:
        with wave.open(io.BytesIO(audio_bytes), "rb") as wf:
            return {
                "channels": wf.getnchannels(),
                "sample_width": wf.getsampwidth(),
                "sample_rate": wf.getframerate(),
                "frames": wf.getnframes(),
                "duration_s": round(wf.getnframes() / wf.getframerate(), 2),
            }
    except Exception:  # noqa: BLE001
        return None


def ask_gemini(parts):
    """Send content to Gemini, trying each model in the chain until one works.

    Returns (text, model_used) or raises the last error.

    Each attempt is fast-fail: no long internal retry loop (the SDK normally
    retries 3 times with backoff, which can hang for a long time when a model
    is overloaded). If a model is busy we want to move to the next one NOW.
    """
    last_error = None
    for model in MODEL_CHAIN:
        try:
            response = client.models.generate_content(
                model=model,
                contents=parts,
                config=types.GenerateContentConfig(
                    system_instruction=SYSTEM_INSTRUCTION,
                    automatic_continuation=False,
                    # Fail fast so a busy model does not stall the request.
                    http_options=types.HttpOptions(
                        timeout=30000,  # 30 s max per model attempt
                        retry_options=types.HttpRetryOptions(attempts=1),
                    ),
                ),
            )
            return response.text, model
        except Exception as exc:  # noqa: BLE001
            last_error = exc
            print(f"[gemini] {model} failed: {str(exc)[:150]}")
    raise last_error


@app.route("/health", methods=["GET"])
def health():
    """Simple check: if this returns JSON with status ok, the backend is alive."""
    return jsonify(
        {
            "status": "ok",
            "service": "CubiAI backend",
            "model": GEMINI_MODEL,
            "models_fallback": MODEL_CHAIN[1:],
            "gemini_configured": client is not None,
        }
    )


@app.route("/voice", methods=["POST"])
def voice():
    """Accept a WAV upload from the ESP32 and return Gemini's spoken-command answer.

    How the ESP32 calls it (multipart/form-data):
        POST /voice  field name: audio  filename: audio.wav
    """
    if client is None:
        return jsonify({"status": "error", "message": gemini_error}), 500

    if "audio" not in request.files:
        return (
            jsonify(
                {
                    "status": "error",
                    "message": "No file field named 'audio' in the request.",
                }
            ),
            400,
        )

    audio_bytes = request.files["audio"].read()
    if not audio_bytes:
        return jsonify({"status": "error", "message": "Audio file is empty."}), 400

    info = wav_info(audio_bytes)
    if info is None:
        return (
            jsonify(
                {
                    "status": "error",
                    "message": "Audio is not a valid WAV file. Send 16-bit PCM WAV.",
                }
            ),
            400,
        )

    # Too short = the button was probably tapped by accident.
    if info["duration_s"] < 0.4:
        return (
            jsonify(
                {
                    "status": "error",
                    "message": "Recording too short, please speak longer.",
                    "audio": info,
                }
            ),
            400,
        )

    try:
        audio_part = types.Part.from_bytes(data=audio_bytes, mime_type="audio/wav")
        text, model = ask_gemini([audio_part, AUDIO_PROMPT])
        text = (text or "").strip()
        if not text:
            text = "Sorry, I did not catch that."
        return jsonify(
            {
                "status": "ok",
                "response": text,
                "model_used": model,
                "audio": info,
            }
        )
    except Exception as exc:  # noqa: BLE001
        return jsonify({"status": "error", "message": str(exc)}), 500


@app.route("/wake", methods=["POST"])
def wake():
    """Listen to a short clip and answer YES if the wake word 'Cubi' was spoken.

    Same upload format as /voice (multipart/form-data, field 'audio').
    Returns: {"status": "ok", "wake": true/false}
    """
    if client is None:
        return jsonify({"status": "error", "message": gemini_error}), 500

    if "audio" not in request.files:
        return jsonify({"status": "error", "message": "No audio field."}), 400

    audio_bytes = request.files["audio"].read()
    if not audio_bytes:
        return jsonify({"status": "error", "message": "Empty audio."}), 400

    info = wav_info(audio_bytes)
    if info is None or info["duration_s"] < 0.2:
        return jsonify({"status": "error", "message": "Invalid or too-short WAV."}), 400

    try:
        audio_part = types.Part.from_bytes(data=audio_bytes, mime_type="audio/wav")
        text, model = ask_gemini([audio_part, WAKE_PROMPT])
        text = (text or "").strip().upper()
        heard = text.startswith("YES") or text == "Y"
        print(f"[wake] model={model} raw={text!r} -> {heard}")
        return jsonify({"status": "ok", "wake": heard, "raw": text, "model_used": model})
    except Exception as exc:  # noqa: BLE001
        return jsonify({"status": "error", "message": str(exc)}), 500


@app.route("/test-gemini", methods=["GET"])
def test_gemini():
    """Ask Gemini a fixed question to prove the API key and connection work."""
    if client is None:
        return jsonify({"status": "error", "message": gemini_error}), 500

    try:
        text, model = ask_gemini(
            "Reply with one short sentence saying you are ready to help."
        )
        return jsonify({"status": "ok", "model_used": model, "response": text})
    except Exception as exc:  # noqa: BLE001
        return jsonify({"status": "error", "message": str(exc)}), 500


def warm_up():
    """Send a tiny request at startup so the first real request is fast.

    The first Gemini call after starting the process is noticeably slower
    (connection + model warm-up). Doing it now costs nothing and saves a
    couple of seconds on the user's first question.
    """
    if client is None:
        return
    try:
        client.models.generate_content(
            model=MODEL_CHAIN[0],
            contents="ok",
            config=types.GenerateContentConfig(
                automatic_continuation=False,
                http_options=types.HttpOptions(
                    timeout=15000,
                    retry_options=types.HttpRetryOptions(attempts=1),
                ),
            ),
        )
        print(f"[warm-up] {MODEL_CHAIN[0]} ready")
    except Exception as exc:  # noqa: BLE001
        print(f"[warm-up] skipped: {str(exc)[:100]}")


if __name__ == "__main__":
    warm_up()
    # host="0.0.0.0" makes the server reachable from your ESP32 on the local Wi-Fi,
    # not just from this PC. port 5000 is Flask's default.
    app.run(host="0.0.0.0", port=5000, debug=True)
