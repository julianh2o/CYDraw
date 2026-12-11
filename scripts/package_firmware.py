"""Package the OTA image and a full-flash image from a PlatformIO build."""

import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys

build = Path(".pio/build/cyd")
output = Path(sys.argv[1]).resolve()
output.mkdir(parents=True, exist_ok=True)
app = build / "firmware.bin"
packages = Path.home() / ".platformio/packages"
boot_app = packages / "framework-arduinoespressif32/tools/partitions/boot_app0.bin"
subprocess.run([
    sys.executable, str(packages / "tool-esptoolpy/esptool.py"),
    "--chip", "esp32", "merge_bin", "-o", str(output / "firmware-factory.bin"),
    "--flash_mode", "dio", "--flash_freq", "40m", "--flash_size", "4MB",
    "0x1000", str(build / "bootloader.bin"),
    "0x8000", str(build / "partitions.bin"),
    "0xe000", str(boot_app),
    "0x10000", str(app),
], check=True)
shutil.copyfile(app, output / "firmware.bin")
(output / "firmware.json").write_text(json.dumps({
    "version": int(Path("FIRMWARE_VERSION").read_text()),
    "size": app.stat().st_size,
    "md5": hashlib.md5(app.read_bytes()).hexdigest(),
}) + "\n")
