import argparse
import asyncio
import os
import subprocess
import tempfile
import wave
from google import genai

SAMPLE_RATE = 24000


async def synthesize_edge_tts_wav(text: str, voice: str, out_wav: str) -> None:
    with tempfile.NamedTemporaryFile(suffix=".mp3", delete=False) as mp3_f:
        mp3_path = mp3_f.name
    try:
        proc = await asyncio.create_subprocess_exec(
            "edge-tts",
            "--voice",
            voice,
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

        subprocess.run(
            [
                "ffmpeg",
                "-y",
                "-i",
                mp3_path,
                "-f",
                "wav",
                "-ac",
                "1",
                "-ar",
                str(SAMPLE_RATE),
                out_wav,
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    finally:
        if os.path.exists(mp3_path):
            os.remove(mp3_path)


async def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--prompt", required=True)
    parser.add_argument("--out-wav", required=True)
    parser.add_argument("--voice", default=os.environ.get("TTS_VOICE", "hi-IN-SwaraNeural"))
    args = parser.parse_args()

    api_key = os.environ.get("GEMINI_API_KEY", "").strip()
    if api_key:
        client = genai.Client(api_key=api_key)
        resp = client.models.generate_content(
            model="gemini-2.5-flash",
            contents=f"Reply briefly in Hindi/Hinglish: {args.prompt}",
        )
        reply = (resp.text or args.prompt).replace("*", "").strip()
    else:
        reply = args.prompt

    await synthesize_edge_tts_wav(reply, args.voice, args.out_wav)
    with wave.open(args.out_wav, "rb") as wf:
        print(f"Generated {args.out_wav}: frames={wf.getnframes()}, rate={wf.getframerate()}")


if __name__ == "__main__":
    asyncio.run(main())
