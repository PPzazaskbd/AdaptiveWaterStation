# Adaptive Water Station message formats

The station controller requests an image from the camera over UART, publishes the JPEG to the vision service over MQTT, and reports sensor readings and bottle events on a separate MQTT topic. The controller sketch lives in `s3MainSensorCode`. Its pin and buffer configuration identifies the board as an ESP32-WROOM. The values in the examples are illustrative.

## 1. Camera module and station controller

The controller opens Serial2 at **115200 baud, 8 data bits, no parity, 1 stop bit**. It sends a single ASCII command byte without a newline.

| Request | Successful camera reply | Failure reply |
| --- | --- | --- |
| `P` (hex `50`) checks camera health | ASCII `PONG` | ASCII `CAM_INIT_FAIL` |
| `C` (hex `43`) captures one image | Eight-byte header followed by the JPEG | ASCII `ERR!` (hex `45 52 52 21`) |

| Byte offset in a successful capture reply | Size | Contents |
| --- | --- | --- |
| 0 | 4 bytes | ASCII `JPG!` (hex `4A 50 47 21`) |
| 4 | 4 bytes | Unsigned 32-bit **little-endian** JPEG length, `N`, in bytes |
| 8 | `N` bytes | Raw JPEG, with `1 ≤ N ≤ 40,000` |

**Worked capture.** The controller sends `43`. For a 12,000-byte JPEG, the camera sends the header `4A 50 47 21 E0 2E 00 00`, then 12,000 JPEG bytes. The controller reads the length as `0x00002EE0` and completes the frame after 12,008 bytes from the start of the marker. Only the 12,000 JPEG bytes become the MQTT payload in the next section.

The controller scans for `JPG!` or `ERR!` before interpreting a header, so diagnostic text can precede the reply. It assembles partial UART reads, rejects a zero or oversized length, and abandons incomplete captures. Both time limits run from the request: four seconds to find the marker and twelve seconds to finish the frame.

Implementation: [camera sender](../firmware/camModule/camModule.ino), [frame reader](../firmware/s3MainSensorCode/CamFrameReader.h), [controller sketch](../firmware/s3MainSensorCode/s3MainSensorCode.ino), [buffer and timeout settings](../firmware/s3MainSensorCode/config.h).

## 2. Station controller and vision service

| Direction | MQTT topic | Payload and delivery |
| --- | --- | --- |
| Controller → AWS IoT Core | `water/AWS01/frames/<frame_id>` | One raw JPEG per QoS 1 publish, retain flag false. The controller generates a fresh 24-character lowercase hexadecimal ID for each upload. |
| Vision worker → controller | `water/AWS01/verdict` | Compact UTF-8 JSON at QoS 1. The worker sets the retain flag for the newest non-test result. The controller matches the reply by `frame_id`. |

The AWS IoT rule takes the ID from the topic and adds `received_ms`, the broker reception time in Unix milliseconds. It Base64-encodes the JPEG for the internal queue. The worker decodes it, validates the image, and calls the inference endpoint. The worker accepts up to 128 KiB and four megapixels. The controller's UART buffer sets the lower, 40,000-byte limit for station captures.

**Worked exchange.** The controller publishes the 12,000 JPEG bytes from the first example to `water/AWS01/frames/9f12b2c70a441ae30000008d`. A successful response on `water/AWS01/verdict` has the following fields. The JSON is expanded here for readability.

```json
{
  "frame_id": "9f12b2c70a441ae30000008d",
  "received_ms": 1796786100250,
  "sha256": "3abf0123456789abcdef0123456789abcdef0123456789abcdef0123456789ab",
  "endpoint": "station-waternet-live",
  "source": "AWS01",
  "status": "ok",
  "prediction": {
    "water_y": 92.5,
    "p_no_visible_water": 0.03,
    "frame_size": [320, 240],
    "crop_px": [0, 0, 320, 240],
    "checkpoint_sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
  }
}
```

This result places the waterline 92.5 pixels below the top of the original 320 × 240 image. `crop_px` gives the inference crop as left, top, right, bottom in original-image pixels. When `p_no_visible_water` is at least 0.5, the endpoint sends `water_y: null`. The top-level `sha256` identifies the JPEG bytes and `checkpoint_sha256` identifies the model checkpoint.

On a worker error, the reply keeps the frame metadata, sets `status` to `error`, and supplies an `error` value of `invalid_jpeg` or `inference_unavailable` in place of `prediction`. The controller discards malformed replies, replies of 1,024 bytes or more, and replies for a different frame. A broker acknowledgement confirms upload. In the current sketch, that acknowledgement for a fresh bottle photo and the local sensor checks gate pump startup. The later vision reply reports the waterline.

Implementation: [station publisher and subscriber](../firmware/s3MainSensorCode/VisionMqtt.h), [IoT routing rule](../Backend/vision/mqtt.yaml), [vision worker](../Backend/vision/mqtt_worker.py), [prediction fields](../Backend/vision/inference.py).

## 3. Station telemetry and backend ingestion

The controller publishes UTF-8 JSON on `water/demo/telemetry` at QoS 1. One physical board uses two logical IDs. The configured gateway heartbeat (`AWS01`) and node sample (`node-01`) each run on a 10-second interval. Bottle and fault transitions queue their own records.

| Firmware field | Type | Meaning |
| --- | --- | --- |
| `v` | integer | Telemetry schema version, currently `1` |
| `node_id` | string | Logical sender, `AWS01` or `node-01` |
| `boot_id`, `seq` | string, integer | Eight hexadecimal characters generated per boot, and a sequence starting at 0 independently for each logical sender |
| `sample_mono_ms`, `measured_at` | integer, string | Sample time in milliseconds since boot and UTC measurement timestamp with millisecond precision |
| `attempt` | integer | Firmware publish attempt, starting at 1. Retries keep the record's identity. |
| `readings` | object | Snapshot of the readings set for this sender. Unset fields are omitted. Invalid supplied numeric readings serialize as `null`. |
| `event` | optional object | Bottle or fault transition. Ordinary samples and heartbeats omit it. |
| `diag` | object | `faults` lists active codes and `queue_depth` counts records behind this one. Optional fields include `fw_state` and, on sequence 0, `reset_reason`. Gateway records also include `buffer` and may include `dropped`. |

| Sender | Reading | Meaning in the current sketch |
| --- | --- | --- |
| `AWS01` | `temp_c`, `humidity_pct` | Air temperature in °C and relative humidity in percent |
| `node-01` | `flow_pulse_count` | Cumulative flow-sensor pulses since boot |
| `node-01` | `mass_raw` | Cumulative count of confirmed bottles since boot |
| `node-01` | `mass_g` | Overflow tray wetness flag, 0 for dry and 1 for wet |

The last two names come from the StationCloud mass interface. A backend consumer should interpret them using the current sketch's bottle-count and tray-wetness meanings.

| `event.type` | Fields besides `type` | When the firmware emits it |
| --- | --- | --- |
| `PRESENCE` | `session_no`, `start_mass_g` | Confirmed bottle arrival opens a session. Starting mass is `null` in the current sketch. |
| `SUMMARY` | `session_no`, `stop_reason`, `volume_ml`, `volume_source`, `duration_ms`, `start_mass_g`, `end_mass_g`, `bottle_profile_id`, optional `fault_code` | Closes a session. A normal removal sends `BOTTLE_REMOVED`. The sketch uses the library defaults of 0 mL and `TIMER` on removal, so this value cannot establish the measured dispensed volume. |
| `FAULT` | `fault_code`, `alert_type`, `sensor_type`, `session_no` | Opens a fault. For example, gateway `CAM_FAULT` uses `SENSOR_FAULT`, `CAMERA`, and a null session number. |
| `FAULT_CLEARED` | `fault_code` | Clears the active fault with that code for the same sender. |

**Worked ingestion.** The MQTT bridge receives the node message shown below as `raw_payload`. It sends an HTTPS `POST /api/telemetry` with `Content-Type: application/json` and a bearer credential. The four outer fields are the HTTP request body. The bridge copies `node_id` to `device_id`, copies the measurement timestamp, and preserves the entire original MQTT object.

```json
{
  "schema_version": 1,
  "device_id": "node-01",
  "measured_at": "2026-12-09T03:15:00.250Z",
  "raw_payload": {
    "v": 1,
    "node_id": "node-01",
    "boot_id": "2a1c4ef0",
    "seq": 18,
    "sample_mono_ms": 93250,
    "attempt": 1,
    "measured_at": "2026-12-09T03:15:00.250Z",
    "readings": {"mass_raw": 3, "mass_g": 0, "flow_pulse_count": 1260},
    "event": {
      "type": "SUMMARY", "session_no": 3, "stop_reason": "BOTTLE_REMOVED",
      "volume_ml": 0, "volume_source": "TIMER", "duration_ms": 11900,
      "start_mass_g": null, "end_mass_g": null, "bottle_profile_id": null
    },
    "diag": {"faults": [], "queue_depth": 0}
  }
}
```

The example closes session 3 after 11.9 seconds. The tray is dry and the flow counter has reached 1,260 pulses since boot. The API returns HTTP 201 for a new record and HTTP 200 for an identical replay. The deduplication key is `(device_id, boot_id, seq)`. The API assigns its own `received_at` so consumers can distinguish arrival time from measurement time.

Implementation: [controller readings](../firmware/s3MainSensorCode/s3MainSensorCode.ino), [telemetry serializer](../firmware/StationCloud/src/station_cloud/Format.h), [event construction](../firmware/StationCloud/src/station_cloud/Events.cpp), [fault codes](../firmware/StationCloud/src/station_cloud/FaultTable.h), [bridge mapping](../Backend/mqtt-bridge/forward.mjs), [HTTP ingestion](../Backend/app/controllers/telemetry.js).
