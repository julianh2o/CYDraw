# CYDraw

A collaborative drawing app for the ESP32 Cheap Yellow Display (CYD). Multiple devices draw on a shared canvas that syncs through a central server.

## Features

- Touch drawing with interpolated strokes, multiple brush sizes and colors
- Real-time sync between multiple CYD devices
- Web viewer at `http://<server>:8080/`
- Clear canvas syncs across all devices
- Long strokes are thinned and split into chunks instead of being truncated
- Strokes drawn while the device is offline are queued on the device and sent on reconnect
- Snapshot archive: the canvas is periodically saved to disk and browsable at `/archive`

## Server Setup

### Docker (recommended)

```bash
docker run -p 8080:8080 -v cydraw-data:/data julianh2o/cydraw:latest
```

Or with docker-compose, create a `docker-compose.yml`:

```yaml
services:
  cydraw:
    image: julianh2o/cydraw:latest
    ports:
      - "8080:8080"
    volumes:
      - cydraw-data:/data
    restart: unless-stopped

volumes:
  cydraw-data:
```

Then run:

```bash
docker compose up -d
```

The `/data` volume stores the snapshot archive (`/data/archive/YYYY-MM-DD/HHMMSS.png`, UTC). The canvas itself stays in memory only: a snapshot is written once a minute when something changed, and one right before every clear. Browse them at `http://<server>:8080/archive`.

### Python (alternative)

```bash
cd src/server
pip install -r requirements.txt
python server.py
```

Set `ARCHIVE_DIR` to change where snapshots are written (default `/data/archive`).

## CYD Firmware Setup

1. Install [PlatformIO](https://platformio.org/)

2. Create config from template:
   ```bash
   cp src/config.example.h src/config.h
   ```

3. Edit `src/config.h` with your WiFi and server details

4. Build and upload:
   ```bash
   pio run -t upload
   ```

## Building the Docker Image

```bash
docker build -t julianh2o/cydraw:latest ./src/server
docker push julianh2o/cydraw:latest
```
