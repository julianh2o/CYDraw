FROM python:3.12-slim AS firmware

WORKDIR /build
RUN apt-get update && apt-get install -y --no-install-recommends git \
    && rm -rf /var/lib/apt/lists/* \
    && pip install --no-cache-dir platformio==6.1.19
COPY platformio.ini ./
RUN pio pkg install -e cyd
COPY FIRMWARE_VERSION ./
COPY scripts/version.py scripts/package_firmware.py scripts/
COPY src/*.cpp src/*.h src/
RUN pio run -e cyd && python scripts/package_firmware.py /firmware

FROM python:3.12-slim

WORKDIR /app
ENV PYTHONUNBUFFERED=1

COPY src/server/requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt

COPY src/server/server.py .
COPY src/server/static/ ./static/
COPY --from=firmware /firmware/ /app/firmware/

RUN mkdir -p /data/archive

EXPOSE 8080

CMD ["python", "server.py"]
