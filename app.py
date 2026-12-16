
"""
CubiAI - Flask Backend

Endpoints:
    GET  /health
    GET  /test-gemini
    POST /wake
    POST /voice

Run:
    python app.py
"""

import io
import os
import re
import wave

from dotenv import load_dotenv
from flask import Flask, jsonify, request
from google import genai
from google.genai import types


# ==================================================
# 1. CONFIGURATION
# ==================================================

load_dotenv()

GEMINI_API_KEY = os.getenv("GEMINI_API_KEY", "").strip()

PRIMARY_MODEL = os.getenv(
    "GEMINI_MODEL",
    "gemini-3.1-flash-lite"
).strip()

MODEL_CHAIN = []

for model_name in (
    PRIMARY_MODEL,
    "gemini-3.1-flash-lite",
    "gemini-3.5-flash-lite"
):
    if model_name and model_name not in MODEL_CHAIN:
        MODEL_CHAIN.append(model_name)

# Timeout per model attempt
WAKE_TIMEOUT_MS = 25000
VOICE_TIMEOUT_MS = 25000
TEXT_TIMEOUT_MS = 20000

client = None
gemini_error = None

if not GEMINI_API_KEY or GEMINI_API_KEY == "your_api_key_here":

    gemini_error = (
        "GEMINI_API_KEY is missing or still the placeholder in .env"
    )

else:

    try:
        client = genai.Client(api_key=GEMINI_API_KEY)

    except Exception as exc:
        gemini_error = str(exc)


app = Flask(__name__)

app.config["MAX_CONTENT_LENGTH"] = 10 * 1024 * 1024


# ==================================================
# 2. AI INSTRUCTIONS
# ==================================================

SYSTEM_INSTRUCTION = (
    "You are CubiAI, a friendly voice assistant running on an ESP32. "
    "Your answers are displayed on a small 16x2 LCD. "
    "Answer directly using simple language. "
    "Keep answers to one short sentence and preferably under 120 characters."
)

AUDIO_PROMPT = (
    "Listen to the attached audio recording. "
    "Understand the spoken request and answer it directly. "
    "Do not repeat the question or add a preamble. "
    "If there is no understandable speech, reply exactly: "
    "Sorry, I did not catch that."
)

# Wake word check: ask Gemini to TRANSCRIBE the audio (word for word), then
# check in Python whether the wake word appears in the transcript.
#
# Why not ask "YES/NO directly"? Testing showed the small model sometimes
# answers YES to silence/noise. Transcription is much more reliable:
#   silence/noise/tone -> "(no speech)"
#   the word "Cubi"   -> "Cubi"
WAKE_PROMPT = (
    "Transcribe exactly the speech in this audio recording, word for word. "
    "If there is no clear human speech (for example only silence, noise, "
    "a clap, a knock, a tone, or music), reply exactly: (no speech). "
    "Do not answer questions, do not explain, only give the transcription."
)

# Letters that count as "Cubi" after normalising (case, punctuation, -y endings).
# Accepted: cubi, cubee, cuby, kubi, koby, cobi, kobi ...
WAKE_WORDS = {
    "cubi", "cubee", "cuby", "cubie", "kubi", "kubee", "kuby",
    "cobi", "coby", "kobi", "koby",
}


def transcript_has_wake_word(transcript):
    """True only if the transcript contains the wake word as a word.

    Examples:
        "Cubi"                -> True
        "Cubi, what time is it?" -> True
        "Kubi"                -> True
        "(no speech)"         -> False
        "hello there"         -> False
        "tiny"                -> False  (contains 'i' etc. but not a wake word)
    """
    if not transcript:
        return False

    text = transcript.lower()
    if "(no speech)" in text:
        return False

    # Split into words (letters/digits only), so punctuation and spaces
    # do not hide or create a match.
    words = re.findall(r"[a-z]+", text)
    return any(w in WAKE_WORDS for w in words)


# ==================================================
# 3. WAV VALIDATION
# ==================================================

def wav_info(audio_bytes):
    """
    Validate and return WAV information.

    Expected format:
        Mono
        16-bit PCM
        16000 Hz
    """

    try:

        with wave.open(io.BytesIO(audio_bytes), "rb") as wav_file:

            sample_rate = wav_file.getframerate()
            frames = wav_file.getnframes()

            if sample_rate <= 0:
                return None

            info = {
                "channels": wav_file.getnchannels(),
                "sample_width": wav_file.getsampwidth(),
                "sample_rate": sample_rate,
                "frames": frames,
                "duration_s": round(
                    frames / sample_rate,
                    2
                ),
                "compression": wav_file.getcomptype()
            }

        if (
            info["channels"] != 1
            or info["sample_width"] != 2
            or info["sample_rate"] != 16000
            or info["compression"] != "NONE"
            or info["duration_s"] <= 0
        ):
            return None

        return info

    except (
        wave.Error,
        EOFError,
        OSError,
        ZeroDivisionError
    ):
        return None


def read_audio_upload():

    if "audio" not in request.files:

        return None, None, (
            "Missing multipart file field 'audio'.",
            400
        )

    audio_bytes = request.files["audio"].read()

    if not audio_bytes:

        return None, None, (
            "The uploaded audio file is empty.",
            400
        )

    info = wav_info(audio_bytes)

    if info is None:

        return None, None, (
            "Invalid WAV. Expected mono, 16-bit PCM, 16000 Hz audio.",
            400
        )

    return audio_bytes, info, None


# ==================================================
# 4. GEMINI REQUEST FUNCTION
# ==================================================

def ask_gemini(contents, models=None, timeout_ms=VOICE_TIMEOUT_MS):
    """
    Send content to Gemini.

    Attempts the configured models in order.
    Uses one request attempt per model.
    """

    if client is None:

        raise RuntimeError(
            gemini_error or "Gemini client is unavailable."
        )

    models_to_try = models or MODEL_CHAIN

    last_error = None

    for model_name in models_to_try:

        try:

            print(
                f"[gemini] Trying {model_name} "
                f"(timeout={timeout_ms} ms)..."
            )

            response = client.models.generate_content(

                model=model_name,

                contents=contents,

                config=types.GenerateContentConfig(

                    system_instruction=SYSTEM_INSTRUCTION,

                    automatic_continuation=False,

                    http_options=types.HttpOptions(

                        timeout=timeout_ms,

                        retry_options=types.HttpRetryOptions(
                            attempts=1
                        )
                    )
                )
            )

            answer = (response.text or "").strip()

            if not answer:

                raise RuntimeError(
                    f"{model_name} returned an empty response."
                )

            print(
                f"[gemini] Success: {model_name}"
            )

            return answer, model_name

        except Exception as exc:

            last_error = exc

            print(
                f"[gemini] {model_name} failed: "
                f"{type(exc).__name__}: {str(exc)[:250]}"
            )

    raise RuntimeError(
        "All Gemini models failed. "
        f"Last error: {type(last_error).__name__}: {last_error}"
    )


def make_audio_part(audio_bytes):

    return types.Part.from_bytes(
        data=audio_bytes,
        mime_type="audio/wav"
    )


# ==================================================
# 5. HEALTH CHECK
# ==================================================

@app.route("/health", methods=["GET"])
def health():

    return jsonify({

        "status": "ok",

        "service": "CubiAI backend",

        "primary_model": PRIMARY_MODEL,

        "fallback_models": [
            name for name in MODEL_CHAIN
            if name != PRIMARY_MODEL
        ],

        "gemini_configured": client is not None,

        "audio_format": "mono, 16-bit PCM, 16000 Hz WAV",

        "wake_timeout_ms": WAKE_TIMEOUT_MS,

        "voice_timeout_ms": VOICE_TIMEOUT_MS

    })


@app.errorhandler(413)
def request_too_large(_error):

    return jsonify({

        "status": "error",

        "message": (
            "Audio upload is larger than the 10 MB server limit."
        )

    }), 413


# ==================================================
# 6. WAKE WORD DETECTION
# ==================================================

@app.route("/wake", methods=["POST"])
def wake():

    if client is None:

        return jsonify({

            "status": "error",

            "message": (
                gemini_error or "Gemini is not configured."
            )

        }), 503

    audio_bytes, info, error = read_audio_upload()

    if error:

        message, status_code = error

        return jsonify({

            "status": "error",

            "message": message

        }), status_code

    if info["duration_s"] < 0.25:

        return jsonify({

            "status": "error",

            "message": "Wake recording is too short.",

            "audio": info

        }), 400

    print(
        f"[wake] WAV={info}, bytes={len(audio_bytes)}"
    )

    try:

        audio_part = make_audio_part(audio_bytes)

        # Ask Gemini to transcribe the clip word for word.
        answer, model_name = ask_gemini(

            [audio_part, WAKE_PROMPT],

            models=MODEL_CHAIN,

            timeout_ms=WAKE_TIMEOUT_MS
        )

        # Check in Python whether the transcript contains the wake word.
        detected = transcript_has_wake_word(answer)

        print(

            f"[wake] model={model_name}, "
            f"transcript={answer!r}, "
            f"wake_detected={detected}"

        )

        return jsonify({

            "status": "ok",

            "wake": detected,

            "raw": answer,

            "model_used": model_name

        })

    except Exception as exc:

        print(
            f"[wake] ERROR: {type(exc).__name__}: {str(exc)[:300]}"
        )

        return jsonify({

            "status": "error",

            "message": (
                "Gemini could not process the wake audio."
            ),

            "detail": str(exc)[:300]

        }), 502


# ==================================================
# 7. VOICE COMMAND PROCESSING
# ==================================================

@app.route("/voice", methods=["POST"])
def voice():

    if client is None:

        return jsonify({

            "status": "error",

            "message": (
                gemini_error or "Gemini is not configured."
            )

        }), 503

    audio_bytes, info, error = read_audio_upload()

    if error:

        message, status_code = error

        return jsonify({

            "status": "error",

            "message": message

        }), status_code

    if info["duration_s"] < 0.4:

        return jsonify({

            "status": "error",

            "message": "Recording is too short.",

            "audio": info

        }), 400

    print(
        f"[voice] WAV={info}, bytes={len(audio_bytes)}"
    )

    try:

        audio_part = make_audio_part(audio_bytes)

        answer, model_name = ask_gemini(

            [audio_part, AUDIO_PROMPT],

            models=MODEL_CHAIN,

            timeout_ms=VOICE_TIMEOUT_MS
        )

        answer = " ".join(answer.split())

        if not answer:

            answer = "Sorry, I did not catch that."

        print(

            f"[voice] model={model_name}, "
            f"response={answer!r}"

        )

        return jsonify({

            "status": "ok",

            "response": answer,

            "model_used": model_name,

            "audio": info

        })

    except Exception as exc:

        print(
            f"[voice] ERROR: {type(exc).__name__}: {str(exc)[:300]}"
        )

        return jsonify({

            "status": "error",

            "message": (
                "Gemini could not process the voice recording."
            ),

            "detail": str(exc)[:300]

        }), 502


# ==================================================
# 8. TEST GEMINI CONNECTION
# ==================================================

@app.route("/test-gemini", methods=["GET"])
def test_gemini():

    if client is None:

        return jsonify({

            "status": "error",

            "message": (
                gemini_error or "Gemini is not configured."
            )

        }), 503

    try:

        answer, model_name = ask_gemini(

            "Reply with one short sentence saying you are ready to help.",

            models=[PRIMARY_MODEL],

            timeout_ms=TEXT_TIMEOUT_MS
        )

        return jsonify({

            "status": "ok",

            "model_used": model_name,

            "response": answer

        })

    except Exception as exc:

        return jsonify({

            "status": "error",

            "message": str(exc)[:300]

        }), 502


# ==================================================
# 9. START FLASK SERVER
# ==================================================

if __name__ == "__main__":

    print("------------------------------------")
    print("       CubiAI Flask Backend")
    print("------------------------------------")

    print(
        f"Primary model: {PRIMARY_MODEL}"
    )

    print(
        f"Fallback models: {MODEL_CHAIN[1:]}"
    )

    print("Wake word: Cubi")

    print(
        f"Wake timeout: {WAKE_TIMEOUT_MS} ms"
    )

    print(
        f"Voice timeout: {VOICE_TIMEOUT_MS} ms"
    )

    print("Server: http://0.0.0.0:5000")

    print("------------------------------------")

    app.run(

        host="0.0.0.0",

        port=5000,

        debug=False,

        use_reloader=False,

        threaded=True

    )
