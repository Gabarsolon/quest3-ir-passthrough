"""Run the full-size colour decoder in the compositor from the PC (development).

Needs the colour cameras in full-size mode (tools/ir1280/ir1280.sh colour-full)
and the isolated Frida runtime (tools/update_frida_runtime.ps1). The decoder
stops by itself 4 s after this script stops sending heartbeats.

    python colour_decode.py --seconds 60
    python colour_decode.py --seconds 20 --no-decode     # substitution only
    python colour_decode.py --seconds 20 --dump OUTDIR   # read back one decode per eye
    python colour_decode.py --seconds 60 --raw           # colour from the raw frames
                       (ir1280.sh colour-raw and ir-rawcolour running on the headset)
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import threading
import time

import frida

HERE = Path(__file__).resolve().parent
SESSION = "/dev/quest3-ir-session"
PORT = 27042


def adb(serial, *args, timeout=60, check=True):
    result = subprocess.run(["adb", "-s", serial, *args], capture_output=True, timeout=timeout)
    if check and result.returncode:
        raise RuntimeError(f"adb {' '.join(args)}: {result.stderr.decode(errors='replace').strip()}")
    return result.stdout.decode(errors="replace")


def shell(serial, command, timeout=60):
    return adb(serial, "shell", command, timeout=timeout).strip()


def start_server(serial, server_path):
    version = frida.__version__
    target = f"{SESSION}/frida-server-{version}"
    if shell(serial, f"[ -x {target} ] && {target} --version || true") != version:
        if not server_path or not Path(server_path).is_file():
            raise RuntimeError("A Frida server " + version + " is needed: pass --frida-server.")
        shell(serial, f"mkdir -p {SESSION} && chmod 0755 {SESSION}")
        adb(serial, "push", str(server_path), target + ".new", timeout=300)
        shell(serial, f"chmod 0755 {target}.new && mv {target}.new {target}")
        if shell(serial, f"{target} --version") != version:
            raise RuntimeError("Staged Frida server has the wrong version.")
    running = shell(serial, f"pidof frida-server-{version} || true").split()
    if not running:
        shell(serial, f"cd {SESSION} && (TMPDIR={SESSION} setsid {target} -l 127.0.0.1:{PORT} "
                      f"</dev/null >{SESSION}/frida-colour.log 2>&1 &)")
        time.sleep(1.0)
        running = shell(serial, f"pidof frida-server-{version} || true").split()
        if not running:
            raise RuntimeError("Frida server did not start; see " + SESSION + "/frida-colour.log")
    return [int(pid) for pid in running]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--serial", default=os.environ.get("QUEST3_ADB_SERIAL"), help="adb serial or IP:PORT (default: QUEST3_ADB_SERIAL)")
    parser.add_argument("--frida-server", default=str(Path(os.environ.get("LOCALAPPDATA", "")) / "quest3-ir" / "runtime"
                        / f"frida-{frida.__version__}" / f"frida-server-{frida.__version__}-android-arm64"))
    parser.add_argument("--seconds", type=float, default=60)
    parser.add_argument("--no-decode", action="store_true", help="substitute the camera's own YUV (bypass)")
    parser.add_argument("--raw", action="store_true", help="colour from the raw frames (headset/rawcolour.cpp)")
    parser.add_argument("--shot", metavar="DIR", help="save one decoded image per eye as PNG into DIR (after --shot-after s)")
    parser.add_argument("--shot-after", type=float, default=10)
    parser.add_argument("--swap-eyes", action="store_true")
    parser.add_argument("--saturation", type=float, default=1.0)
    parser.add_argument("--denoise", choices=["off", "low", "medium", "high"], default="medium")
    parser.add_argument("--dump", metavar="DIR", help="read back one decode of each eye into DIR")
    parser.add_argument("--stop-server", action="store_true", help="stop the Frida server at the end")
    options = parser.parse_args()
    if not options.serial:
        parser.error("give --serial or set QUEST3_ADB_SERIAL")

    pids = start_server(options.serial, options.frida_server)
    adb(options.serial, "forward", f"tcp:{PORT}", f"tcp:{PORT}")
    device = frida.get_device_manager().add_remote_device(f"127.0.0.1:{PORT}")
    compositor = int(shell(options.serial, "pidof com.oculus.vrruntimeservice").split()[0])
    session = device.attach(compositor)
    detached = threading.Event()
    session.on("detached", lambda reason, crash: (print("Session detached:", reason, crash, flush=True), detached.set()))

    settings = {"decode": not options.no_decode, "swapEyes": options.swap_eyes, "saturation": options.saturation, "denoise": options.denoise,
                "raw": options.raw}
    source = ("const OPTIONS=" + json.dumps(settings) + ";\n"
              "const C_SOURCE=" + json.dumps((HERE / "colour_decode.c").read_text()) + ";\n"
              "const CONTEXT_SOURCE=" + json.dumps((HERE / "system_contexts.c").read_text()) + ";\n"
              + (HERE / "colour_decode.js").read_text())
    dumps = {}
    shots = {}
    shot_taken = False
    failed = threading.Event()

    def on_message(message, data):
        if message["type"] == "send":
            payload = message["payload"]
            if payload.get("kind") == "dump":
                dumps[(payload["eye"], payload["part"])] = data
                return
            if payload.get("kind") == "shot":
                shots[payload["eye"]] = (payload["raw"], data)
                return
            if payload.get("kind") == "error":
                failed.set()
            print("agent:", json.dumps(payload), flush=True)
        else:
            failed.set()
            print("agent error:", message.get("description"), message.get("stack"), flush=True)

    script = session.create_script(source, runtime="qjs")
    script.on("message", on_message)
    script.load()
    api = script.exports_sync
    stop = threading.Event()

    def beat():
        while not stop.is_set() and not detached.is_set():
            try:
                api.heartbeat()
            except Exception as error:  # the session may be closing
                print("heartbeat failed:", error, flush=True)
                return
            stop.wait(1.0)

    beater = threading.Thread(target=beat, daemon=True)
    beater.start()
    started = time.time()
    dumped = False
    try:
        while time.time() - started < options.seconds and not detached.is_set():
            time.sleep(5)
            if detached.is_set():
                break
            stats = api.stats()
            for context in stats["contexts"]:
                print("stats:", json.dumps({k: context[k] for k in ("enabled", "ready", "errors", "substitutedDraws",
                      "decodes", "swaps", "cameraTextures", "gpuUs", "cpuUs", "valid", "glErrors", "decoding", "passUs", "worker", "poseCopies", "poseMissing", "raw") if k in context}), flush=True)
            if options.dump and not dumped and any(c["ready"] and min(c["decodes"]) > 0 for c in stats["contexts"]):
                out = Path(options.dump)
                out.mkdir(parents=True, exist_ok=True)
                for eye in (0, 1):
                    print("dump:", api.dump(eye), flush=True)
                    time.sleep(0.5)
                    for part in range(4):
                        data = dumps.get((eye, part))
                        if data is None:
                            raise RuntimeError(f"dump eye {eye} part {part} missing")
                        (out / f"eye{eye}_part{part}.bin").write_bytes(data)
                dumped = True
                print("dump written to", out, flush=True)
            if options.shot and not shot_taken and time.time() - started >= options.shot_after:
                from PIL import Image
                out = Path(options.shot)
                out.mkdir(parents=True, exist_ok=True)
                for eye in (0, 1):
                    print("shot:", api.shot(eye), flush=True)
                    time.sleep(0.3)
                    raw, data = shots[eye]
                    image = Image.frombytes("RGBA", (1040, 780), data).convert("RGB")  # row 0 is the top
                    image.save(out / f"eye{eye}{'_raw' if raw else ''}.png")
                shot_taken = True
                print("shots written to", out, flush=True)
            if failed.is_set():
                break
    except KeyboardInterrupt:
        pass
    finally:
        stop.set()
        if not detached.is_set():
            try:
                api.stop()
                time.sleep(0.3)
                print("dispose:", api.dispose(), flush=True)
                print("final:", json.dumps(api.stats()["contexts"]), flush=True)
                script.unload()
            except Exception as error:
                print("shutdown:", error, flush=True)
            try:
                session.detach()
            except Exception:
                pass
        if options.stop_server:
            for pid in pids:
                shell(options.serial, f"kill {pid}")
        adb(options.serial, "forward", "--remove", f"tcp:{PORT}", check=False)
    return 1 if failed.is_set() else 0


if __name__ == "__main__":
    sys.exit(main())
