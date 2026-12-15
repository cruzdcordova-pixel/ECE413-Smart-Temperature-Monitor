# ECE 413 — Smart Temperature Monitor

University of Arizona · ECE 413 Final Project · Fall 2026

**Live website:** https://cruzdcordova-pixel.github.io/ECE413-Smart-Temperature-Monitor/  
**Source repository:** https://github.com/cruzdcordova-pixel/ECE413-Smart-Temperature-Monitor

## Project overview

This project implements a two-node Internet of Things (IoT) temperature and humidity monitoring system. Each nRF52840 sensor node reads an SHT31 sensor and automatically turns its onboard red LED on or off using configurable temperature thresholds. An ESP32-S3 gateway collects measurements over Bluetooth Low Energy (BLE) and sends them to AWS IoT Core over Wi-Fi using MQTT/TLS. An authenticated web dashboard shows measurements and device states and allows remote mode changes, LED commands, and threshold updates.

**Default LED thresholds:** ON at or above 23.5 °C; OFF at or below 23.0 °C (hysteresis). Each node starts in Automatic mode after power-up. The default thresholds are restored on reboot; dashboard changes apply while the node is running.

## System architecture

**Measurements:** NODE-001 / NODE-002 (SHT31 → nRF52840) → BLE Nordic UART Service → ESP32-S3 → Wi-Fi/MQTT over TLS → AWS IoT Core → IoT Rule → DynamoDB → Lambda / API Gateway → web dashboard.

**Remote commands:** Web dashboard → Cognito-authenticated API Gateway → Lambda → AWS IoT Core command topic → ESP32-S3 → BLE → selected nRF52840 node. Device acknowledgments and reported states return through telemetry; an HTTP 202 response means the command was queued, **not** that the physical LED changed.

The gateway alternates its BLE connection between the two advertised node names, `ECE413-NODE01` and `ECE413-NODE02`, and maps them to device IDs `NODE-001` and `NODE-002`.

## Hardware and firmware

| Device | Main components | Firmware |
|---|---|---|
| NODE-001 | nRF52840, SHT31, onboard red LED | `firmware/ECE413_nRF52840_NODE001_REMOTE.ino` |
| NODE-002 | nRF52840, SHT31, onboard red LED | `firmware/ECE413_nRF52840_NODE002_REMOTE.ino` |
| Gateway | ESP32-S3 with Wi-Fi and BLE | `firmware/ECE413_ESP32_DUAL_REMOTE.ino` |

Each SHT31 is connected to its own nRF52840 as follows (Arduino pin numbering for the tested board profile):

| SHT31 pin | nRF52840 connection |
|---|---|
| VIN | Switched sensor power, P0.13 / Arduino pin 25 |
| GND | GND |
| SDA | P0.06 / Arduino pin 11 |
| SCL | P0.08 / Arduino pin 12 |

The onboard red LED is controlled through P0.15, with `LED_ACTIVE_LOW = false` in both tested node sketches. **Disconnect power before changing wiring.** The gateway communicates wirelessly with the sensor nodes; no signal wires connect the ESP32-S3 to the nRF52840 boards.

To build the sketches, use Arduino IDE with the appropriate Adafruit nRF52840 board support and ESP32-S3 board support. The node sketches use `Wire.h` and Adafruit Bluefruit nRF52. The gateway uses ESP32 BLE, Wi-Fi, FreeRTOS, and PubSubClient.

### Private gateway configuration

The gateway sketch includes `AWSSecrets.h`, a **local-only** header supplying the Wi-Fi SSID/password, AWS IoT endpoint, root CA, device certificate, and private key referenced by the firmware. Create and populate this header locally using your own AWS IoT device credentials. **Do not commit or share populated credentials, certificates, private keys, `.env` files, or `node_modules`.** This repository intentionally does not contain the private header.

## Repository structure

```text
aws-backend/
  template.yaml              AWS SAM infrastructure: DynamoDB, Cognito, HTTP API, Lambda, IoT rule
  DEPLOY_COMMAND_API.md      Backend deployment notes
  src/
    index.js                 Lambda API handler
    package.json             Lambda dependencies

docs/
  index.html                 Dashboard, project, team, and reference pages
  style.css                  Responsive dashboard styling
  app.js                     Cognito PKCE login and authenticated dashboard controls
  config.js                  Public API/Cognito configuration for GitHub Pages

firmware/
  ECE413_nRF52840_NODE001_REMOTE.ino
  ECE413_nRF52840_NODE002_REMOTE.ino
  ECE413_ESP32_DUAL_REMOTE.ino

README.md
```

## Website access and usage

1. Visit the [live dashboard](https://cruzdcordova-pixel.github.io/ECE413-Smart-Temperature-Monitor/).
2. Select **Sign up / Log in** and authenticate using Amazon Cognito. A demonstration account may be provided to the instructor separately; passwords are **not** published in this repository.
3. Register `NODE-001` or `NODE-002` if necessary. The registered devices appear with their latest recorded temperature, humidity, LED state, operating mode, and AWS-received timestamp.
4. Select **Manual mode** to enable LED ON/OFF buttons, or **Automatic mode** for temperature-based LED control.
5. To adjust thresholds, enter 10–40 °C values in 0.5 °C increments, with OFF below ON, and select **Save thresholds**.
6. After AWS accepts a command, the dashboard waits for a matching device acknowledgment and reported state before showing **Confirmed**. Command delivery can take several seconds because the gateway alternates between nodes.

The published GitHub Pages site is static; live sensor readings and controls require the AWS services to remain available, and fresh telemetry requires the powered gateway and sensor nodes. Previously stored readings may remain visible even while hardware is offline; check their timestamps.

### Local website development

From the `docs/` directory, run:

```powershell
py -m http.server 5500
```

Open `http://localhost:5500/`. For a local copy, set `redirectUri` in that copy of `config.js` to `http://localhost:5500/` (the deployed Cognito client permits both local and GitHub Pages redirects). Do not change the public website's `config.js` unless intentionally updating the hosted deployment.

## Backend and API

The backend uses AWS SAM / CloudFormation (`aws-backend/template.yaml`), Node.js 22.x, DynamoDB, AWS IoT Core, API Gateway HTTP API, Lambda, and Cognito. `aws-backend/src/package.json` specifies AWS SDK for JavaScript v3 packages. Routes are protected by the Cognito JWT authorizer and require the bearer token in the `Authorization` header.

**API base URL:** `https://gp0igigdml.execute-api.us-east-2.amazonaws.com`

| Method | Endpoint | Request | Successful response |
|---|---|---|---|
| POST | `/devices` | JSON `{ "deviceId": "NODE-001" }` | `201`, registration confirmation |
| GET | `/devices` | No body | `200`, list of devices registered to the signed-in user |
| GET | `/readings?deviceId=NODE-001` | `deviceId` query parameter | `200`, latest stored reading, or `null` if none |
| POST | `/devices/{deviceId}/commands` | See command bodies below | `202`, accepted command ID (not physical confirmation) |

Command bodies (POST `/devices/NODE-001/commands` or the corresponding NODE-002 route):

```json
{"action":"mode","mode":"manual"}
```

```json
{"action":"mode","mode":"auto"}
```

```json
{"action":"led","ledOn":true}
```

```json
{"action":"thresholds","onC":23.5,"offC":23.0}
```

Use `false` for LED OFF. Threshold values must be 10–40 °C, in steps of 0.5 °C, with `offC < onC`. The command response contains `accepted`, `deviceId`, `commandId`, and a message. The gateway publishes telemetry including `lastCommandId` after device acknowledgment to support confirmation in the website. API errors can include `400` (bad input), `401` (not signed in), `403` (node not registered to the user), `404` (unknown route), `503` (IoT endpoint not configured), or `500` (server error).

**Deployment:** See `aws-backend/DEPLOY_COMMAND_API.md`. The existing deployed stack is `ece413-milestone` in `us-east-2`. Its SAM parameters include `CognitoDomainPrefix` and `IotDataEndpoint`. Run `sam validate --lint`, `sam build`, and review a `sam deploy --no-execute-changeset` preview before any stack update. Public GitHub Pages and localhost origins are both permitted by the current Cognito client and API CORS configuration. Do not create a second stack or replace the existing DynamoDB tables or Cognito resources while following these instructions.

**Security note:** This class demonstration associates a node with a user when they register its known device ID. Registration is not independent proof of physical device ownership. Do not use this implementation as a production multi-tenant device authorization system without an ownership-enrollment mechanism.

## Tests completed

Both physical nodes were tested for live temperature/humidity telemetry, Manual mode, LED ON/OFF, return to Automatic mode, remote threshold updates, temperature-triggered LED ON and OFF, and restoration of the default thresholds. The public GitHub Pages site was verified for Cognito login, display of both devices, and a device-confirmed mode command to NODE-001. Responsive layouts were visually inspected at desktop, phone, and tablet widths.

## Presentation and project documentation

- **Five-minute pitch video:** [ADD PUBLIC OR INSTRUCTOR-ACCESSIBLE VIDEO LINK]
- **Implementation demonstration video (15–20 minutes):** [ADD PUBLIC OR INSTRUCTOR-ACCESSIBLE VIDEO LINK]
- **Final project documentation/report:** [ADD REPORT PATH OR ACCESSIBLE LINK WHEN READY]

Make sure the video links are accessible to the instructor without a separate permission request. The physical devices and cloud services should remain available as required by the assignment.

## Team contributions

- **Abdullah Alazri:** Hardware development, programming review, presentation.
- **Abdulwahab Alwohaib:** Hardware troubleshooting, program debugging, scripts.
- **Cruz Cordova:** Hardware setup, programming development, presentation.

Refer to the final project report for the detailed component-by-component contribution percentages, results, challenges, and lessons learned.

## References and assistance

- [Adafruit Bluefruit nRF52](https://learn.adafruit.com/bluefruit-nrf52-feather-learning-guide)
- [Espressif Arduino-ESP32](https://github.com/espressif/arduino-esp32)
- [PubSubClient MQTT library](https://github.com/knolleary/pubsubclient)
- [Espressif FreeRTOS / ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/system/freertos_idf.html)
- [AWS IoT Core](https://docs.aws.amazon.com/iot/), [DynamoDB](https://docs.aws.amazon.com/amazondynamodb/), [Lambda](https://docs.aws.amazon.com/lambda/), [API Gateway](https://docs.aws.amazon.com/apigateway/), [Cognito](https://docs.aws.amazon.com/cognito/), [AWS SDK v3](https://github.com/aws/aws-sdk-js-v3)

ChatGPT (OpenAI) assisted with code development, debugging, troubleshooting, and documentation. The team independently tested the implementation with physical hardware, AWS services, and the website.
