import {
  baseBytes,
  knownFirmware,
  launcher,
  layouts,
  optionalApps,
  optionalById,
  referenceBytes,
  requiredComponents,
  unavailableApps,
} from "./catalog.mjs";

export {
  baseBytes,
  knownFirmware,
  launcher,
  layouts,
  optionalApps,
  optionalById,
  referenceBytes,
  requiredComponents,
  unavailableApps,
};

export const KiB = 1024;
export const MiB = 1024 * 1024;

export function formatKiB(bytes) {
  return `${(bytes / KiB).toLocaleString(undefined, { maximumFractionDigits: 1 })} KiB`;
}

export function formatMiB(bytes) {
  return `${(bytes / MiB).toLocaleString(undefined, { minimumFractionDigits: 2, maximumFractionDigits: 2 })} MiB`;
}

export function estimateBuild(selected) {
  const selectedApps = optionalApps.filter((app) => selected.has(app.id));
  const knownBytes = selectedApps.reduce((total, app) => total + (app.bytes ?? 0), 0);
  return {
    bytes: baseBytes + knownBytes,
    knownBytes,
    selectedCount: selectedApps.length,
    unknownCount: selectedApps.filter((app) => app.bytes == null).length,
  };
}

export function sortIds(ids) {
  return [...ids].sort((a, b) => (a < b ? -1 : a > b ? 1 : 0));
}

export async function sha256Hex(data) {
  const bytes = data instanceof Uint8Array ? data : new Uint8Array(data);
  const digest = new Uint8Array(await crypto.subtle.digest("SHA-256", bytes));
  return [...digest].map((byte) => byte.toString(16).padStart(2, "0")).join("");
}

// The build service and the browser must hash this exact object shape.
export function canonicalPlan({ board, layout, apps, sourceRevision }) {
  return JSON.stringify({
    board,
    layout,
    apps: sortIds(apps),
    sourceRevision,
  });
}

export function computePlanHash(plan) {
  return sha256Hex(new TextEncoder().encode(canonicalPlan(plan)));
}

export function validateBuildResponse(response, expected) {
  const errors = [];
  if (response?.status !== "ready") errors.push("Build did not report ready.");
  if (response?.board !== expected.board) errors.push("Build board does not match the request.");
  if (response?.layout !== expected.layout) errors.push("Build layout does not match the request.");
  const apps = Array.isArray(response?.apps) ? sortIds(response.apps) : [];
  if (JSON.stringify(apps) !== JSON.stringify(sortIds(expected.apps))) {
    errors.push("Build app selection does not match the request.");
  }
  if (response?.sourceRevision !== expected.sourceRevision) {
    errors.push("Build source revision does not match the pinned revision.");
  }
  if (response?.planHash !== expected.planHash) {
    errors.push("Build plan hash does not match the requested selection.");
  }
  if (!Array.isArray(response?.artifacts) || response.artifacts.length === 0) {
    errors.push("Build returned no artifacts.");
  }
  return errors;
}

function toBytes(buffer) {
  if (buffer instanceof Uint8Array) return buffer;
  return new Uint8Array(buffer);
}

export function parsePartitionTable(input, offset = 0x8000) {
  const bytes = toBytes(input);
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const entries = [];
  for (let index = 0; index < 95; index++) {
    const at = offset + index * 32;
    if (at + 32 > bytes.length) throw new Error("Partition table is incomplete.");
    if (view.getUint16(at, true) !== 0x50aa) {
      throw new Error(index === 0
        ? "No ESP partition table found at 0x8000."
        : `Invalid partition table entry ${index}.`);
    }
    const type = bytes[at + 2];
    const subtype = bytes[at + 3];
    if (type === 0xff) return entries;
    const partitionOffset = view.getUint32(at + 4, true);
    const size = view.getUint32(at + 8, true);
    const label = new TextDecoder()
      .decode(bytes.subarray(at + 12, at + 28))
      .replace(/\0.*$/, "");
    entries.push({ type, subtype, offset: partitionOffset, size, label });
  }
  throw new Error("Partition table has no end marker.");
}

export async function inspectAppImage(buffer) {
  const bytes = toBytes(buffer);
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  if (bytes.length < 36 || bytes[0] !== 0xe9 || view.getUint16(12, true) !== 9 ||
      view.getUint32(32, true) !== 0xabcd5432) {
    throw new Error("Choose an ESP32-S3 application .bin. A merged flash image cannot be checked as an app.");
  }
  const count = bytes[1];
  if (count < 1 || count > 16) throw new Error("Invalid image segment count.");

  let offset = 24;
  let checksum = 0xef;
  for (let i = 0; i < count; i++) {
    if (offset + 8 > bytes.length) throw new Error("Image segment header is incomplete.");
    const length = view.getUint32(offset + 4, true);
    offset += 8;
    if (length > bytes.length - offset) throw new Error("Image segment is incomplete.");
    for (const end = offset + length; offset < end; offset++) checksum ^= bytes[offset];
  }

  const footer = Math.ceil((offset + 1) / 16) * 16;
  if (footer > bytes.length || bytes[footer - 1] !== checksum) {
    throw new Error("Application image checksum failed.");
  }
  if (bytes[23] === 1) {
    if (footer + 32 > bytes.length) throw new Error("Application image digest is incomplete.");
    const digest = new Uint8Array(await crypto.subtle.digest(
      "SHA-256",
      bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + footer),
    ));
    if (!digest.every((byte, i) => byte === bytes[footer + i])) {
      throw new Error("Application image digest does not match.");
    }
  }
  return bytes.length;
}

export async function inspectMergedImage(buffer, layout) {
  const bytes = toBytes(buffer);
  if (bytes.length < 0x10000) throw new Error("Merged image is too small to contain a partition table.");
  if (bytes[0] !== 0xe9) throw new Error("Merged image does not start with an ESP bootloader image.");
  if (bytes.length > layout.flashBytes) {
    throw new Error(`Merged image is ${formatMiB(bytes.length - layout.flashBytes)} larger than the 8 MiB flash.`);
  }

  const expected = layout.primary;
  const entries = parsePartitionTable(bytes, 0x8000);
  const slot = entries.find((entry) => entry.type === 0 &&
    entry.offset === expected.offset && entry.size === expected.limit);
  if (!slot) {
    throw new Error(
      `Partition table does not contain ${expected.name} at 0x${expected.offset.toString(16).toUpperCase()} ` +
      `with size 0x${expected.limit.toString(16).toUpperCase()}.`,
    );
  }

  const appEnd = Math.min(bytes.length, expected.offset + expected.limit);
  if (appEnd - expected.offset < 32) throw new Error("Embedded application image is missing.");
  const appBytes = bytes.subarray(expected.offset, appEnd);
  const appSize = await inspectAppImage(
    appBytes.buffer.slice(appBytes.byteOffset, appBytes.byteOffset + appBytes.byteLength),
  );
  if (appSize > expected.limit) {
    throw new Error(`Embedded app is ${formatMiB(appSize - expected.limit)} larger than ${expected.name}.`);
  }
  return { fileBytes: bytes.length, appBytes: appSize, slot: expected.name };
}

export async function validateArtifact(artifact, buffer, layout) {
  const bytes = toBytes(buffer);
  if (!layout.artifacts.includes(artifact.kind)) {
    throw new Error(`Artifact type "${artifact.kind}" is not valid for the ${layout.name} layout.`);
  }

  if (artifact.kind === "app") {
    const slotKey = artifact.slot || layout.target;
    const slot = layout[slotKey];
    if (!slot || slot.role !== "app") throw new Error("Artifact targets an unknown app slot.");
    if (Number.isFinite(artifact.offset) && artifact.offset !== slot.offset) {
      throw new Error("Artifact offset does not match the selected slot.");
    }
    const size = await inspectAppImage(bytes);
    if (size > slot.limit) {
      throw new Error(`${slot.name} image is ${formatMiB(size - slot.limit)} too large for the slot.`);
    }
    return {
      size,
      slot: slotKey,
      slotBytes: slot.limit,
      message: `Fits ${slot.name} · ESP32-S3 app image valid · boot not verified`,
    };
  }

  const info = await inspectMergedImage(bytes, layout);
  if (Number.isFinite(artifact.offset) && artifact.offset !== 0) {
    throw new Error("Merged image must flash at 0x0.");
  }
  return {
    size: info.fileBytes,
    slot: null,
    slotBytes: layout.flashBytes,
    message: `Fits 8 MiB flash · partition table matches · embedded app valid · boot not verified`,
  };
}
