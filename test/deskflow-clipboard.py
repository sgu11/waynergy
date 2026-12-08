#!/usr/bin/env python3
"""Round-trip clipboard through a real Deskflow X11 server and isolated Sway client."""

import argparse
from contextlib import ExitStack, contextmanager
import os
import re
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time
import zlib


def wait_for(check, message, timeout=12):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(0.05)
    raise AssertionError(message)


@contextmanager
def process(command, env, log_path, **kwargs):
    with log_path.open("wb") as log:
        child = subprocess.Popen(command, env=env, stdout=log, stderr=log, **kwargs)
        try:
            yield child
        except Exception:
            if child.poll() is None:
                child.terminate()
            print(log_path.read_text(errors="replace")[-12000:])
            raise
        finally:
            if child.poll() is None:
                child.terminate()
            try:
                child.wait(timeout=3)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()


def clipboard_image(width, height):
    # Encode the same RGB pixels as PNG and 24-bit bottom-up BMP.
    rows = [
        bytes((x * 13 + y * 7 + channel * 61) % 256 for x in range(width) for channel in range(3))
        for y in range(height)
    ]

    def chunk(tag, data):
        return struct.pack("!I", len(data)) + tag + data + struct.pack("!I", zlib.crc32(tag + data))

    png = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack("!IIBBBBB", width, height, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(b"".join(b"\0" + row for row in rows)))
        + chunk(b"IEND", b"")
    )
    padding = b"\0" * (-width * 3 % 4)
    bitmap = b"".join(
        b"".join(row[x:x + 3][::-1] for x in range(0, len(row), 3)) + padding
        for row in reversed(rows)
    )
    dib = struct.pack("<IiiHHIIiiII", 40, width, height, 1, 24, 0, len(bitmap), 0, 0, 0, 0) + bitmap
    bmp = struct.pack("<2sIHHI", b"BM", len(dib) + 14, 0, 0, 54) + dib
    return png, bmp, b"".join(rows)


def output(command, env, data=None):
    return subprocess.run(command, env=env, input=data, stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL, timeout=2, check=True).stdout


def matches(command, env, expected, image=False):
    try:
        actual = output(command, env)
        if image:
            actual = output(["magick", "-", "-depth", "8", "rgb:-"], env, actual)
        return actual == expected
    except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
        return False


def check_protocol(waynergy, env, root):
    """Check a server-supplied limit, keepalive, and full/fractional wheel steps."""
    log = root / "protocol.log"
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(5)
        port = str(listener.getsockname()[1])
        with process([waynergy, "-c", "127.0.0.1", "-p", port, "-N", "protocol-test",
                      "-E", "-b", "wlr"], dict(env, WAYLAND_DEBUG="client"), log):
            peer, _ = listener.accept()
            with peer, peer.makefile("rb") as stream:
                peer.settimeout(5)

                def send(*messages):
                    peer.sendall(b"".join(struct.pack("!I", len(body)) + body for body in messages))

                def receive():
                    size, = struct.unpack("!I", stream.read(4))
                    return stream.read(size)

                def clipboard(payload, format_id=0):
                    data = struct.pack("!III", 1, format_id, len(payload)) + payload

                    def marker(kind, payload):
                        return b"DCLP" + struct.pack("!BIBI", 0, 0, kind, len(payload)) + payload

                    send(marker(1, str(len(data)).encode()), marker(2, data), marker(3, b""))
                    assert [receive() for _ in range(3)] == [b"CNOP"] * 3

                send(b"Barrier" + struct.pack("!HH", 1, 8))
                assert receive().startswith(b"Barrier")
                send(b"QINF")
                assert receive().startswith(b"DINF")
                send(b"CIAK")
                send(b"DSOP" + struct.pack("!I4sI", 2, b"CLSZ", 1))
                assert receive() == b"CNOP"

                clipboard(b"above the configured limit" * 80)
                assert not matches(["wl-paste", "-n", "-t", "text"], env,
                                   b"above the configured limit" * 80)
                clipboard(b"clipboard recovered")
                wait_for(lambda: matches(["wl-paste", "-n", "-t", "text"], env, b"clipboard recovered"),
                         "normal clipboard after an oversized transfer did not arrive")
                # A top-down BITMAPV5 DIB, as used by macOS peers. Test channel
                # masks and alpha without requiring a macOS desktop.
                header = bytearray(124)
                struct.pack_into("<IiiHHII", header, 0, 124, 2, -1, 1, 32, 3, 8)
                struct.pack_into("<IIII", header, 40, 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000)
                clipboard(bytes(header) + bytes([20, 40, 60, 80, 125, 150, 175, 255]), 2)
                rgba = bytes([60, 40, 20, 80, 175, 150, 125, 255])

                def bitmap_matches():
                    try:
                        png = output(["wl-paste", "-t", "image/png"], env)
                        return output(["magick", "-", "-depth", "8", "rgba:-"], env, png) == rgba
                    except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                        return False

                wait_for(bitmap_matches, "32-bit DIB with color masks did not preserve RGBA")
                send(b"CALV")
                assert [receive(), receive()] == [b"CALV", b"CNOP"]

                enter = b"CINN" + struct.pack("!hhIH", 0, 0, 1, 0)
                half = b"DMWM" + struct.pack("!hh", 60, -60)
                twice = b"DMWM" + struct.pack("!hh", 240, -240)
                send(enter, half, half, twice, half, b"COUT", enter, half)
                assert [receive() for _ in range(8)] == [b"CNOP"] * 8
                # WAYLAND_DEBUG prints the client requests accepted by the Sway virtual pointer.
                events = re.findall(r"axis_discrete\(\d+, (\d+), (-?[0-9.]+), (-?\d+)\)",
                                    log.read_text())
                assert [(int(axis), float(pixels), int(steps)) for axis, pixels, steps in events] == [
                    (1, -15, -1), (0, 15, 1), (1, -30, -2), (0, 30, 2),
                ], events
                def move(code, x, y):
                    return code + struct.pack("!hh", x, y)

                send(move(b"DMMV", 10, 20), move(b"DMMV", 30, 40), b"DMDN\x01",
                     move(b"DMMV", 50, 60), b"DMUP\x01",
                     move(b"DMRM", 2, 3), move(b"DMRM", 4, 5))
                assert [receive() for _ in range(7)] == [b"CNOP"] * 7
                pointer_trace = re.findall(
                    r"zwlr_virtual_pointer_v1#\d+\.(motion_absolute|motion|button)\(\d+, ([^)]*)\)",
                    log.read_text(),
                )
                assert [(kind, [float(n) for n in args.split(", ")]) for kind, args in pointer_trace] == [
                    ("motion_absolute", [30, 40, 800, 600]),
                    ("button", [272, 1]),
                    ("motion_absolute", [50, 60, 800, 600]),
                    ("button", [272, 0]),
                    ("motion", [2, 3]),
                    ("motion", [4, 5]),
                ], pointer_trace
    print("PASS: absolute motion batching preserves button and relative motion order")
    print("PASS: clipboard limit and keepalive recovery, signed wheel steps and focus reset")


def check_rfcomm_clipboard(args, env, root, stack):
    log = root / "rfcomm-clipboard.log"
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(5)
        port = str(listener.getsockname()[1])
        profile = dict(env, WAYNERGY_RFCOMM_ARGS=f"-c 127.0.0.1 -p {port} -E")
        with process([args.waynergy, "-c", "127.0.0.1", "-p", port, "-N", "rfcomm-test",
                      "-E", "-b", "wlr", "-L", "debug"], profile, log):
            peer, _ = listener.accept()
            with peer, peer.makefile("rb") as stream:
                peer.settimeout(5)

                def send(*messages):
                    peer.sendall(b"".join(struct.pack("!I", len(body)) + body for body in messages))

                def receive():
                    size, = struct.unpack("!I", stream.read(4))
                    return stream.read(size)

                def options(enabled):
                    send(b"DSOP" + struct.pack("!I4sI4sI", 4, b"CLPS", enabled, b"CLSZ", 2))
                    assert receive() == b"CNOP"

                def clipboard(payload, format_id=0):
                    data = struct.pack("!III", 1, format_id, len(payload)) + payload

                    def marker(kind, payload):
                        return b"DCLP" + struct.pack("!BIBI", 0, 0, kind, len(payload)) + payload

                    send(marker(1, str(len(data)).encode()), marker(2, data), marker(3, b""))
                    assert [receive() for _ in range(3)] == [b"CNOP"] * 3

                def begin(sequence):
                    send(b"CINN" + struct.pack("!hhIH", 0, 0, sequence, 0))
                    assert receive() == b"CNOP"

                def await_offer(message, baseline):
                    wait_for(lambda: log.read_bytes().count(message) > baseline, message.decode())

                paste = ["wl-paste", "-n", "-t", "text/plain;charset=utf-8"]
                copy = ["wl-copy", "-t", "text/plain;charset=utf-8"]
                send(b"Deskflow" + struct.pack("!HH", 1, 8))
                assert receive().startswith(b"Deskflow")
                send(b"QINF")
                assert receive().startswith(b"DINF")
                send(b"CIAK")
                options(True)
                boundary = b"https://example.invalid/" + b"x" * (1024 - len(b"https://example.invalid/") - 3) + "한".encode()
                assert len(boundary) == 1024
                clipboard(boundary)
                wait_for(lambda: matches(paste, env, boundary), "1,024-byte incoming text did not arrive")
                clipboard(boundary + b"X")
                clipboard(b"small bitmap", 2)
                assert matches(paste, env, boundary), "Rejected incoming items changed clipboard"

                begin(1)
                pending = b"Short text pending transmission"
                marker = f"Clipboard data read for c: {len(pending)} bytes".encode()
                before = log.read_bytes().count(marker)
                output(copy, env, pending)
                await_offer(marker, before)
                discard = b"Discarding local RFCOMM clipboard offer for c"
                before = log.read_bytes().count(discard)
                output(copy, env, boundary + b"X")
                await_offer(discard, before)
                send(b"COUT")
                assert receive() == b"CNOP", "Oversize offer sent the previous text"

                begin(2)
                png, _, _ = clipboard_image(8, 8)
                picture = root / "mixed-offer.png"
                picture.write_bytes(png)
                url = b"https://example.invalid/clipboard"
                marker = f"Clipboard data read for c: {len(url)} bytes".encode()
                before = log.read_bytes().count(marker)
                stack.enter_context(process([args.provider, picture, "--plain"], env, root / "mixed-rfcomm.log"))
                await_offer(marker, before)
                send(b"COUT")
                assert receive() == b"CCLP" + struct.pack("!BI", 0, 2)
                start, data, end = [receive() for _ in range(3)]
                assert start[:10] == b"DCLP" + struct.pack("!BIB", 0, 2, 1)
                assert data[14:] == struct.pack("!III", 1, 0, len(url)) + url
                assert end[:10] == b"DCLP" + struct.pack("!BIB", 0, 2, 3)
                assert receive() == b"CNOP"

                options(False)
                begin(3)
                marker = f"Clipboard data read for c: {len(pending)} bytes".encode()
                before = log.read_bytes().count(marker)
                output(copy, env, pending)
                await_offer(marker, before)
                send(b"COUT")
                assert receive() == b"CNOP", "Server sharing OFF allowed an upload"
                clipboard(b"Sharing disabled")
                assert matches(paste, env, pending)
    print("PASS: RFCOMM permits 1,024-byte UTF-8, skips image and oversize, and honors sharing OFF")


def run(args, root, stack):
    runtime = root / "runtime"
    runtime.mkdir(mode=0o700)
    home = root / "home"
    home.mkdir()
    env = dict(os.environ, XDG_RUNTIME_DIR=str(runtime), XDG_CONFIG_HOME=str(home),
               XDG_DATA_HOME=str(home), XDG_STATE_HOME=str(home), QT_QPA_PLATFORM="xcb")
    for key in ("DISPLAY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "SWAYSOCK", "XAUTHORITY",
                "DBUS_SESSION_BUS_ADDRESS"):
        env.pop(key, None)

    sway_config = root / "sway.conf"
    sway_config.write_text("xwayland disable\noutput HEADLESS-1 resolution 800x600\n")
    sway_env = dict(env, WLR_BACKENDS="headless", WLR_RENDERER="pixman", WLR_LIBINPUT_NO_DEVICES="1")
    stack.enter_context(process(["sway", "-c", sway_config], sway_env, root / "sway.log"))
    display = wait_for(lambda: next((path for path in runtime.glob("wayland-*") if path.is_socket()), None),
                       "Sway did not create a Wayland socket")
    wayland = dict(env, WAYLAND_DISPLAY=display.name,
                   PATH=f"{args.waynergy.parent}:{env['PATH']}")

    waynergy_config = root / "waynergy"
    waynergy_config.mkdir()
    (waynergy_config / "config.ini").write_text("")
    (waynergy_config / "xkb_keymap").write_bytes(
        output(["xkbcli", "compile-keymap", "--layout", "us"], wayland))
    wayland["WAYNERGY_CONF_PATH"] = str(waynergy_config)

    if args.rfcomm_only:
        check_rfcomm_clipboard(args, wayland, root, stack)
        return

    check_protocol(args.waynergy, wayland, root)
    output(["wl-copy", "--clear"], wayland)

    display_file = stack.enter_context((root / "display").open("w+"))
    stack.enter_context(process(["Xvfb", "-displayfd", str(display_file.fileno()),
                                 "-screen", "0", "800x600x24", "-nolisten", "tcp"],
                                env, root / "xvfb.log", pass_fds=(display_file.fileno(),)))

    def display_number():
        display_file.seek(0)
        return display_file.read().strip()

    x11 = dict(env, XDG_SESSION_TYPE="x11", DISPLAY=":" + wait_for(display_number, "Xvfb did not start"))
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    server_config = root / "server.conf"
    server_config.write_text(
        "section: links\n  server:\n    right = waynergy-test\n"
        "  waynergy-test:\n    left = server\nend\n"
        "section: options\n  keystroke(F1) = switchToScreen(waynergy-test)\n"
        "  keystroke(F2) = switchToScreen(server)\nend\n"
    )
    settings = root / "settings.ini"
    settings.write_text(
        f"[core]\ncomputerName=server\nport={port}\ninterface=127.0.0.1\ndisplay={x11['DISPLAY']}\n"
        "preventSleep=false\n[security]\ntlsEnabled=false\n[log]\nlevel=DEBUG\ntoFile=false\n"
        f"[server]\nexternalConfig=true\nexternalConfigFile={server_config}\n"
        "enableClipboard=true\nclipboardSize=3\n"
        "[computer_server]\nname=server\n[computer_waynergy-test]\nname=waynergy-test\n"
    )
    deskflow_log = root / "deskflow.log"
    stack.enter_context(process([args.deskflow, "server", "--new-instance", "--settings", settings],
                                x11, deskflow_log))

    waynergy_log = root / "waynergy.log"
    stack.enter_context(process([args.waynergy, "-c", "127.0.0.1", "-p", str(port),
                                 "-N", "waynergy-test", "-E", "-b", "wlr", "-L", "debug"],
                                wayland, waynergy_log))
    wait_for(lambda: b'client "waynergy-test" has connected' in deskflow_log.read_bytes(),
             "Waynergy did not register with Deskflow")

    def switch(key):
        output(["xdotool", "key", key], x11)

    def x11_set(mime, data):
        path = root / f"x-clipboard-{len(data)}"
        path.write_bytes(data)
        stack.enter_context(process(["xclip", "-selection", "clipboard", "-target", mime,
                                     "-quiet", path], x11, root / "xclip.log"))
        wait_for(lambda: matches(["xclip", "-selection", "clipboard", "-target", mime, "-o"], x11, data),
                 "X11 clipboard provider did not start")

    # Each fixture spans a full 512 KiB Deskflow chunk and a trailing chunk.
    text = b"Deskflow clipboard regression\n" * 24000
    x11_set("UTF8_STRING", text)
    switch("F1")
    wait_for(lambda: matches(["wl-paste", "-n", "-t", "text"], wayland, text),
             "large Deskflow text did not reach Wayland")
    switch("F2")
    png, bmp, rgb = clipboard_image(513, 399)
    x11_set("image/bmp", bmp)
    switch("F1")
    wait_for(lambda: matches(["wl-paste", "-t", "image/png"], wayland, rgb, image=True),
             "Deskflow bitmap did not reach Wayland as PNG")
    print("PASS: real Deskflow → Waynergy text and image across 512 KiB chunks")

    png, _, rgb = clipboard_image(515, 401)
    png_path = root / "wayland.png"
    png_path.write_bytes(png)
    stack.enter_context(process([args.provider, png_path], wayland, root / "image-provider.log"))

    def offers_png_with_text():
        try:
            offered = set(output(["wl-paste", "--list-types"], wayland).splitlines())
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
            return False
        return {b"text/x-moz-url", b"text/html", b"image/png"} <= offered

    wait_for(offers_png_with_text, "Wayland provider did not offer HTML, URL and PNG together")
    wait_for(lambda: matches(["wl-paste", "-t", "image/png"], wayland, png),
             "Wayland clipboard provider did not start")
    wait_for(lambda: f"Clipboard data read for c: {len(png)} bytes".encode() in waynergy_log.read_bytes(),
             "Waynergy did not capture the local PNG")
    switch("F2")
    wait_for(lambda: matches(["xclip", "-selection", "clipboard", "-target", "image/bmp", "-o"],
                             x11, rgb, image=True),
             "Wayland PNG did not reach Deskflow as a bitmap")
    print("PASS: Waynergy → real Deskflow mixed-offer PNG, RGB pixels match in both directions")
    switch("F1")
    local_text = b"Waynergy clipboard regression\n" * 24001
    text_path = root / "wayland.txt"
    text_path.write_bytes(local_text)
    with text_path.open("rb") as text_file:
        stack.enter_context(process(["wl-copy", "-f", "-t", "text/plain;charset=utf-8"],
                                    wayland, root / "wl-copy-text.log", stdin=text_file))
    wait_for(lambda: f"Clipboard data read for c: {len(local_text)} bytes".encode() in waynergy_log.read_bytes(),
             "Waynergy did not capture the local text")
    switch("F2")
    wait_for(lambda: matches(["xclip", "-selection", "clipboard", "-target", "UTF8_STRING", "-o"],
                             x11, local_text), "large Wayland text did not reach Deskflow")
    assert b'has disconnected' not in deskflow_log.read_bytes()
    print("PASS: Waynergy → real Deskflow large text after an image")



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("waynergy", type=lambda path: Path(path).resolve(strict=True))
    parser.add_argument("deskflow", nargs="?", type=lambda path: Path(path).resolve(strict=True))
    parser.add_argument("--rfcomm-only", action="store_true", help="test the RFCOMM Waynergy policy in isolated Sway")
    parser.add_argument("--provider", type=lambda path: Path(path).resolve(strict=True),
                        help="path to the built mixed clipboard provider")
    args = parser.parse_args()
    if args.deskflow is None and not args.rfcomm_only:
        parser.error("the Deskflow binary is required for the ordinary network test")
    if args.provider is None:
        args.provider = args.waynergy.with_name("mixed-clipboard-offer")
    with tempfile.TemporaryDirectory(prefix="waynergy-deskflow-") as directory, ExitStack() as stack:
        run(args, Path(directory), stack)


if __name__ == "__main__":
    main()
