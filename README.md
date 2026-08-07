# CYDraw

A collaborative drawing app for the ESP32 Cheap Yellow Display (CYD). Multiple devices draw on a shared canvas that syncs through a central server.

## Features

- Touch drawing with interpolated strokes, multiple brush sizes and colors
- Real-time sync between multiple CYD devices
- Web viewer at `http://<server>:8080/`
- Clear canvas syncs across all devices

## Server Setup

### Docker (recommended)

```bash
docker run -p 8080:8080 julianh2o/cydraw:latest
```

Or with docker-compose, create a `docker-compose.yml`:

```yaml
services:
  cydraw:
    image: julianh2o/cydraw:latest
    ports:
      - "8080:8080"
    restart: unless-stopped
```

Then run:

```bash
docker compose up -d
```

### Python (alternative)

```bash
cd src/server
pip install -r requirements.txt
python server.py
```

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
