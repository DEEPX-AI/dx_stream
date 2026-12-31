---
name: dx-agent-stream-build-mqtt-kafka
description: Build MQTT/Kafka broker application
---

<!-- AUTO-GENERATED from .deepx/ — DO NOT EDIT DIRECTLY -->
<!-- Source: .deepx/skills/dx-agent-stream-build-mqtt-kafka/SKILL.md -->
<!-- Run: dx-agent-gen generate -->

# Skill: Build MQTT/Kafka Broker Application

> **This skill document is sufficient.** Read this FIRST before exploring source code.

## Overview

Build a dx_stream pipeline that publishes inference results to an external message
broker (Kafka or MQTT) using the `dxmsgconv` and `dxmsgbroker` elements.

## Output Isolation (MUST FOLLOW)

All AI-generated broker pipeline applications MUST be created under `dx-agent-dev/`,
NOT in production directories. This prevents accidental modification of existing pipelines.

### Session Directory

```
dx-agent-dev/<YYYYMMDD-HHMMSS>_<model>_broker/
├── session.json          # Build metadata
├── README.md             # How to run this pipeline
├── run_kafka_producer.sh # Kafka producer pipeline script
├── run_mqtt_publisher.sh # MQTT publisher pipeline script
├── kafka_consumer.py     # Python Kafka consumer (optional)
├── mqtt_subscriber.py    # Python MQTT subscriber (optional)
└── config/               # Optional broker configs (copy of /etc/dxstream/broker_*.cfg)
    ├── broker_kafka.cfg
    └── broker_mqtt.cfg
```

### session.json Template

```json
{
  "session_id": "<YYYYMMDD-HHMMSS>_<model>_broker",
  "created_at": "<ISO 8601 timestamp>",
  "model": "<model_name>",
  "pipeline_category": "broker",
  "broker_type": "<kafka|mqtt>",
  "status": "complete",
  "notes": "<any relevant notes>"
}
```

### When to Use Production Path

Only create files in production directories when the user EXPLICITLY says:
- "Add this to the production codebase"
- "Create this in the examples directory"
- "Make this a permanent addition"

Default behavior: ALWAYS use `dx-agent-dev/`.

## Usage

Invoke with `/dx-agent-stream-build-mqtt-kafka` or ask the dx-stream-builder agent
to build a broker pipeline. Specify whether you need Kafka or MQTT, and
provide the topic name and broker address.

## Pipeline Pattern

```
source → decodebin → dxinfer [→ dxtracker] → dxmsgconv → dxmsgbroker
```

Key points:
- `dxmsgconv` MUST precede `dxmsgbroker` (converts metadata to JSON)
- `dxmsgbroker` is a terminal element (no src pad)
- No `dxosd` or display sink needed (headless broker pipeline)
- Use `-e` flag with gst-launch-1.0 for clean EOS handling (pending messages are sent for up to 10 s)
- `conn-info` (`host:port`) and `topic` are required; `config` is optional
- Needs `libmosquitto1` (MQTT) or `librdkafka1` (Kafka)

---

## Kafka Producer Pipeline

### Shell Script

```bash
#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DX_STREAM_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ASSETS="$DX_STREAM_ROOT/examples/assets"

# Model auto-download
MODEL_NAME="ssd-mobilenetv2-lite_300x300.dxnn"
MODEL_PATH="$ASSETS/models/$MODEL_NAME"
if [ ! -f "$MODEL_PATH" ]; then
    echo "[INFO] $MODEL_NAME not found. Downloading..."
    "$DX_STREAM_ROOT/examples/setup.sh"
    if [ ! -f "$MODEL_PATH" ]; then
        echo "[ERROR] Failed to download $MODEL_NAME"
        exit 1
    fi
fi

# Kafka broker configuration
KAFKA_BROKER="${KAFKA_BROKER:-localhost:9092}"
KAFKA_TOPIC="${KAFKA_TOPIC:-detections}"

INPUT_VIDEO="${1:-$ASSETS/videos/cctv-city-road.mov}"

gst-launch-1.0 -e \
    filesrc location="$INPUT_VIDEO" ! decodebin ! \
    dxinfer model-path="$MODEL_PATH" keep-ratio=false \
        library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
    dxtracker ! \
    dxmsgconv ! \
    dxmsgbroker broker-name=kafka conn-info=$KAFKA_BROKER topic=$KAFKA_TOPIC \
        config=/etc/dxstream/broker_kafka.cfg
```

### Python Kafka Consumer

```python
#!/usr/bin/env python3
"""Kafka consumer for dx_stream inference results."""

import json
import logging
import signal
import sys

from kafka import KafkaConsumer

logger = logging.getLogger(__name__)


def main():
    broker = sys.argv[1] if len(sys.argv) > 1 else 'localhost:9092'
    topic = sys.argv[2] if len(sys.argv) > 2 else 'detections'

    logger.info("Connecting to Kafka broker: %s, topic: %s", broker, topic)

    consumer = KafkaConsumer(
        topic,
        bootstrap_servers=broker,
        value_deserializer=lambda m: json.loads(m.decode('utf-8')),
        auto_offset_reset='latest',
        group_id='dx-stream-consumer'
    )

    def signal_handler(sig, frame):
        logger.info("Shutting down consumer...")
        consumer.close()
        sys.exit(0)

    signal.signal(signal.SIGINT, signal_handler)

    logger.info("Listening for messages...")
    for message in consumer:
        data = message.value
        objects = data.get('objects', [])

        logger.info("stream=%s seq=%s detections=%d",
                    data.get('streamId'), data.get('seqId'), len(objects))
        for item in objects:
            obj = item.get('object', {})
            box = obj.get('box', {})
            logger.info("  %s conf=%.2f track=%s box=(%.0f,%.0f,%.0f,%.0f)",
                        obj.get('name', obj.get('label_id')),
                        obj.get('confidence', 0), obj.get('track_id'),
                        box.get('startX', 0), box.get('startY', 0),
                        box.get('endX', 0), box.get('endY', 0))


if __name__ == '__main__':
    logging.basicConfig(
        level=logging.INFO,
        format='%(asctime)s [%(levelname)s] %(message)s')
    main()
```

---

## MQTT Publisher Pipeline

### Shell Script

```bash
#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DX_STREAM_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ASSETS="$DX_STREAM_ROOT/examples/assets"

# Model auto-download
MODEL_NAME="ssd-mobilenetv2-lite_300x300.dxnn"
MODEL_PATH="$ASSETS/models/$MODEL_NAME"
if [ ! -f "$MODEL_PATH" ]; then
    echo "[INFO] $MODEL_NAME not found. Downloading..."
    "$DX_STREAM_ROOT/examples/setup.sh"
    if [ ! -f "$MODEL_PATH" ]; then
        echo "[ERROR] Failed to download $MODEL_NAME"
        exit 1
    fi
fi

# MQTT broker configuration
MQTT_BROKER="${MQTT_BROKER:-localhost:1883}"
MQTT_TOPIC="${MQTT_TOPIC:-detections}"

INPUT_VIDEO="${1:-$ASSETS/videos/cctv-city-road.mov}"

gst-launch-1.0 -e \
    filesrc location="$INPUT_VIDEO" ! decodebin ! \
    dxinfer model-path="$MODEL_PATH" keep-ratio=false \
        library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
    dxtracker ! \
    dxmsgconv ! \
    dxmsgbroker broker-name=mqtt conn-info=$MQTT_BROKER topic=$MQTT_TOPIC
```

### Python MQTT Subscriber

```python
#!/usr/bin/env python3
"""MQTT subscriber for dx_stream inference results."""

import json
import logging
import sys

import paho.mqtt.client as mqtt

logger = logging.getLogger(__name__)


def on_connect(client, userdata, flags, rc):
    if rc == 0:
        logger.info("Connected to MQTT broker")
        client.subscribe(userdata['topic'])
        logger.info("Subscribed to topic: %s", userdata['topic'])
    else:
        logger.error("Connection failed with code: %d", rc)


def on_message(client, userdata, msg):
    try:
        data = json.loads(msg.payload.decode('utf-8'))
        objects = data.get('objects', [])

        logger.info("stream=%s seq=%s detections=%d",
                    data.get('streamId'), data.get('seqId'), len(objects))
        for item in objects:
            obj = item.get('object', {})
            box = obj.get('box', {})
            logger.info("  %s conf=%.2f track=%s box=(%.0f,%.0f,%.0f,%.0f)",
                        obj.get('name', obj.get('label_id')),
                        obj.get('confidence', 0), obj.get('track_id'),
                        box.get('startX', 0), box.get('startY', 0),
                        box.get('endX', 0), box.get('endY', 0))
    except json.JSONDecodeError as e:
        logger.error("Failed to parse message: %s", e)


def main():
    broker_host = sys.argv[1] if len(sys.argv) > 1 else 'localhost'
    broker_port = int(sys.argv[2]) if len(sys.argv) > 2 else 1883
    topic = sys.argv[3] if len(sys.argv) > 3 else 'detections'

    client = mqtt.Client()
    client.user_data_set({'topic': topic})
    client.on_connect = on_connect
    client.on_message = on_message

    logger.info("Connecting to %s:%d", broker_host, broker_port)
    client.connect(broker_host, broker_port, keepalive=60)

    try:
        client.loop_forever()
    except KeyboardInterrupt:
        logger.info("Shutting down...")
        client.disconnect()


if __name__ == '__main__':
    logging.basicConfig(
        level=logging.INFO,
        format='%(asctime)s [%(levelname)s] %(message)s')
    main()
```

---

## JSON Message Format

`dxmsgconv` default JSON (one message per frame; full table in `docs/source/docs/Elements/`
message format section, internal repository only):

```json
{
    "streamId": 0,
    "seqId": 42,
    "width": 1920,
    "height": 1080,
    "objects": [
        {"object": {"label_id": 14, "track_id": 3, "inference_id": 0, "confidence": 0.92,
                    "name": "person",
                    "box": {"startX": 100, "startY": 150, "endX": 180, "endY": 350}}}
    ],
    "captureTime": "2026-01-01T00:00:00.000Z"
}
```

- `frameData` (base64 JPEG) only with `dxmsgconv include-frame=true`; `message-interval=N`
  sends every N-th frame per stream.
- `captureTime` only when the buffer has a reference timestamp
  (`rtspsrc add-reference-timestamp-meta=true`, GStreamer 1.22+).
- A different format needs a user .so (`dxmsgconv library-file-path=... config-file-path=...`,
  `dxs_msgconv_entry`, `docs/source/docs/04_Writing_Your_Own_Application.md`, internal repository only). There is no `msgconv_config.json`.

---

## Configuration Files

`config` is optional. Templates with every key commented: `/etc/dxstream/broker_mqtt.cfg`
and `/etc/dxstream/broker_kafka.cfg` (deb; source install:
`/opt/deepx/stream/etc/dxstream/`). Format is `key = value`; an unknown key is a start error.

```ini
# broker_mqtt.cfg (example)
keepalive = 60
# username/password need tls_enable = true (or allow_plaintext_auth = true)
```

```ini
# broker_kafka.cfg
[kafka]
message.max.bytes = 10485760
```

While the broker is down, up to 50 MB (`queue.buffering.max.kbytes = 51200`) is kept and
sent on reconnect; beyond that new messages are dropped (WARNING at most every 10 s).
Connection failures are WARNINGs; the pipeline keeps PLAYING and reconnects.

---

## Prerequisites

### Kafka

```bash
# Install Kafka (or use Docker)
docker run -d --name kafka \
    -p 9092:9092 \
    -e KAFKA_ADVERTISED_LISTENERS=PLAINTEXT://localhost:9092 \
    confluentinc/cp-kafka:latest

# Python consumer dependency
pip install kafka-python
```

### MQTT

```bash
# Install Mosquitto broker
sudo apt install mosquitto mosquitto-clients

# Start broker
sudo systemctl start mosquitto

# Python subscriber dependency
pip install paho-mqtt
```
