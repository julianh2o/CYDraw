#!/usr/bin/env python3
"""Simple HTTP server to receive and serve stroke data for CYDraw."""

import io
import struct
from http.server import HTTPServer, BaseHTTPRequestHandler
from urllib.parse import urlparse, parse_qs

from PIL import Image, ImageDraw

PORT = 8080
CANVAS_WIDTH = 320
CANVAS_HEIGHT = 212  # Excludes toolbar

HEADER_FORMAT = "<HBH"
HEADER_SIZE = struct.calcsize(HEADER_FORMAT)
VERSION_FORMAT = "<I"

strokes = []
current_version = 0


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

    for _, data in strokes:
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
            # Draw filled circle
            draw.ellipse(
                [x - brush_size, y - brush_size, x + brush_size, y + brush_size],
                fill=rgb
            )

    buf = io.BytesIO()
    img.save(buf, format="PNG")
    return buf.getvalue()


HTML_PAGE = b"""<!DOCTYPE html>
<html>
<head>
    <title>CYDraw Canvas</title>
    <style>
        body { background: #222; margin: 20px; font-family: sans-serif; }
        h1 { color: #fff; }
        img { border: 1px solid #444; }
    </style>
</head>
<body>
    <h1>CYDraw Canvas</h1>
    <img id="canvas" src="/canvas.png" width="640" height="424">
    <script>
        setInterval(() => {
            document.getElementById('canvas').src = '/canvas.png?' + Date.now();
        }, 2000);
    </script>
</body>
</html>
"""


class StrokeHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        global current_version

        parsed = urlparse(self.path)
        path = parsed.path

        if path == "/":
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", len(HTML_PAGE))
            self.end_headers()
            self.wfile.write(HTML_PAGE)
            return

        if path == "/canvas.png":
            png_data = render_canvas()
            self.send_response(200)
            self.send_header("Content-Type", "image/png")
            self.send_header("Content-Length", len(png_data))
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            self.wfile.write(png_data)
            return

        if path == "/strokes":
            params = parse_qs(parsed.query)
            since = int(params.get("since", [0])[0])

            new_data = bytearray()
            for version, data in strokes:
                if version > since:
                    new_data.extend(data)

            response = struct.pack(VERSION_FORMAT, current_version) + new_data

            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", len(response))
            self.end_headers()
            self.wfile.write(response)

            if new_data:
                print(f"Sync: sent {len(new_data)} bytes (since v{since}, now v{current_version})")
            return

        self.send_error(404)

    def do_POST(self):
        global current_version

        if self.path != "/strokes":
            self.send_error(404)
            return

        content_length = int(self.headers.get("Content-Length", 0))
        if content_length < HEADER_SIZE:
            self.send_error(400, "Payload too small")
            return

        data = self.rfile.read(content_length)

        color, brush_size, point_count = struct.unpack(HEADER_FORMAT, data[:HEADER_SIZE])
        expected_size = HEADER_SIZE + (point_count * 4)
        if len(data) != expected_size:
            self.send_error(400, f"Expected {expected_size} bytes, got {len(data)}")
            return

        current_version += 1
        strokes.append((current_version, bytes(data)))

        print(f"Stroke: color=0x{color:04X}, brush={brush_size}, points={point_count} (v{current_version})")

        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.end_headers()
        self.wfile.write(b"OK")

    def do_DELETE(self):
        global current_version, strokes

        if self.path != "/strokes":
            self.send_error(404)
            return

        strokes.clear()
        current_version += 1
        print(f"Canvas cleared (v{current_version})")

        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.end_headers()
        self.wfile.write(b"OK")

    def log_message(self, format, *args):
        pass


def main():
    server = HTTPServer(("0.0.0.0", PORT), StrokeHandler)
    print(f"CYDraw server listening on port {PORT}")
    print(f"  View canvas: http://localhost:{PORT}/")
    print("  GET  /strokes[?since=N] - fetch strokes")
    print("  POST /strokes - add strokes")
    print("  DELETE /strokes - clear canvas")
    server.serve_forever()


if __name__ == "__main__":
    main()
