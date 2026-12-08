# System Architecture

This is system architecture directory, which stores documentation related to system architecture and integration, by 6833123021 Thiraphat Pholboon.

## Message formats

| Connection | What crosses the interface |
| --- | --- |
| Camera module and station controller | A one-byte UART capture command and a length-prefixed JPEG reply |
| Station controller and vision service | A raw JPEG on a per-frame MQTT topic and a JSON waterline result carrying the same frame ID |
| Station and telemetry backend | Version 1 JSON readings and events over MQTT, forwarded inside an HTTPS request |

See [Message formats](message-formats.md) for byte offsets, topics, field definitions, failure responses, and a worked example for each connection.
