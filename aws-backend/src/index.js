"use strict";
// ECE 413 final project: existing registration/readings plus authenticated
// website -> Lambda -> AWS IoT command publishing. No device credentials here.
const { randomBytes } = require("node:crypto");
const { DynamoDBClient } = require("@aws-sdk/client-dynamodb");
const { DynamoDBDocumentClient, PutCommand, QueryCommand, GetCommand } = require("@aws-sdk/lib-dynamodb");
const { IoTDataPlaneClient, PublishCommand } = require("@aws-sdk/client-iot-data-plane");

const db = DynamoDBDocumentClient.from(new DynamoDBClient({}));
const DEVICES = process.env.DEVICES_TABLE;
const READINGS = process.env.READINGS_TABLE;
// Use the actual 'iot:Data-ATS' AWS endpoint for this account and region.
const iotEndpoint = process.env.IOT_DATA_ENDPOINT;
const iot = iotEndpoint ? new IoTDataPlaneClient({ endpoint: `https://${iotEndpoint}` }) : null;
const NODES = new Set(["NODE-001", "NODE-002"]);

function reply(statusCode, payload) {
  return { statusCode, headers: { "content-type": "application/json" }, body: JSON.stringify(payload) };
}
function validDeviceId(id) {
  return typeof id === "string" && /^[A-Za-z0-9_-]{3,40}$/.test(id);
}
function numericHalfDegree(value) {
  return typeof value === "number" && Number.isFinite(value) && value >= 10 && value <= 40 &&
    Math.abs(value * 2 - Math.round(value * 2)) < 1e-8;
}
function parseBody(event) {
  const data = JSON.parse(event.body || "{}");
  if (!data || typeof data !== "object" || Array.isArray(data)) throw new Error("Body must be an object");
  return data;
}

exports.handler = async (event) => {
  try {
    // API Gateway verifies the Cognito JWT before executing this Lambda.
    const userId = event.requestContext?.authorizer?.jwt?.claims?.sub;
    if (!userId) return reply(401, { error: "Sign in required" });
    const method = event.requestContext?.http?.method;
    const path = event.rawPath;

    if (path === "/devices" && method === "POST") {
      let body;
      try { body = parseBody(event); }
      catch { return reply(400, { error: "Invalid JSON" }); }
      const deviceId = body.deviceId;
      if (!validDeviceId(deviceId)) return reply(400, { error: "Invalid deviceId" });
      await db.send(new PutCommand({ TableName: DEVICES,
        Item: { userId, deviceId, registeredAt: new Date().toISOString() } }));
      return reply(201, { success: true, deviceId });
    }

    if (path === "/devices" && method === "GET") {
      const result = await db.send(new QueryCommand({ TableName: DEVICES,
        KeyConditionExpression: "userId = :user", ExpressionAttributeValues: { ":user": userId } }));
      return reply(200, { devices: (result.Items || []).map(x => ({ deviceId: x.deviceId })) });
    }

    if (path === "/readings" && method === "GET") {
      const deviceId = event.queryStringParameters?.deviceId;
      if (!validDeviceId(deviceId)) return reply(400, { error: "Valid deviceId required" });
      const registration = await db.send(new GetCommand({ TableName: DEVICES,
        Key: { userId, deviceId } }));
      if (!registration.Item) return reply(403, { error: "Register this node first" });
      const result = await db.send(new QueryCommand({ TableName: READINGS,
        KeyConditionExpression: "deviceId = :device", ExpressionAttributeValues: { ":device": deviceId },
        ScanIndexForward: false, Limit: 1 }));
      return reply(200, { deviceId, reading: result.Items?.[0] || null });
    }

    // New authenticated device command API. HTTP 202 means QUEUED in AWS IoT,
    // NOT confirmed on the physical device. The web page waits for telemetry.
    if (method === "POST" && /^\/devices\/[^/]+\/commands$/.test(path || "")) {
      const deviceId = event.pathParameters?.deviceId;
      if (!NODES.has(deviceId)) return reply(400, { error: "Unknown node ID" });

      // Verify this authenticated user registered the *selected* node.
      const registration = await db.send(new GetCommand({ TableName: DEVICES,
        Key: { userId, deviceId } }));
      if (!registration.Item) return reply(403, { error: "Register this node first" });

      let body;
      try { body = parseBody(event); }
      catch { return reply(400, { error: "Invalid JSON" }); }

      let command;
      if (body.action === "mode" && (body.mode === "auto" || body.mode === "manual")) {
        command = { action: "mode", mode: body.mode };
      } else if (body.action === "led" && typeof body.ledOn === "boolean") {
        command = { action: "led", ledOn: body.ledOn };
      } else if (body.action === "thresholds" && numericHalfDegree(body.onC) &&
                 numericHalfDegree(body.offC) && body.onC > body.offC) {
        command = { action: "thresholds", onC: body.onC, offC: body.offC };
      } else {
        return reply(400, { error: "Invalid action or values; use mode, led, or thresholds (10–40°C, 0.5°C steps, OFF below ON)" });
      }

      if (!iot) return reply(503, { error: "IoT data endpoint is not configured" });
      const commandId = randomBytes(8).toString("hex");
      const topic = `ece413/commands/${deviceId}`;
      const payload = { deviceId, commandId, ...command };
      await iot.send(new PublishCommand({ topic, qos: 1, retain: false,
        payload: Buffer.from(JSON.stringify(payload), "utf8") }));
      return reply(202, { accepted: true, deviceId, commandId,
        message: "Sent to AWS IoT. Await device acknowledgement in telemetry." });
    }
    return reply(404, { error: "Unknown route" });
  } catch (err) {
    console.error("Backend error", err);
    return reply(500, { error: "Server error; inspect Lambda logs" });
  }
};
