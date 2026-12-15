"use strict";
// ECE 413 frontend: Cognito PKCE, signed-in fetch(), device dashboard, control.
// Keep the existing public config.js; AWS private keys never belong in the site.
const cfg = window.APP_CONFIG;
const byId = id => document.getElementById(id);
let accessToken = sessionStorage.getItem("access_token");
const cards = new Map();
const pending = new Map();  // deviceId -> {commandId, expected, expiresAt}
let refreshInProgress = false;

function message(text, isError = false) {
  byId("message").textContent = text;
  byId("message").className = isError ? "error" : "";
}
function base64url(bytes) {
  return btoa(String.fromCharCode(...new Uint8Array(bytes)))
    .replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "");
}
async function startLogin() {
  const verifier = base64url(crypto.getRandomValues(new Uint8Array(32)));
  const challenge = base64url(await crypto.subtle.digest("SHA-256", new TextEncoder().encode(verifier)));
  const state = base64url(crypto.getRandomValues(new Uint8Array(16)));
  sessionStorage.setItem("pkce_verifier", verifier);
  sessionStorage.setItem("oauth_state", state);
  const q = new URLSearchParams({ response_type: "code", client_id: cfg.cognitoClientId,
    redirect_uri: cfg.redirectUri, scope: "openid email", code_challenge_method: "S256",
    code_challenge: challenge, state });
  location.href = `${cfg.cognitoDomain}/oauth2/authorize?${q}`;
}
async function completeLogin() {
  const params = new URLSearchParams(location.search);
  if (params.has("error")) throw new Error(params.get("error_description") || params.get("error"));
  if (!params.has("code")) return;
  if (params.get("state") !== sessionStorage.getItem("oauth_state")) throw new Error("OAuth state mismatch");
  const verifier = sessionStorage.getItem("pkce_verifier");
  if (!verifier) throw new Error("Login session expired; try again");
  const form = new URLSearchParams({ grant_type: "authorization_code", client_id: cfg.cognitoClientId,
    code: params.get("code"), redirect_uri: cfg.redirectUri, code_verifier: verifier });
  const response = await fetch(`${cfg.cognitoDomain}/oauth2/token`, { method: "POST",
    headers: { "content-type": "application/x-www-form-urlencoded" }, body: form });
  const data = await response.json();
  if (!response.ok || !data.access_token) throw new Error(data.error_description || "Token exchange failed");
  sessionStorage.setItem("access_token", data.access_token);
  accessToken = data.access_token;
  sessionStorage.removeItem("pkce_verifier");
  sessionStorage.removeItem("oauth_state");
  history.replaceState({}, "", location.pathname);
}
async function api(path, options = {}) {
  const response = await fetch(`${cfg.apiBase}${path}`, {
    ...options,
    headers: { "authorization": `Bearer ${accessToken}`,
      "content-type": "application/json", ...(options.headers || {}) }
  });
  let data;
  try { data = await response.json(); } catch { data = {}; }
  if (!response.ok) throw new Error(data.error || `API request failed (${response.status})`);
  return data;
}
function stat(parent, text) {
  const box = document.createElement("div"); box.className = "stat";
  const title = document.createElement("div"); title.textContent = text;
  const value = document.createElement("div"); value.className = "value";
  box.append(title, value); parent.append(box);
  return value;
}
function button(text, onClick) {
  const b = document.createElement("button");
  b.type = "button";
  b.textContent = text;
  b.addEventListener("click", onClick);
  return b;
}
function numberField(name, value) {
  const wrap = document.createElement("div");
  const label = document.createElement("label"); label.textContent = name;
  const input = document.createElement("input");
  input.type = "number"; input.min = "10"; input.max = "40";
  input.step = "0.5"; input.required = true;
  input.value = value;
  label.append(input); wrap.append(label);
  return { wrap, input };
}
function createCard(deviceId) {
  const section = document.createElement("section"); section.className = "sensor";
  const h = document.createElement("h3"); h.textContent = deviceId;
  const grid = document.createElement("div"); grid.className = "stats";
  const temperature = stat(grid, "Temperature");
  const humidity = stat(grid, "Humidity");
  const led = stat(grid, "LED");
  const meta = document.createElement("p"); meta.className = "meta";

  const panel = document.createElement("div"); panel.className = "controls";
  const h4 = document.createElement("h4"); h4.textContent = "Device control";
  panel.append(h4);
  const modes = document.createElement("div"); modes.className = "button-row";
  const autoButton = button("Automatic mode", () => sendCommand(deviceId, { action: "mode", mode: "auto" }));
  const manualButton = button("Manual mode", () => sendCommand(deviceId, { action: "mode", mode: "manual" }));
  modes.append(autoButton, manualButton); panel.append(modes);
  const leds = document.createElement("div"); leds.className = "button-row";
  const onButton = button("LED ON", () => sendCommand(deviceId, { action: "led", ledOn: true }));
  const offButton = button("LED OFF", () => sendCommand(deviceId, { action: "led", ledOn: false }));
  leds.append(onButton, offButton); panel.append(leds);

  const thresholds = document.createElement("form"); thresholds.className = "threshold-form";
  const onInput = numberField("Auto ON at (°C)", "23.5");
  const offInput = numberField("Auto OFF at (°C)", "23.0");
  const submit = document.createElement("button"); submit.type = "submit";
  submit.textContent = "Save thresholds";
  thresholds.append(onInput.wrap, offInput.wrap, submit);
  thresholds.addEventListener("submit", event => {
    event.preventDefault();
    const onC = Number(onInput.input.value);
    const offC = Number(offInput.input.value);
    const halfDegree = x => Number.isFinite(x) && x >= 10 && x <= 40 && Number.isInteger(x * 2);
    if (!halfDegree(onC) || !halfDegree(offC) || onC <= offC) {
      setCardStatus(card, "Use 10–40°C in 0.5°C steps; OFF must be below ON.", "error");
      return;
    }
    sendCommand(deviceId, { action: "thresholds", onC, offC });
  });
  panel.append(thresholds);
  const status = document.createElement("p"); status.className = "status";
  status.setAttribute("role", "status"); status.setAttribute("aria-live", "polite");
  panel.append(status);
  section.append(h, grid, meta, panel);
  const card = { section, temperature, humidity, led, meta, status,
    autoButton, manualButton, onButton, offButton, submit,
    onInput: onInput.input, offInput: offInput.input, hasReading: false, mode: null };
  return card;
}
function setCardStatus(card, text, cls = "status") {
  card.status.textContent = text;
  card.status.className = cls;
}
function setCardDisabled(card, busy) {
  card.autoButton.disabled = busy || !card.hasReading;
  card.manualButton.disabled = busy || !card.hasReading;
  card.onButton.disabled = busy || !card.hasReading || card.mode !== "manual";
  card.offButton.disabled = busy || !card.hasReading || card.mode !== "manual";
  card.submit.disabled = busy || !card.hasReading;
  card.onInput.disabled = busy || !card.hasReading;
  card.offInput.disabled = busy || !card.hasReading;
}
function matchesExpected(reading, expected) {
  if (expected.action === "mode") return reading.mode === expected.mode;
  if (expected.action === "led") return reading.mode === "manual" && reading.ledOn === expected.ledOn;
  if (expected.action === "thresholds")
    return Number(reading.onC) === expected.onC && Number(reading.offC) === expected.offC;
  return false;
}
function updateCard(deviceId, reading) {
  const card = cards.get(deviceId);
  if (!card) return;
  card.hasReading = !!reading;
  if (!reading) {
    card.meta.textContent = "No live readings stored for this device yet.";
    setCardDisabled(card, true);
    return;
  }
  card.mode = reading.mode || "auto";
  card.temperature.textContent = `${Number(reading.temperatureC).toFixed(1)} °C`;
  card.humidity.textContent = `${Number(reading.humidityPct).toFixed(1)} %`;
  card.led.textContent = reading.ledOn ? "ON" : "OFF";
  const stamp = typeof reading.receivedAt === "number" ? new Date(reading.receivedAt) : new Date(reading.receivedAt);
  card.meta.textContent = `Mode: ${card.mode} · AWS received: ${stamp.toLocaleString()}`;
    const editingThresholds =
    document.activeElement === card.onInput ||
    document.activeElement === card.offInput;

  if (!editingThresholds) {
    if (Number.isFinite(Number(reading.onC)))
      card.onInput.value = Number(reading.onC).toFixed(1);
    if (Number.isFinite(Number(reading.offC)))
      card.offInput.value = Number(reading.offC).toFixed(1);
  }

  const waiting = pending.get(deviceId);
  if (waiting) {
    if (reading.lastCommandId === waiting.commandId && matchesExpected(reading, waiting.expected)) {
      pending.delete(deviceId);
      setCardStatus(card, "Confirmed: device reported the requested state.", "success");
    } else if (Date.now() >= waiting.expiresAt) {
      pending.delete(deviceId);
      setCardStatus(card, "No device confirmation received. Check gateway, AWS, and BLE before retrying.", "error");
    }
  }
  setCardDisabled(card, pending.has(deviceId));
}
async function sendCommand(deviceId, body) {
  const card = cards.get(deviceId);
  if (!card || pending.has(deviceId)) return;
  setCardStatus(card, "Sending command to AWS...", "status");
  setCardDisabled(card, true);
  try {
    const result = await api(`/devices/${encodeURIComponent(deviceId)}/commands`,
      { method: "POST", body: JSON.stringify(body) });
    if (!result.commandId) throw new Error("No command ID returned by AWS");
    pending.set(deviceId, { commandId: result.commandId, expected: body,
      expiresAt: Date.now() + 35000 });
    setCardStatus(card, "AWS accepted request; awaiting physical device confirmation...", "status");
  } catch (error) {
    setCardStatus(card, error.message, "error");
  }
  setCardDisabled(card, pending.has(deviceId));
}
async function refreshDashboard() {
  if (!accessToken || refreshInProgress) return;
  refreshInProgress = true;
  try {
    const devices = await api("/devices");
    const list = byId("device-list");
    const known = new Set(devices.devices.map(d => d.deviceId));
    for (const [id, card] of cards) {
      if (!known.has(id)) { card.section.remove(); cards.delete(id); pending.delete(id); }
    }
    if (!devices.devices.length) {
      message("Register NODE-001 or NODE-002 to view readings.");
      return;
    }
    for (const d of devices.devices) {
      if (!cards.has(d.deviceId)) {
        const card = createCard(d.deviceId);
        cards.set(d.deviceId, card);
        list.append(card.section);
      }
      try {
        const latest = await api(`/readings?deviceId=${encodeURIComponent(d.deviceId)}`);
        updateCard(d.deviceId, latest.reading);
      } catch (error) {
        setCardStatus(cards.get(d.deviceId), `Could not retrieve reading: ${error.message}`, "error");
      }
    }
  } catch (error) { message(error.message, true); }
  finally { refreshInProgress = false; }
}
async function main() {
  if (!cfg || Object.values(cfg).some(x => String(x).includes("YOUR_"))) {
    byId("login-status").textContent = "Configure config.js first (see README)."; return;
  }
  byId("login-button").addEventListener("click", startLogin);
  byId("logout-button").addEventListener("click", () => {
    sessionStorage.clear();
    const q = new URLSearchParams({client_id: cfg.cognitoClientId, logout_uri: cfg.redirectUri});
    location.href = `${cfg.cognitoDomain}/logout?${q}`;
  });
  byId("register-form").addEventListener("submit", async e => {
    e.preventDefault();
    try {
      await api("/devices", {method: "POST", body: JSON.stringify({deviceId: byId("device-id").value.trim()})});
      message("Device registered");
      await refreshDashboard();
    } catch (error) { message(error.message, true); }
  });
  try { await completeLogin(); }
  catch (error) { byId("login-status").textContent = error.message; }
  if (accessToken) {
    byId("login-status").textContent = "Signed in";
    byId("login-button").hidden = true;
    byId("logout-button").hidden = false;
    byId("dashboard").hidden = false;
    await refreshDashboard();
    setInterval(refreshDashboard, 5000);
  }
}
main();
