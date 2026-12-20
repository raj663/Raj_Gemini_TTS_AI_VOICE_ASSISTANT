import asyncio
import io
import json
import os
import subprocess
import tempfile
import wave
import numpy as np
import websockets
from google import genai

GEMINI_API_KEY = os.environ.get("GEMINI_API_KEY", "")
TTS_VOICE = os.environ.get("TTS_VOICE", "hi-IN-SwaraNeural")
HOST = os.environ.get("HOST", "0.0.0.0")
PORT = int(os.environ.get("PORT", "8765"))
SAMPLE_RATE = 24000

if not GEMINI_API_KEY:
    raise RuntimeError("GEMINI_API_KEY environment variable is required.")

client = genai.Client(api_key=GEMINI_API_KEY)


async def text_to_pcm_24k(text: str) -> bytes:
    with tempfile.NamedTemporaryFile(suffix=".mp3", delete=False) as mp3_f:
        mp3_path = mp3_f.name
    try:
        proc = await asyncio.create_subprocess_exec(
            "edge-tts",
            "--voice",
            TTS_VOICE,
            "--text",
            text,
            "--write-media",
            mp3_path,
            stdout=asyncio.subprocess.DEVNULL,
            stderr=asyncio.subprocess.PIPE,
        )
        _, err = await proc.communicate()
        if proc.returncode != 0:
            raise RuntimeError(f"edge-tts failed: {err.decode(errors='ignore')}")

        pcm = subprocess.check_output(
            [
                "ffmpeg",
                "-y",
                "-i",
                mp3_path,
                "-f",
                "s16le",
                "-ac",
                "1",
                "-ar",
                str(SAMPLE_RATE),
                "-",
            ],
            stderr=subprocess.DEVNULL,
        )
        return pcm
    finally:
        if os.path.exists(mp3_path):
            os.remove(mp3_path)


async def handle_esp(ws):
    print("[ESP32] Connected")
    await ws.send(json.dumps({"led": "OFF", "mode": "LISTENING", "mic": "UNMUTE"}))

    buf = bytearray()
    speech_on = False
    silence = 0

    try:
        async for msg in ws:
            if not isinstance(msg, bytes):
                continue

            samples = np.frombuffer(msg, dtype=np.int16)
            rms = float(np.sqrt(np.mean(samples.astype(np.float32) ** 2))) if len(samples) else 0.0

            if rms > 380:
                speech_on = True
                silence = 0
                buf.extend(msg)
            elif speech_on:
                buf.extend(msg)
                silence += 1

            if speech_on and (silence >= 50 or len(buf) >= SAMPLE_RATE * 2 * 7):
                pcm_in = bytes(buf)
                buf.clear()
                speech_on = False
                silence = 0

                await ws.send(json.dumps({"mic": "MUTE", "mode": "SPEAKING", "led": "ON"}))

                wav_io = io.BytesIO()
                with wave.open(wav_io, "wb") as wf:
                    wf.setnchannels(1)
                    wf.setsampwidth(2)
                    wf.setframerate(SAMPLE_RATE)
                    wf.writeframes(pcm_in)

                resp = await asyncio.to_thread(
                    lambda: client.models.generate_content(
                        model="gemini-2.5-flash",
                        contents=[
                            genai.types.Part.from_bytes(data=wav_io.getvalue(), mime_type="audio/wav"),
                            "Reply naturally and briefly in Hindi/Hinglish as a voice assistant.",
                        ],
                    )
                )
                reply = (resp.text or "Ji, boliye.").replace("*", "").strip()
                print(f"[KARVI]: {reply}")

                pcm_out = await text_to_pcm_24k(reply)
                for i in range(0, len(pcm_out), 2048):
                    await ws.send(pcm_out[i : i + 2048])
                    await asyncio.sleep(0.01)

                await ws.send(json.dumps({"led": "OFF", "mode": "LISTENING", "mic": "UNMUTE"}))
    except websockets.ConnectionClosed:
        print("[ESP32] Disconnected")


async def main():
    print(f"Karvi Server running on ws://{HOST}:{PORT}/ws")
    async with websockets.serve(handle_esp, HOST, PORT, max_size=2**22):
        await asyncio.Future()


if __name__ == "__main__":
    asyncio.run(main())
