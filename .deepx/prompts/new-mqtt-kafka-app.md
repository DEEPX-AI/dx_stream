# Prompt: New MQTT/Kafka Broker Application

Create a dx_stream pipeline that publishes inference results to **{broker_type}**.

## Parameters

- **Broker Type**: `{broker_type}` (kafka | mqtt)
- **Broker Host**: `{broker_host}` (e.g., localhost:9092 for Kafka, localhost:1883 for MQTT)
- **Topic**: `{topic}` (e.g., detections)
- **Model**: `{model_name}` (example model from `examples/setup.sh`, or a user .dxnn)
- **Input**: `{input_source}` (file path | usb | rtsp://...)

## Steps

### 1. Compose Broker Pipeline

Read `.deepx/skills/dx-agent-stream-build-mqtt-kafka/SKILL.md` for the broker pattern.

Pipeline: `source → decodebin → dxinfer → [dxtracker →] dxmsgconv → dxmsgbroker`

Key properties:
- DxMsgConv: built-in JSON (`message-interval`, `include-frame`); a user .so only for a custom format
- DxMsgBroker: `broker-name={broker_type}`, `conn-info={broker_host}`, `topic={topic}`, optional `config` file

### 2. Create Producer Pipeline Script

Create `dx-agent-dev/<session_id>/run_broker_{broker_type}.sh`:
- Model auto-download
- Broker connection configuration
- Pipeline execution with `-e` flag

### 3. Create Consumer/Subscriber

For Kafka: Python script using `kafka-python`
For MQTT: Python script using `paho-mqtt`

### 4. Validate

```bash
# Verify broker is running
# Kafka: docker ps | grep kafka
# MQTT: systemctl status mosquitto

# Run producer pipeline
bash dx-agent-dev/<session_id>/run_broker_{broker_type}.sh

# Run consumer (in separate terminal)
python3 consumer_{broker_type}.py {broker_host} {topic}
```

## Deliverables

- [ ] Producer pipeline script (run_broker_*.sh)
- [ ] Consumer/subscriber Python script
- [ ] Broker configuration file (if non-default settings)
- [ ] Run instructions
