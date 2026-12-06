## Project Structure

```text
.
├── iot_monitor.c       # Complete C application (MQTT, cJSON, alerts, summary, unit tests)
├── Makefile            # Builds iot_monitor (-Wall -Wextra -Werror) and runs unit tests
├── README.md           # Setup, build, usage, and testing instructions
└── mqtt_simulator.py   # Reference Python simulator
```

## Required Dependencies

`make`, Mosquitto broker/clients, `libmosquitto`, `cJSON`, and Python tools:

```bash
sudo apt update
sudo apt install -y build-essential mosquitto mosquitto-clients libmosquitto-dev libcjson-dev python3-full python3-venv
```

## Build Instructions

Compile the C application with `make` (compiles cleanly with `-Wall -Wextra -Werror`):

```bash
make
```

Run the built-in JSON parsing and telemetry validation unit tests (no broker required):

```bash
make test
```

Remove the compiled binary:

```bash
make clean
```

## Usage

```text
./iot_monitor [OPTIONS]

Options:
  -H HOST   MQTT broker hostname or IP address (default: localhost)
  -P PORT   MQTT broker port (default: 1883)
  -o FILE   Optional file for logging received messages and alerts
  -q QOS    MQTT QoS level: 0 or 1 (default: 0)
  -T TEMP   High temperature alert threshold in C (default: 30.0)
  -M HUM    High humidity alert threshold in % (default: 80.0)
  -B BAT    Low battery alert threshold in % (default: 20)
  -t SEC    Offline timeout in seconds, 0 to disable (default: 10)
  -s SEC    Summary display interval in seconds, 0 to disable (default: 10)
  -u        Run built-in JSON parsing/validation unit tests and exit
  -h        Display this help message and exit
```

### Examples

Connect to the default local broker (`localhost:1883`):

```bash
./iot_monitor
```

Use MQTT QoS 1, custom alert thresholds, and a log file:

```bash
./iot_monitor -H localhost -P 1883 -q 1 -T 28.0 -M 75.0 -B 25 -o monitor.log
```

Use a 6-second offline timeout and print a device summary every 15 seconds:

```bash
./iot_monitor -t 6 -s 15
```

## Running the Python Simulator

```bash
python3 -m venv venv
source venv/bin/activate
pip install "paho-mqtt>=2.0"
python mqtt_simulator.py
```

## MQTT Topic Structure and Message Format

### Incoming Telemetry

- **Subscription topic:** `iot/devices/+/telemetry`
- **Device topic:** `iot/devices/<device_id>/telemetry`
- **Payload format:**

```json
{
  "device_id": "sensor_01",
  "temperature": 24.5,
  "humidity": 56.2,
  "battery": 85,
  "timestamp": 1794301200
}
```

### Outgoing Alerts

- **Alert topic:** `iot/devices/<device_id>/alert`
- **Default alert thresholds (configurable via `-T`, `-M`, `-B`):**
  - `HIGH_TEMPERATURE`: `temperature > 30.0` °C
  - `HIGH_HUMIDITY`: `humidity > 80.0` %
  - `LOW_BATTERY`: `battery < 20` %
- **Payload format:**

```json
{
  "device_id": "sensor_01",
  "alert": "LOW_BATTERY",
  "value": 15,
  "timestamp": 1794301200
}
```

## Testing Instructions

1. **Unit tests (JSON parsing & validation):**
   ```bash
   make test
   ```
2. **End-to-end MQTT tests** — open three terminals (with Mosquitto running):
   - **Terminal 1 — Start the C monitor:**
     ```bash
     ./iot_monitor -H localhost -P 1883 -q 1 -o monitor.log
     ```
   - **Terminal 2 — Watch published alerts:**
     ```bash
     mosquitto_sub -h localhost -t 'iot/devices/+/alert' -v
     ```
   - **Terminal 3 — Run the simulator or manual test messages:**
     - **Multiple devices, summary, and elapsed time:** run `python mqtt_simulator.py` and verify readings from `sensor_01`, `sensor_02`, and `sensor_03` appear in Terminal 1 along with the periodic device summary table showing elapsed time since each device's last message.
     - **Offline detection:** stop `mqtt_simulator.py` with `Ctrl+C` and wait 10 seconds to verify Terminal 1 flags the devices as `OFFLINE`.
     - **High temperature alert:**
       ```bash
       mosquitto_pub -h localhost -t 'iot/devices/test_01/telemetry' \
         -m '{"device_id":"test_01","temperature":35.5,"humidity":50.0,"battery":80,"timestamp":1794301200}'
       ```
     - **High humidity alert:**
       ```bash
       mosquitto_pub -h localhost -t 'iot/devices/test_01/telemetry' \
         -m '{"device_id":"test_01","temperature":22.0,"humidity":88.5,"battery":80,"timestamp":1794301200}'
       ```
     - **Low battery alert:**
       ```bash
       mosquitto_pub -h localhost -t 'iot/devices/test_01/telemetry' \
         -m '{"device_id":"test_01","temperature":22.0,"humidity":50.0,"battery":12,"timestamp":1794301200}'
       ```
     - **Malformed JSON handling:**
       ```bash
       mosquitto_pub -h localhost -t 'iot/devices/test_01/telemetry' -m '{bad json'
       mosquitto_pub -h localhost -t 'iot/devices/test_01/telemetry' -m '{"device_id":"test_01"}'
       ```
     - **Broker disconnection and reconnection:**
       ```bash
       sudo systemctl restart mosquitto
       ```
     - **Graceful shutdown:** Press `Ctrl+C` in Terminal 1 and verify it prints the final device summary, disconnects cleanly, frees resources, and exits with status 0.

## Known Limitations

- Connects without TLS or username/password authentication (suitable for a local development broker).
- Device state is stored in memory only and resets when the application restarts.
- Offline detection relies on local system wall-clock time (`time(NULL)`).
