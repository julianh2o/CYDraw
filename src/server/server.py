#!/usr/bin/env python3
"""WebSocket server for CYDraw collaborative drawing."""

import asyncio
import datetime
import io
import json
import os
import re
import struct
from dataclasses import dataclass
from pathlib import Path
from aiohttp import web, WSMsgType

from PIL import Image, ImageDraw

PORT = 8080
FIRMWARE_DIR = web.AppKey("firmware_dir", Path)
FIRMWARE_METADATA = web.AppKey("firmware_metadata", dict)
NO_CACHE = {"Cache-Control": "no-store"}
CANVAS_WIDTH = 320
CANVAS_HEIGHT = 212  # Excludes toolbar

# Snapshot archive
ARCHIVE_DIR = os.environ.get("ARCHIVE_DIR", "/data/archive")
SNAPSHOT_INTERVAL_SEC = 60  # only snaps when the canvas actually changed

# Message types
MSG_STROKE = 0x01
MSG_CLEAR = 0x02
MSG_SYNC = 0x03  # legacy bulk sync; server now sends clear + per-stroke
MSG_UNDO = 0x04
MSG_REDO = 0x05
MSG_STROKE_CONT = 0x06  # later chunk of a long stroke; re-sent to clients as MSG_STROKE

# "shared": one history for the whole canvas; undo takes back the latest
# stroke or clear, whoever made it.
# "device": undo only takes back the pressing device's own strokes and clears.
UNDO_SCOPE = os.environ.get("UNDO_SCOPE", "shared")
HISTORY_LIMIT = 50  # undo steps kept per history


@dataclass(eq=False)
class Stroke:
    data: bytes   # color(2) size(1) count(2) points, as sent by the device
    author: str
    gesture: int  # finger-down to finger-up; chunks of one stroke share it


strokes: list[Stroke] = []
clients = set()
devices = {}

# Undo/redo. Actions are ["draw", gesture, removed_strokes] or
# ["clear", cleared_strokes]; keyed by history_key().
history = {}
current_gesture = {}  # author -> gesture of their latest stroke
next_gesture = 0

# Change tracking for the snapshot task
change_counter = 0
last_snapshot_counter = -1

DATE_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")
NAME_RE = re.compile(r"^[A-Za-z0-9._-]+\.png$")


def rgb565_to_rgb888(color):
    """Convert RGB565 to RGB888 tuple."""
    r = ((color >> 11) & 0x1F) << 3
    g = ((color >> 5) & 0x3F) << 2
    b = (color & 0x1F) << 3
    return (r, g, b)


def history_key(author):
    return "shared" if UNDO_SCOPE == "shared" else author


def _history(author):
    return history.setdefault(history_key(author), {"undo": [], "redo": []})


def _push_undo(h, action, new_work=True):
    h["undo"].append(action)
    del h["undo"][:-HISTORY_LIMIT]
    if new_work:
        h["redo"].clear()


def add_stroke(author, data, continues=False):
    """Store a stroke. Continuation chunks join the author's current gesture."""
    global next_gesture
    if not continues or author not in current_gesture:
        next_gesture += 1
        current_gesture[author] = next_gesture
        _push_undo(_history(author), ["draw", next_gesture, None])
    strokes.append(Stroke(data, author, current_gesture[author]))


def clear_strokes(author):
    cleared = list(strokes)
    strokes.clear()
    if cleared:
        _push_undo(_history(author), ["clear", cleared])
    return cleared


def undo(author):
    """Take back the author's latest action. Returns True if the canvas changed."""
    h = _history(author)
    while h["undo"]:
        action = h["undo"].pop()
        if action[0] == "draw":
            gesture = action[1]
            removed = [s for s in strokes if s.gesture == gesture]
            if not removed:
                continue  # already wiped by a clear; try the step before it
            strokes[:] = [s for s in strokes if s.gesture != gesture]
            h["redo"].append(["draw", gesture, removed])
        else:
            cleared = action[1]
            # Restore under anything drawn since the clear.
            strokes[:0] = cleared
            h["redo"].append(["clear", cleared])
        return True
    return False


def redo(author):
    """Re-apply the author's last undone action. Returns True if the canvas changed."""
    h = _history(author)
    if not h["redo"]:
        return False
    action = h["redo"].pop()
    if action[0] == "draw":
        strokes.extend(action[2])
        _push_undo(h, ["draw", action[1], None], new_work=False)
    else:
        cleared = {id(s) for s in action[1]}
        strokes[:] = [s for s in strokes if id(s) not in cleared]
        _push_undo(h, ["clear", action[1]], new_work=False)
    return True


def render_canvas():
    """Render all strokes to a PNG image."""
    img = Image.new("RGB", (CANVAS_WIDTH, CANVAS_HEIGHT), (0, 0, 0))
    draw = ImageDraw.Draw(img)

    for stroke in strokes:
        data = stroke.data
        offset = 0
        color = struct.unpack_from("<H", data, offset)[0]
        offset += 2
        brush_size = data[offset]
        offset += 1
        point_count = struct.unpack_from("<H", data, offset)[0]
        offset += 2

        rgb = rgb565_to_rgb888(color)

        for _ in range(point_count):
            x = struct.unpack_from("<H", data, offset)[0]
            offset += 2
            y = struct.unpack_from("<H", data, offset)[0]
            offset += 2
            draw.ellipse(
                [x - brush_size, y - brush_size, x + brush_size, y + brush_size],
                fill=rgb
            )

    buf = io.BytesIO()
    img.save(buf, format="PNG")
    return buf.getvalue()


def save_snapshot(suffix=""):
    """Write the current canvas to the archive. Returns rel path or None."""
    global last_snapshot_counter
    now = datetime.datetime.now(datetime.timezone.utc)
    day = now.strftime("%Y-%m-%d")
    name = f"{now.strftime('%H%M%S')}{suffix}.png"
    day_dir = os.path.join(ARCHIVE_DIR, day)
    os.makedirs(day_dir, exist_ok=True)
    path = os.path.join(day_dir, name)
    # Avoid clobbering if two snapshots land in the same second
    n = 1
    while os.path.exists(path):
        name = f"{now.strftime('%H%M%S')}-{n}{suffix}.png"
        path = os.path.join(day_dir, name)
        n += 1
    with open(path, "wb") as f:
        f.write(render_canvas())
    last_snapshot_counter = change_counter
    print(f"Snapshot saved: {day}/{name}")
    return f"{day}/{name}"


async def snapshot_task(app):
    """Periodically archive the canvas when it changed."""
    while True:
        await asyncio.sleep(SNAPSHOT_INTERVAL_SEC)
        try:
            if change_counter != last_snapshot_counter and strokes:
                await asyncio.to_thread(save_snapshot)
        except Exception as e:
            print(f"Snapshot failed: {e}")


async def broadcast(data, sender):
    """Send to every client except the sender, concurrently.

    A client that blocks or errors gets dropped instead of stalling the sender.
    """
    targets = [c for c in clients if c is not sender and not c.closed]
    if not targets:
        return

    async def _send(client):
        try:
            await asyncio.wait_for(client.send_bytes(data), timeout=5)
            return True
        except Exception:
            return False

    results = await asyncio.gather(*(_send(c) for c in targets))
    for client, ok in zip(targets, results):
        if not ok:
            clients.discard(client)
            devices.pop(client, None)
            await client.close()


async def send_canvas(ws):
    """Clear + one small message per stroke (keeps every message well under
    the ESP32 WebSocketsClient receive limit)."""
    snapshot = list(strokes)
    await ws.send_bytes(bytes([MSG_CLEAR]))
    for stroke in snapshot:
        await ws.send_bytes(bytes([MSG_STROKE]) + stroke.data)
    return len(snapshot)


async def resync_all():
    """Redraw every screen from the server canvas (after undo/redo)."""
    targets = [c for c in clients if not c.closed]

    async def _send(client):
        try:
            await asyncio.wait_for(send_canvas(client), timeout=10)
            return True
        except Exception:
            return False

    results = await asyncio.gather(*(_send(c) for c in targets))
    for client, ok in zip(targets, results):
        if not ok:
            clients.discard(client)
            devices.pop(client, None)
            await client.close()


DEVICE_ID_RE = re.compile(r"^[0-9a-f]{12}$")


def client_kind(request):
    """Device (ESP32 WebSocketsClient) vs browser, for log readability."""
    if "arduino" in request.headers.get("Sec-WebSocket-Protocol", "").lower():
        return "device"
    return "browser"


async def websocket_handler(request):
    global change_counter
    ws = web.WebSocketResponse(heartbeat=20, protocols=("arduino",))
    await ws.prepare(request)

    clients.add(ws)
    peer = request.headers.get("X-Forwarded-For", request.remote)
    kind = client_kind(request)
    raw_version = request.query.get("v", "")
    version = int(raw_version) if re.fullmatch(r"[1-9][0-9]{0,9}", raw_version) else None
    if version or kind == "device":
        devices[ws] = version
        kind = f"device v{version}" if version else "device (version unknown)"
    raw_id = request.query.get("id", "").lower()
    # Devices send their MAC so undo history survives reconnects; older
    # firmware without one gets a per-connection history.
    author = f"dev-{raw_id}" if DEVICE_ID_RE.match(raw_id) else f"conn-{id(ws):x}"
    print(f"Client connected ({kind}, {peer}, {author}), {len(clients)} total")

    try:
        sent = await send_canvas(ws)
        print(f"Sent sync: {sent} strokes ({kind}, {peer})")
        # Anything appended while we were syncing still has to land.
        for stroke in strokes[sent:]:
            await ws.send_bytes(bytes([MSG_STROKE]) + stroke.data)
    except Exception:
        pass

    try:
        async for msg in ws:
            if msg.type == WSMsgType.BINARY:
                data = msg.data
                if not data:
                    continue
                msg_type = data[0]

                if msg_type in (MSG_STROKE, MSG_STROKE_CONT) and len(data) > 1:
                    stroke_data = bytes(data[1:])
                    add_stroke(author, stroke_data, continues=msg_type == MSG_STROKE_CONT)
                    change_counter += 1
                    print(f"Stroke received: {len(stroke_data)} bytes")
                    # Older clients only know MSG_STROKE.
                    await broadcast(bytes([MSG_STROKE]) + stroke_data, ws)

                elif msg_type == MSG_CLEAR:
                    if strokes:
                        # Keep the artwork before it is wiped.
                        try:
                            await asyncio.to_thread(save_snapshot, "-clear")
                        except Exception as e:
                            print(f"Pre-clear snapshot failed: {e}")
                    clear_strokes(author)
                    change_counter += 1
                    print("Canvas cleared")
                    await broadcast(bytes([MSG_CLEAR]), ws)

                elif msg_type in (MSG_UNDO, MSG_REDO):
                    name = "Undo" if msg_type == MSG_UNDO else "Redo"
                    changed = undo(author) if msg_type == MSG_UNDO else redo(author)
                    print(f"{name} from {author}: {'applied' if changed else 'nothing to do'}")
                    if changed:
                        change_counter += 1
                        await resync_all()

            elif msg.type == WSMsgType.ERROR:
                print(f"WebSocket error: {ws.exception()}")

    finally:
        clients.discard(ws)
        devices.pop(ws, None)
        print(f"Client disconnected ({kind}, {peer}), {len(clients)} total")

    return ws


async def index_handler(request):
    return web.Response(text=HTML_PAGE, content_type='text/html')


# App icons + PWA manifest, served at the root path from ./static next to this file.
STATIC_DIR = Path(__file__).resolve().parent / "static"
ICON_FILES = {
    "favicon.svg": "image/svg+xml",
    "favicon.ico": "image/x-icon",
    "apple-touch-icon.png": "image/png",
    "icon-192.png": "image/png",
    "icon-512.png": "image/png",
    "manifest.webmanifest": "application/manifest+json",
}


def icon_handler(filename, content_type):
    path = STATIC_DIR / filename

    async def handler(request):
        return web.FileResponse(path, headers={"Content-Type": content_type})

    return handler


INSTALL_PAGE = """<!doctype html>
<html lang="en">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Install CYDraw</title>
<link rel="icon" type="image/svg+xml" href="/favicon.svg">
<link rel="icon" href="/favicon.ico" sizes="any">
<link rel="apple-touch-icon" href="/apple-touch-icon.png">
<link rel="manifest" href="/manifest.webmanifest">
<meta name="theme-color" content="#352744">
<script type="module" src="https://unpkg.com/esp-web-tools@10/dist/web/install-button.js"></script>
<h1>Install CYDraw</h1>
<p>Connect your ESP32 CYD with a USB data cable and open this page over HTTPS in Chrome or Edge.</p>
<p>Install the firmware, then use the same button to configure WiFi over USB.</p>
<esp-web-install-button manifest="/install/manifest.json">
  <span slot="unsupported">Use Chrome or Edge on a computer with Web Serial.</span>
  <span slot="not-allowed">Open this page over HTTPS.</span>
</esp-web-install-button>
<p><a href="/">Back to the canvas</a></p>
</html>
"""


async def install_handler(request):
    return web.Response(text=INSTALL_PAGE, content_type="text/html")


def firmware_metadata(request):
    metadata = request.app[FIRMWARE_METADATA]
    if not metadata:
        raise web.HTTPServiceUnavailable(text="Firmware has not been built", headers=NO_CACHE)
    return metadata


async def version_handler(request):
    return web.json_response(firmware_metadata(request), headers=NO_CACHE)


async def devices_handler(request):
    return web.json_response({
        "devices": [version for ws, version in devices.items() if not ws.closed],
        "latest": request.app[FIRMWARE_METADATA].get("version"),
    }, headers=NO_CACHE)


async def firmware_handler(request):
    metadata = firmware_metadata(request)
    for parameter, field in (("v", "version"), ("md5", "md5"), ("size", "size")):
        if parameter in request.query and request.query[parameter] != str(metadata[field]):
            raise web.HTTPConflict(text="Firmware release changed", headers=NO_CACHE)
    return web.FileResponse(request.app[FIRMWARE_DIR] / "firmware.bin",
                            headers={**NO_CACHE, "x-MD5": metadata["md5"]})


async def factory_handler(request):
    firmware_metadata(request)
    return web.FileResponse(request.app[FIRMWARE_DIR] / "firmware-factory.bin", headers=NO_CACHE)


async def manifest_handler(request):
    metadata = firmware_metadata(request)
    return web.json_response({
        "name": "CYDraw",
        "version": str(metadata["version"]),
        "improv": True,
        "new_install_prompt_erase": True,
        "builds": [{
            "chipFamily": "ESP32",
            "parts": [{"path": "/install/firmware-factory.bin", "offset": 0}],
        }],
    }, headers=NO_CACHE)


async def canvas_handler(request):
    png_data = render_canvas()
    return web.Response(body=png_data, content_type='image/png',
                        headers={'Cache-Control': 'no-cache'})


def list_archive():
    """[(day, [name, ...])] newest day and newest file first."""
    days = []
    if not os.path.isdir(ARCHIVE_DIR):
        return days
    for day in sorted(os.listdir(ARCHIVE_DIR), reverse=True):
        if not DATE_RE.match(day):
            continue
        day_dir = os.path.join(ARCHIVE_DIR, day)
        if not os.path.isdir(day_dir):
            continue
        names = sorted(
            (n for n in os.listdir(day_dir) if NAME_RE.match(n)),
            reverse=True,
        )
        if names:
            days.append((day, names))
    return days


ARCHIVE_PAGE = """<!DOCTYPE html>
<html>
<head>
    <title>CYDraw Archive</title>
    <link rel="icon" type="image/svg+xml" href="/favicon.svg">
    <link rel="icon" href="/favicon.ico" sizes="any">
    <link rel="apple-touch-icon" href="/apple-touch-icon.png">
    <link rel="manifest" href="/manifest.webmanifest">
    <meta name="theme-color" content="#352744">
    <style>
        body {{ background: #222; margin: 20px; font-family: sans-serif; color: #fff; }}
        a.back {{ color: #8cf; }}
        h2 {{ color: #aaa; font-size: 14px; margin-top: 24px; }}
        .grid {{ display: flex; flex-wrap: wrap; gap: 8px; }}
        .grid a img {{ width: 160px; border: 1px solid #444; background: #000; }}
    </style>
</head>
<body>
    <a class="back" href="/">&larr; Live canvas</a>
    <h1>CYDraw Archive</h1>
    {body}
</body>
</html>
"""


async def archive_index_handler(request):
    days = list_archive()
    if not days:
        body = "<p>No snapshots yet. Draw something!</p>"
    else:
        parts = []
        for day, names in days:
            parts.append(f"<h2>{day}</h2><div class='grid'>")
            for name in names:
                url = f"/archive/files/{day}/{name}"
                parts.append(
                    f"<a href='{url}'><img src='{url}' "
                    f"loading='lazy' alt='{day} {name}'></a>"
                )
            parts.append("</div>")
        body = "".join(parts)
    return web.Response(text=ARCHIVE_PAGE.format(body=body),
                        content_type='text/html')


async def archive_file_handler(request):
    day = request.match_info["day"]
    name = request.match_info["name"]
    if not DATE_RE.match(day) or not NAME_RE.match(name):
        return web.Response(status=404, text="Not found")
    path = os.path.realpath(os.path.join(ARCHIVE_DIR, day, name))
    if not path.startswith(os.path.realpath(ARCHIVE_DIR) + os.sep):
        return web.Response(status=404, text="Not found")
    if not os.path.isfile(path):
        return web.Response(status=404, text="Not found")
    return web.FileResponse(path, headers={'Cache-Control': 'no-cache'})


HTML_PAGE = """<!DOCTYPE html>
<html>
<head>
    <title>CYDraw Canvas</title>
    <link rel="icon" type="image/svg+xml" href="/favicon.svg">
    <link rel="icon" href="/favicon.ico" sizes="any">
    <link rel="apple-touch-icon" href="/apple-touch-icon.png">
    <link rel="manifest" href="/manifest.webmanifest">
    <meta name="theme-color" content="#352744">
    <style>
        body { background: #222; margin: 20px; font-family: sans-serif; }
        h1 { color: #fff; }
        #status { color: #0f0; margin-bottom: 10px; }
        #status.disconnected { color: #f00; }
        #versions { color: #bbb; font-size: 0.9rem; }
        a.archive { color: #8cf; margin-left: 12px; }
        canvas { border: 1px solid #444; background: #000; }
    </style>
</head>
<body>
    <h1>CYDraw Canvas</h1>
    <div id="status">Connecting...</div>
    <p id="versions" aria-live="polite"></p>
    <a class="archive" href="/archive">Archive</a>
    <a class="archive" href="/install">Install</a>
    <p><canvas id="canvas" width="640" height="424"></canvas></p>
    <script>
        const canvas = document.getElementById('canvas');
        const ctx = canvas.getContext('2d');
        const status = document.getElementById('status');
        const scale = 2;
        let ws;
        let lastMessage = 0;
        let connected = false;

        function rgb565to888(color) {
            const r = ((color >> 11) & 0x1F) << 3;
            const g = ((color >> 5) & 0x3F) << 2;
            const b = (color & 0x1F) << 3;
            return `rgb(${r},${g},${b})`;
        }

        function drawStroke(data, offset) {
            const view = new DataView(data.buffer, data.byteOffset + offset);
            const color = view.getUint16(0, true);
            const brushSize = data[offset + 2];
            const pointCount = view.getUint16(3, true);

            ctx.fillStyle = rgb565to888(color);
            let pos = 5;
            for (let i = 0; i < pointCount; i++) {
                const x = view.getUint16(pos, true) * scale;
                const y = view.getUint16(pos + 2, true) * scale;
                pos += 4;
                ctx.beginPath();
                ctx.arc(x, y, brushSize * scale, 0, Math.PI * 2);
                ctx.fill();
            }
            return offset + 5 + pointCount * 4;
        }

        function connect() {
            const protocol = location.protocol === 'https:' ? 'wss:' : 'ws:';
            ws = new WebSocket(`${protocol}//${location.host}/ws`);
            ws.binaryType = 'arraybuffer';

            ws.onopen = () => {
                connected = true;
                lastMessage = Date.now();
                status.textContent = 'Connected - last message 0s ago';
                status.className = '';
            };

            ws.onclose = () => {
                connected = false;
                status.textContent = 'Disconnected - reconnecting...';
                status.className = 'disconnected';
                setTimeout(connect, 2000);
            };

            ws.onmessage = (event) => {
                lastMessage = Date.now();
                const data = new Uint8Array(event.data);
                const msgType = data[0];

                if (msgType === 0x01) {  // Stroke
                    drawStroke(data, 1);
                } else if (msgType === 0x02) {  // Clear
                    ctx.fillStyle = '#000';
                    ctx.fillRect(0, 0, canvas.width, canvas.height);
                } else if (msgType === 0x03) {  // Full sync (legacy)
                    ctx.fillStyle = '#000';
                    ctx.fillRect(0, 0, canvas.width, canvas.height);
                    let offset = 1;
                    while (offset < data.length) {
                        offset = drawStroke(data, offset);
                    }
                }
            };
        }

        // Watchdog: show message age, force a reconnect if the socket goes
        // silent for a minute (half-open sockets through a proxy can hang).
        setInterval(() => {
            if (!connected) return;
            const age = Math.round((Date.now() - lastMessage) / 1000);
            if (age > 60) {
                status.textContent = 'Silent for 60s - reconnecting...';
                ws.close();
                return;
            }
            status.textContent = `Connected - last message ${age}s ago`;
        }, 1000);

        async function refreshVersions() {
            try {
                const response = await fetch('/devices');
                if (!response.ok) return;
                const {devices, latest} = await response.json();
                const versions = devices.map(version => version ? `v${version}` : 'unknown');
                document.getElementById('versions').textContent =
                    `devices: ${versions.join(', ') || 'none'} · latest: ${latest ? `v${latest}` : 'unavailable'}`;
            } catch (error) {
                console.debug('Could not refresh firmware versions', error);
            }
        }

        connect();
        refreshVersions();
        setInterval(refreshVersions, 5000);
    </script>
</body>
</html>
"""


async def on_startup(app):
    os.makedirs(ARCHIVE_DIR, exist_ok=True)
    directory = Path(os.environ.get("FIRMWARE_DIR", "/app/firmware"))
    app[FIRMWARE_DIR] = directory
    try:
        app[FIRMWARE_METADATA] = json.loads((directory / "firmware.json").read_text())
    except FileNotFoundError:
        app[FIRMWARE_METADATA] = {}
    task = asyncio.create_task(snapshot_task(app))
    app["snapshot_task"] = task


async def on_shutdown(app):
    task = app.get("snapshot_task")
    if task:
        task.cancel()


def create_app():
    app = web.Application()
    app.on_startup.append(on_startup)
    app.on_shutdown.append(on_shutdown)
    app.router.add_get('/', index_handler)
    app.router.add_get('/ws', websocket_handler)
    app.router.add_get('/version', version_handler)
    app.router.add_get('/devices', devices_handler)
    app.router.add_get('/firmware.bin', firmware_handler)
    app.router.add_get('/install', install_handler)
    app.router.add_get('/install/manifest.json', manifest_handler)
    app.router.add_get('/install/firmware-factory.bin', factory_handler)
    app.router.add_get('/canvas.png', canvas_handler)
    app.router.add_get('/archive', archive_index_handler)
    app.router.add_get('/archive/files/{day}/{name}', archive_file_handler)
    for filename, content_type in ICON_FILES.items():
        app.router.add_get(f'/{filename}', icon_handler(filename, content_type))

    return app


def main():
    print(f"CYDraw WebSocket server listening on port {PORT}")
    print(f"  View canvas: http://localhost:{PORT}/")
    print(f"  Archive:     http://localhost:{PORT}/archive")
    print(f"  WebSocket:   ws://localhost:{PORT}/ws")
    print(f"  Snapshots:   {ARCHIVE_DIR}")

    web.run_app(create_app(), host='0.0.0.0', port=PORT, print=None)


if __name__ == "__main__":
    main()
