"""An existing shim process must join a replacement RetroArch host after Wait."""
import os
from pathlib import Path
import subprocess
import sys
import time

out, shim, model, port = Path(sys.argv[1]), Path(sys.argv[2]).resolve(), Path(sys.argv[3]).resolve(), int(sys.argv[4])
processes = []
handles = []


def launch(args, log, env=None):
    handle = (out / log).open("w")
    handles.append(handle)
    proc = subprocess.Popen(args, stdout=handle, stderr=subprocess.STDOUT, env=env)
    processes.append(proc)
    return proc


def until(check, seconds=12):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if check():
            return
        time.sleep(0.025)
    raise AssertionError("timed out waiting for reconnect regression")


try:
    session = out / "retry.session"
    session.write_text(f"role=client\npeer=127.0.0.1\nprotocol=retroarch\nra_port={port}\ninput_delay=4\n")
    first = launch([sys.executable, "-I", str(model), "host", str(port), "--frames", "100000"], "retry-first.model")
    time.sleep(0.2)
    env = dict(os.environ, FAKE_STATE_INPUTS="1", HARNESS_BUTTONS="0", HARNESS_RETRY_EVERY="60",
               NETPLAY_REAL_CORE=str(out / "fake_libretro.so"), NETPLAY_SESSION=str(session))
    client = launch([str(out / "harness"), str(shim), "5000", "5"], "retry.shim", env)
    log = out / "retry.shim"
    until(lambda: "RetroArch CRC agrees" in log.read_text())
    first.terminate()
    first.wait(timeout=3)
    # The replacement starts its timeline at 1000 again, exercising stale
    # input rings, CRCs, and future events as well as the worker lifecycle.
    replacement = launch([sys.executable, "-I", str(model), "host", str(port), "--frames", "360"], "retry-second.model")
    replacement.wait(timeout=18)
    assert replacement.returncode == 0, (out / "retry-second.model").read_text()
    text = log.read_text()
    assert "user chose to retry the RetroArch connection" in text
    assert text.count("loaded the host's state for frame 1000") >= 2
    assert "CRC mismatch" not in text
    after_retry = text.split("user chose to retry the RetroArch connection", 1)[1]
    assert "RetroArch CRC agrees" in after_retry
    assert "model: ok" in (out / "retry-second.model").read_text()
    print("PASS Wait restarts the RetroArch client, reloads state, and agrees with a replacement host")
except Exception:
    for path in sorted(out.glob("retry*")):
        if path.suffix in (".shim", ".model"):
            print(f"{path.name}:\n" + "\n".join(path.read_text().splitlines()[-80:]), file=sys.stderr)
    raise
finally:
    for proc in processes:
        if proc.poll() is None:
            proc.terminate()
    for proc in processes:
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    for handle in handles:
        handle.close()
