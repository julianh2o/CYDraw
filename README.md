# CYDraw

A collaborative drawing app for the ESP32 Cheap Yellow Display (CYD). Multiple devices draw on a shared canvas that syncs through a central server.

## Features

- Touch drawing with interpolated strokes, multiple brush sizes and colors (black works as an eraser on the black canvas)
- Undo and redo buttons. By default the canvas has one shared history: undo takes back the latest stroke or clear, whoever made it. A long stroke undoes as one piece. Set `UNDO_SCOPE=device` on the server so each device undoes only its own strokes and clears (the device sends its MAC as `id`, so its history survives reconnects)
- Real-time sync between multiple CYD devices
- Web viewer at `http://<server>:8080/`
- Tap the trash can to see “Clear for everyone?” in the toolbar. Cancel keeps the drawing; Clear erases the shared canvas on all devices.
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

### Tests

```bash
cd src/server
pip install -r requirements.txt pytest
pytest -q
```

### Python (alternative)

```bash
cd src/server
pip install -r requirements.txt
python server.py
```

Set `ARCHIVE_DIR` to change where snapshots are written (default `/data/archive`).

## CYD firmware and WiFi setup

1. Open [the CYDraw installer](https://cydraw.bawdyshop.space/install) in desktop Chrome or Edge. Use a USB data cable and select the CYD's serial port.
2. Install the firmware over USB. Existing devices need this once to switch to the dual-slot partition table. Choose the erase option for this migration.
3. Use the install button's WiFi setup option to choose your network. You can also use the [Improv Bluetooth installer](https://www.improv-wifi.com/) from Chrome on Android while the CYD is waiting for WiFi setup. USB provisioning stays available after setup.

WiFi credentials live in ESP32 NVS and survive OTA updates. The display shows its firmware version during boot. The web viewer lists connected device versions and the latest release. Devices check for updates once a minute and install newer firmware after at least 30 seconds without a touch and once queued strokes have been sent.

### Local firmware build

With PlatformIO installed, run `pio run` to build or `pio run -t upload` to flash over USB. The default server is `https://cydraw.bawdyshop.space`. To point a build at a different server, add a flag such as `-DSERVER_URL='"https://your-server.example"'` to `build_flags` in `platformio.ini`.

## Building and releasing

Build from the repository root so Docker can compile and package the firmware:

```bash
docker compose build
```

The image includes the OTA binary, the factory USB installer image, and version metadata. When running the server directly with Python, set `FIRMWARE_DIR` to the directory containing those three files to enable firmware downloads.

For the initial v1 rollout, build and publish the Docker image from the repository root, then deploy it from your fairgrounds-infra checkout:

```bash
docker build --platform linux/amd64 -f src/server/Dockerfile -t julianh2o/cydraw:v1 -t julianh2o/cydraw:latest .
docker push julianh2o/cydraw:v1
docker push julianh2o/cydraw:latest
```

Run `./run services deploy cydraw` in fairgrounds-infra. Confirm the live `/version` endpoint reports 1, then flash and provision a device over USB. To test Bluetooth, erase the device's flash, reinstall the factory image, and provision with the Bluetooth installer.

For subsequent releases, run `scripts/release.sh` from a clean checkout of `main`. Set `FAIRGROUNDS_INFRA_DIR` if the checkout isn't at `../fairgrounds-infra`. The script increments `FIRMWARE_VERSION`, commits and tags the release, builds and pushes both Docker tags, pushes the Git commit and tag, and deploys CYDraw. It reverts the local bump and tag if the image build fails. After releasing v2, leave a v1 device idle and check that its progress screen, boot version, and viewer version line agree. The serial log shows free heap at the start of OTA.

To roll back, release the previous firmware code with a new, higher integer version.
