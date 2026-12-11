from pathlib import Path

Import("env")

version = int((Path(env.subst("$PROJECT_DIR")) / "FIRMWARE_VERSION").read_text())
if not 0 < version <= 2147483647:
    raise ValueError("FIRMWARE_VERSION must be a positive 32-bit signed integer")
env.Append(CPPDEFINES=[("FW_VERSION", version)])
