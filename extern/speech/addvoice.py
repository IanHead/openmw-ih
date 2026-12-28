#!/usr/bin/env python3
"""Makes voices for the spoken dialogue from your own recordings, and says who speaks with them.

  addvoice.py add <recording> <name>        10 to 30 seconds of one person, without music or noise
  addvoice.py try <name> [text] [out.wav]   hear it
  addvoice.py use <name> <who> [settings]   who: "dark elf m", or the id of a person; settings such as "fry 0.5"
  addvoice.py list

Only for voices whose speaker has agreed to it: your own, a friend's, an actor's who said yes.
It needs Kyutai's tool (pip install pocket-tts) and a Hugging Face login that has accepted the terms at
huggingface.co/kyutai/pocket-tts. The voice and the list stay on this computer, in OpenMW's own data directory.

The game's Voices window starts it as speech/addvoice in that directory: a script that calls this file with "$@".
"""
import os, re, struct, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
DATA = Path(os.environ.get("OPENMW_SPEECH_DATA", Path.home() / ".local/share/openmw/data/speech"))
SAY = Path(os.environ.get("OPENMW_SPEECH_SAY", HERE / "target/release/examples/say"))
MODEL = Path(os.environ.get("OPENMW_SPEECH_MODEL", HERE / "data"))
LINES = (
    "Welcome, outlander. Speak quickly, or leave me to my work.",
    "Have you seen a ring? It was my family's. I'm sure one of the guards took it.",
)


def fail(text):
    sys.exit(text)


def path_of(name):
    if not re.fullmatch(r"[a-z0-9_][a-z0-9_-]*", name):
        fail("A name has only small letters, digits, _ and -")
    return DATA / "voices" / f"{name}.voice"


def say(name, text, out):
    own = path_of(name)
    # A path is taken as it is, without its ending.
    voice = str(own.with_suffix("")) if own.exists() else name
    subprocess.run([SAY, MODEL, voice, out, text], check=True, stdout=subprocess.DEVNULL)


def samples(path):
    data = Path(path).read_bytes()[44:]
    return struct.unpack(f"<{len(data) // 2}h", data)


def set_line(file, key, line):
    old = file.read_text(encoding="utf-8").splitlines() if file.exists() else []
    kept = [l for l in old if re.split(r"\s*=\s*|\s+(?=\S+$)", l.strip())[0].lower() != key.lower()]
    file.parent.mkdir(parents=True, exist_ok=True)
    file.write_text("\n".join(kept + [line]) + "\n", encoding="utf-8")


def add(recording, name, agreed=False):
    target = path_of(name)
    if not Path(recording).is_file():
        fail(f"No such file: {recording}")
    print(f"Recording: {recording}")
    if not agreed and input("Has the person who speaks in it agreed to have their voice copied? (yes/no) ").strip().lower() != "yes":
        fail("Nothing was made.")
    scope = {}
    source = (HERE / "getmodel.py").read_text()
    exec(compile(source.replace("\nmain()\n", "\n"), "getmodel.py", "exec"), scope)
    from pocket_tts.models.model_state import export_model_state
    from pocket_tts.models.tts_model import TTSModel

    with tempfile.TemporaryDirectory() as temp:
        clean, state = Path(temp) / "clean.wav", Path(temp) / "state.safetensors"
        trim = "silenceremove=start_periods=1:start_threshold=-45dB:start_silence=0.1"
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", recording, "-ac", "1", "-ar", "24000", "-af",
                        f"{trim},areverse,{trim},areverse,loudnorm=I=-20:TP=-2,aresample=24000", "-t", "30", clean],
                       check=True, stdin=subprocess.DEVNULL)
        model = TTSModel.load_model(language="english_18m_refl_2026-10")
        export_model_state(model.get_state_for_audio_prompt(clean, truncate=True), state)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(scope["pack_voice"](state.read_bytes()))
        total = count = 0
        for line in LINES:
            say(name, line, Path(temp) / "say.wav")
            part = samples(Path(temp) / "say.wav")
            total += sum(v * v for v in part)
            count += len(part)
        set_line(DATA / "loudness.txt", name, f"{name} {(total / count) ** 0.5:.0f}")
    print(f'Made {name}. Now: addvoice.py use {name} "dark elf m"')


def use(name, who, settings=""):
    if not path_of(name).exists() and not (MODEL / "voices" / f"{name}.voice").exists():
        fail(f"There is no voice called {name}")
    set_line(DATA / "voices.txt", who, f"{who} = {name}" + (f"; {settings}" if settings else ""))
    print(f"{who} speaks as {name} from the next start of the game.")


def show():
    print("Yours:", *sorted(p.stem for p in (DATA / "voices").glob("*.voice")))
    print("With the game:", *sorted(p.stem for p in (MODEL / "voices").glob("*.voice")))
    if (DATA / "voices.txt").exists():
        print((DATA / "voices.txt").read_text(encoding="utf-8"), end="")


def main():
    command, *rest = sys.argv[1:] or ["help"]
    agreed = "--agreed" in rest  # the game has asked
    rest = [part for part in rest if part != "--agreed"]
    if command == "add" and len(rest) == 2:
        add(*rest, agreed)
    elif command == "try" and 1 <= len(rest) <= 3:
        out = rest[2] if len(rest) > 2 else f"{rest[0]}.wav"
        say(rest[0], rest[1] if len(rest) > 1 else LINES[0], out)
        print(out)
    elif command == "use" and 2 <= len(rest) <= 3:
        use(*rest)
    elif command == "list":
        show()
    else:
        print(__doc__)


main()
