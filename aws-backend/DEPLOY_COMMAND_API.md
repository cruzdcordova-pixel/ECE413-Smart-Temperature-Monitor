# Updating the existing ECE 413 AWS backend — no new stack

**Current known working system:** stack `ece413-milestone`, region `us-east-2`, Cognito login, `/devices` and `/readings` routes, DynamoDB `ReadingsTable` and `DevicesTable`, IoT rule publishing sensor data. The provided `template.yaml` retains every original logical resource name and adds one command route; this is intended as an **in-place stack update**.

## Before deployment

- Use an AWS account/profile with permission to update the current stack, IAM, and Lambda.
- Verify `aws --version`, `sam --version`, `node --version` in your local terminal.
- In AWS Console → CloudFormation → Stacks, open `ece413-milestone` → Parameters. Copy its **existing** `CognitoDomainPrefix` value. (The public website's current Cognito domain can help identify it.)
- In AWS Console → IoT Core → Settings find the **Device data endpoint** or run:

```powershell
aws iot describe-endpoint --endpoint-type iot:Data-ATS --region us-east-2 --query endpointAddress --output text
```

Copy only the endpoint hostname, **not** AWS keys or certificates. Do not paste credentials into chat.

## Test and deploy using SAM CLI

Open PowerShell in this new `aws-backend` folder:

```powershell
sam validate
sam build
```

Deploy **to the existing stack name**, replacing the two placeholder values below with the actual values:

```powershell
sam deploy --resolve-s3 --stack-name ece413-milestone --region us-east-2 --capabilities CAPABILITY_IAM --parameter-overrides CognitoDomainPrefix=EXISTING_PREFIX IotDataEndpoint=YOUR_DATA_ATS_HOSTNAME
```

**Review the CloudFormation change set before confirmation.** It should update the existing Lambda/API/policies and not replace/delete the `ReadingsTable`, `DevicesTable`, `UserPool` or `UserPoolClient`. If a replacement/deletion is proposed, **stop and investigate**; do not confirm blindly. SAM may require `CAPABILITY_NAMED_IAM` depending on your existing settings.

This adds:
- `POST /devices/{deviceId}/commands` protected by the existing Cognito JWT authorizer.
- IAM permission for the Lambda execution role to publish to `ece413/commands/*`.
- Lambda environment variable `IOT_DATA_ENDPOINT`.
- `@aws-sdk/client-iot-data-plane` in `src/package.json`.

The Lambda accepts exactly these request bodies:

```json
{"action":"mode","mode":"manual"}
```
```json
{"action":"led","ledOn":true}
```
```json
{"action":"thresholds","onC":25.0,"offC":24.5}
```

Thresholds are 10–40°C, 0.5°C increments, with OFF below ON. Values are checked by both the backend and nRF firmware. HTTP 202 means **queued/published to AWS IoT**, not physical success. The dashboard waits for matching `lastCommandId` in telemetry before confirming.

## Gateway X.509 IoT policy (separate from Lambda IAM)

A functioning gateway can publish telemetry but cannot necessarily **subscribe or receive** cloud commands. Update the IoT Core policy attached to your existing gateway device certificate to add:

- `iot:Subscribe` on `arn:aws:iot:us-east-2:ACCOUNT_ID:topicfilter/ece413/commands/*`
- `iot:Receive` on `arn:aws:iot:us-east-2:ACCOUNT_ID:topic/ece413/commands/*`

The example `iot-policy-commands.example.json` includes Connect and Publish too, but use it as a **reference** and preserve your actual working permissions. In IoT Core Policies, changes generally require creating and activating a new policy version. Never share your certificate/private key.

## Verification and troubleshooting

1. On ESP32 Serial Monitor (115200), verify `Connecting AWS MQTT... CONNECTED` and both `Subscribed: .../NODE-001` and `.../NODE-002`.
2. Test a command through the logged-in website. The Lambda should return a 202 response with a 16-digit hex `commandId`.
3. Confirm in Serial Monitor that the command is queued, sent to the intended BLE node, and acknowledged.
4. Confirm a new DynamoDB reading includes actual `mode`, `ledOn`, `onC`, `offC`, and `lastCommandId`.
5. In the website, wait until that exact `lastCommandId` is reported with the intended state.

If API returns **404**, the SAM update or API route hasn't deployed. If **401**, refresh Cognito sign-in; if **403**, register that node as the signed-in user. If **500**, check Lambda CloudWatch logs and the Lambda IoT Publish IAM permission. If the ESP32 has no `Subscribed:` lines, check gateway IoT certificate policy. If website shows no acknowledgement, inspect MQTT callback, BLE RX write, node serial message, and telemetry state packets.
