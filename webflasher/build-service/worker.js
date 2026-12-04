// Reference Cloudflare Worker for the Cardputer-ADV build service.
//
// The browser never sees a GitHub token or a builder credential.  This worker
// validates the allowlisted plan, enforces the pinned source revision, forwards
// the job to a build runner, and proxies the resulting artifacts.
//
// Required bindings/secrets:
//   SOURCE_REVISION   pinned 40-character commit SHA
//   BUILD_RUNNER_URL  base URL of the build runner (no trailing slash)
//   BUILD_RUNNER_TOKEN bearer token for the runner
//   BUILDS            KV namespace (build records)
// Optional:
//   ALLOWED_ORIGIN    CORS origin, defaults to "*"
//
// The runner contract is in README.md.  It must build from SOURCE_REVISION,
// return the same apps/layout/planHash, and return app-only or merged .bin
// artifacts with an exact size and SHA-256.

import { computePlanHash, formatMiB, sortIds } from "../build-planner.mjs";

const BOARD = "m5stack_cardputer_adv";
const SCHEMA_VERSION = 1;

const APP_IDS = [
  "about", "animation_customize", "archive", "asteroids", "backup_settings", "bad_usb",
  "blackjack", "blackjack_split", "ble_detector", "ble_spam", "bt_settings", "clock",
  "desktop_settings", "dice_app", "doom_fap", "findmy", "flipper_pong", "flipper_xremote",
  "fz_nrf24_jammer", "game15", "hotspot_arcade", "infrared", "interface_settings",
  "key_copier", "macro_pad", "mifare_fuzzer", "module_pins_settings", "momentum_app",
  "nfc", "nfc_magic", "nfc_rfid_detector", "nfc_tools", "notification_settings",
  "nrf24", "passport", "power_settings", "proto_pirate", "qrcode", "recorder",
  "rfid2_reader", "rgb_led", "snake20", "spoofing_settings", "subghz", "subghz_toolkit",
  "tamagotchi_p1", "tetris", "texas_holdem", "totp", "weather_station", "wlan",
  "xyz_vh8t_slots", "zerofido",
];
const APP_ALLOWLIST = new Set(APP_IDS);

const LAYOUTS = {
  single: { target: "primary", slots: { primary: { offset: 0x10000, limit: 0x600000 } }, artifacts: ["merged", "app"] },
  dual: { target: "primary", slots: { primary: { offset: 0x20000, limit: 0x330000 }, secondary: { offset: 0x350000, limit: 0x460000 } }, artifacts: ["app"] },
};

function cors(origin) {
  return {
    "access-control-allow-origin": origin,
    "access-control-allow-methods": "GET,POST,OPTIONS",
    "access-control-allow-headers": "content-type",
    "access-control-max-age": "86400",
  };
}

function json(status, body, origin) {
  return new Response(JSON.stringify(body), {
    status,
    headers: { "content-type": "application/json", ...cors(origin) },
  });
}

function fail(status, message, origin) {
  return json(status, { error: message }, origin);
}

function validatePlan(body, env) {
  if (!body || body.board !== BOARD) return "board is not allowlisted";
  if (!LAYOUTS[body.layout]) return "layout is not allowlisted";
  if (body.sourceRevision !== env.SOURCE_REVISION) return "source revision is not the pinned revision";
  if (!Array.isArray(body.apps) || body.apps.length > APP_IDS.length) return "apps must be an array";
  if (body.apps.some((id) => typeof id !== "string" || !APP_ALLOWLIST.has(id))) {
    return "an app id is not allowlisted";
  }
  return null;
}

async function runnerFetch(env, path, init = {}) {
  const response = await fetch(`${env.BUILD_RUNNER_URL.replace(/\/$/, "")}${path}`, {
    ...init,
    headers: {
      authorization: `Bearer ${env.BUILD_RUNNER_TOKEN}`,
      "content-type": "application/json",
      ...(init.headers || {}),
    },
  });
  return response;
}

async function readRecord(env, id) {
  const raw = await env.BUILDS.get(`build:${id}`);
  return raw ? JSON.parse(raw) : null;
}

async function writeRecord(env, record) {
  await env.BUILDS.put(`build:${record.id}`, JSON.stringify(record), { expirationTtl: 86400 });
}

function artifactList(body, id) {
  if (!Array.isArray(body.artifacts)) return [];
  return body.artifacts.map((artifact) => ({
    kind: artifact.kind,
    name: artifact.name,
    size: artifact.size,
    sha256: artifact.sha256,
    slot: artifact.slot ?? null,
    offset: artifact.offset ?? null,
    url: `/artifacts/${id}/${encodeURIComponent(artifact.name)}`,
  }));
}

async function statusFromRunner(env, record) {
  const response = await runnerFetch(env, `/builds/${encodeURIComponent(record.id)}`);
  const body = await response.json().catch(() => null);
  if (!response.ok || !body) {
    record.status = "failed";
    record.error = body?.error || `Runner status failed (${response.status}).`;
    await writeRecord(env, record);
    return record;
  }

  if (body.planHash !== record.planHash || body.layout !== record.layout ||
      body.sourceRevision !== record.sourceRevision ||
      JSON.stringify(sortIds(body.apps || [])) !== JSON.stringify(record.apps) ||
      body.board !== BOARD) {
    record.status = "failed";
    record.error = "Runner output does not match the requested plan.";
    await writeRecord(env, record);
    return record;
  }

  record.status = body.status;
  record.message = body.message || "";
  record.error = body.error || "";
  if (body.status === "ready") {
    const layout = LAYOUTS[record.layout];
    const artifacts = artifactList(body, record.id);
    for (const artifact of artifacts) {
      if (!layout.artifacts.includes(artifact.kind)) {
        record.status = "failed";
        record.error = "Runner returned an artifact type that does not match the layout.";
        break;
      }
      if (!Number.isFinite(artifact.size) || artifact.size <= 0 || !artifact.sha256) {
        record.status = "failed";
        record.error = "Runner artifact is missing size or SHA-256.";
        break;
      }
      const slot = artifact.kind === "merged" ? null : layout.slots[artifact.slot || layout.target];
      const limit = slot ? slot.limit : 8 * 1024 * 1024;
      if (artifact.size > limit) {
        record.status = "failed";
        record.error = `${artifact.kind} image is ${formatMiB(artifact.size - limit)} too large for the selected slot.`;
        break;
      }
    }
    if (record.status === "ready") record.artifacts = artifacts;
  }
  await writeRecord(env, record);
  return record;
}

function publicRecord(record, origin) {
  return {
    id: record.id,
    status: record.status,
    message: record.message || "",
    error: record.error || "",
    board: BOARD,
    layout: record.layout,
    apps: record.apps,
    sourceRevision: record.sourceRevision,
    planHash: record.planHash,
    artifacts: (record.artifacts || []).map((artifact) => ({
      ...artifact,
      url: `${origin}${artifact.url}`,
    })),
  };
}

export default {
  async fetch(request, env) {
    const origin = env.ALLOWED_ORIGIN || "*";
    const url = new URL(request.url);

    if (request.method === "OPTIONS") return new Response(null, { status: 204, headers: cors(origin) });

    if (url.pathname === "/health") {
      return json(200, {
        ok: Boolean(env.SOURCE_REVISION && env.BUILD_RUNNER_URL && env.BUILD_RUNNER_TOKEN && env.BUILDS),
        board: BOARD,
        sourceRevision: env.SOURCE_REVISION || null,
        layouts: Object.keys(LAYOUTS),
        apps: APP_IDS,
      }, origin);
    }

    if (url.pathname === "/builds" && request.method === "POST") {
      if (!env.SOURCE_REVISION || !env.BUILD_RUNNER_URL || !env.BUILD_RUNNER_TOKEN || !env.BUILDS) {
        return fail(503, "Build service is not configured: set SOURCE_REVISION, BUILD_RUNNER_URL, BUILD_RUNNER_TOKEN and the BUILDS KV binding.", origin);
      }
      const body = await request.json().catch(() => null);
      const error = validatePlan(body, env);
      if (error) return fail(400, error, origin);

      const plan = {
        board: BOARD,
        layout: body.layout,
        apps: sortIds(body.apps),
        sourceRevision: env.SOURCE_REVISION,
      };
      const planHash = await computePlanHash(plan);
      if (body.planHash && body.planHash !== planHash) return fail(400, "planHash does not match the plan.", origin);

      const runnerResponse = await runnerFetch(env, "/builds", {
        method: "POST",
        body: JSON.stringify({ ...plan, planHash, schemaVersion: SCHEMA_VERSION }),
      });
      const runnerBody = await runnerResponse.json().catch(() => null);
      if (!runnerResponse.ok || !runnerBody?.id) {
        return fail(502, runnerBody?.error || `Build runner rejected the job (${runnerResponse.status}).`, origin);
      }

      const record = {
        id: String(runnerBody.id),
        status: runnerBody.status === "building" ? "building" : "queued",
        message: runnerBody.message || "",
        error: "",
        layout: plan.layout,
        apps: plan.apps,
        sourceRevision: plan.sourceRevision,
        planHash,
        createdAt: new Date().toISOString(),
      };
      await writeRecord(env, record);
      return json(202, { id: record.id, status: record.status }, origin);
    }

    if (url.pathname.startsWith("/builds/") && request.method === "GET") {
      const id = decodeURIComponent(url.pathname.slice("/builds/".length));
      const record = await readRecord(env, id);
      if (!record) return fail(404, "Unknown build.", origin);
      if (record.status === "queued" || record.status === "building") await statusFromRunner(env, record);
      return json(200, publicRecord(record, new URL(request.url).origin), origin);
    }

    if (url.pathname.startsWith("/artifacts/") && request.method === "GET") {
      const parts = url.pathname.slice("/artifacts/".length).split("/");
      const id = decodeURIComponent(parts.shift() || "");
      const name = decodeURIComponent(parts.join("/"));
      const record = await readRecord(env, id);
      if (!record || record.status !== "ready") return fail(404, "Artifact is not available.", origin);
      if (!(record.artifacts || []).some((artifact) => artifact.name === name)) {
        return fail(404, "Unknown artifact.", origin);
      }
      const response = await runnerFetch(env, `/artifacts/${encodeURIComponent(id)}/${encodeURIComponent(name)}`, { method: "GET" });
      if (!response.ok) return fail(502, `Artifact fetch failed (${response.status}).`, origin);
      return new Response(response.body, {
        status: 200,
        headers: {
          "content-type": "application/octet-stream",
          "content-disposition": `attachment; filename="${name.replace(/"/g, "")}"`,
          ...cors(origin),
        },
      });
    }

    return fail(404, "Not found.", origin);
  },
};
