FROM python:3.12-slim

# bleak needs BlueZ D-Bus access on the host; container must run with
# --net=host and the host D-Bus socket mounted (see docker-compose.yml).
RUN apt-get update && apt-get install -y --no-install-recommends \
        bluez dbus \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt
COPY ggs_mqtt_bridge.py .

CMD ["python", "-u", "ggs_mqtt_bridge.py"]
