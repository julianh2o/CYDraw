#!/usr/bin/env python3
"""WebSocket server for CYDraw collaborative drawing."""

import asyncio
import io
import struct
from aiohttp import web, WSMsgType

from PIL import Image, ImageDraw

PORT = 8080
CANVAS_WIDTH = 320
CANVAS_HEIGHT = 212  # Excludes toolbar

# Message types
MSG_STROKE = 0x01
MSG_CLEAR = 0x02
MSG_SYNC = 0x03

strokes = []
clients = set()


def rgb565_to_rgb888(color):
    """Convert RGB565 to RGB888 tuple."""
    r = ((color >> 11) & 0x1F) << 3
    g = ((color >> 5) & 0x3F) << 2
    b = (color & 0x1F) << 3
    return (r, g, b)


def render_canvas():
    """Render all strokes to a PNG image."""
    img = Image.new("RGB", (CANVAS_WIDTH, CANVAS_HEIGHT), (0, 0, 0))
    draw = ImageDraw.Draw(img)

    for data in strokes:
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


HTML_PAGE = """<!DOCTYPE html>
<html>
<head>
    <title>CYDraw Canvas</title>
    <style>
        body { background: #222; margin: 20px; font-family: sans-serif; }
        h1 { color: #fff; }
        #status { color: #0f0; margin-bottom: 10px; }
        #status.disconnected { color: #f00; }
        canvas { border: 1px solid #444; background: #000; }
    </style>
</head>
<body>
    <h1>CYDraw Canvas</h1>
    <div id="status">Connecting...</div>
    <canvas id="canvas" width="640" height="424"></canvas>
    <script>
        const canvas = document.getElementById('canvas');
        const ctx = canvas.getContext('2d');
        const status = document.getElementById('status');
        const scale = 2;
        let ws;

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
                status.textContent = 'Connected';
                status.className = '';
            };

            ws.onclose = () => {
                status.textContent = 'Disconnected - reconnecting...';
                status.className = 'disconnected';
                setTimeout(connect, 2000);
            };

            ws.onmessage = (event) => {
                const data = new Uint8Array(event.data);
                const msgType = data[0];

                if (msgType === 0x01) {  // Stroke
                    drawStroke(data, 1);
                } else if (msgType === 0x02) {  // Clear
                    ctx.fillStyle = '#000';
                    ctx.fillRect(0, 0, canvas.width, canvas.height);
                } else if (msgType === 0x03) {  // Full sync
                    ctx.fillStyle = '#000';
                    ctx.fillRect(0, 0, canvas.width, canvas.height);
                    let offset = 1;
                    while (offset < data.length) {
                        offset = drawStroke(data, offset);
                    }
                }
            };
        }

        connect();
    </script>
</body>
</html>
"""


async def websocket_handler(request):
    ws = web.WebSocketResponse()
    await ws.prepare(request)

    clients.add(ws)
    print(f"Client connected ({len(clients)} total)")

    # Send full sync to new client
    if strokes:
        sync_data = bytearray([MSG_SYNC])
        for stroke in strokes:
            sync_data.extend(stroke)
        await ws.send_bytes(bytes(sync_data))
        print(f"Sent sync: {len(strokes)} strokes")

    try:
        async for msg in ws:
            if msg.type == WSMsgType.BINARY:
                data = msg.data
                msg_type = data[0]

                if msg_type == MSG_STROKE:
                    stroke_data = data[1:]
                    strokes.append(bytes(stroke_data))
                    print(f"Stroke received: {len(stroke_data)} bytes")

                    # Broadcast to all other clients
                    for client in clients:
                        if client != ws and not client.closed:
                            try:
                                await client.send_bytes(data)
                            except Exception:
                                pass

                elif msg_type == MSG_CLEAR:
                    strokes.clear()
                    print("Canvas cleared")

                    # Broadcast clear to all other clients
                    for client in clients:
                        if client != ws and not client.closed:
                            try:
                                await client.send_bytes(bytes([MSG_CLEAR]))
                            except Exception:
                                pass

            elif msg.type == WSMsgType.ERROR:
                print(f"WebSocket error: {ws.exception()}")

    finally:
        clients.discard(ws)
        print(f"Client disconnected ({len(clients)} total)")

    return ws


async def index_handler(request):
    return web.Response(text=HTML_PAGE, content_type='text/html')


async def canvas_handler(request):
    png_data = render_canvas()
    return web.Response(body=png_data, content_type='image/png',
                        headers={'Cache-Control': 'no-cache'})


def main():
    app = web.Application()
    app.router.add_get('/', index_handler)
    app.router.add_get('/ws', websocket_handler)
    app.router.add_get('/canvas.png', canvas_handler)

    print(f"CYDraw WebSocket server listening on port {PORT}")
    print(f"  View canvas: http://localhost:{PORT}/")
    print(f"  WebSocket:   ws://localhost:{PORT}/ws")

    web.run_app(app, host='0.0.0.0', port=PORT, print=None)


if __name__ == "__main__":
    main()
