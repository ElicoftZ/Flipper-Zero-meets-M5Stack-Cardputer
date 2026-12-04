# Build service contract

The GitHub Pages UI is static. It submits a plan to a small build service and
never sees a GitHub token or builder credential. This folder contains a
reference Cloudflare Worker (`worker.js`); the actual firmware builder is a
separate runner because ESP-IDF builds cannot run on GitHub Pages.

> **Current status:** no build service is deployed and
> `webflasher/build-config.json` has an empty `buildServiceUrl` /
> `sourceRevision`. The UI therefore shows **Build service not configured** and
> does not simulate a build. The planner, slot checks and local image checks
> work offline.

## Browser contract

`POST {buildServiceUrl}/builds`

```json
{
  "board": "m5stack_cardputer_adv",
  "layout": "single",
  "apps": ["dice_app", "tetris"],
  "sourceRevision": "<pinned 40-char SHA>",
  "planHash": "<sha256 of the canonical plan>",
  "schemaVersion": 1
}
```

`planHash` is SHA-256 of this exact JSON shape (keys in this order, apps
sorted):

```json
{"board":"m5stack_cardputer_adv","layout":"single","apps":["dice_app","tetris"],"sourceRevision":"<pinned SHA>"}
```

`GET {buildServiceUrl}/builds/{id}` returns:

```json
{
  "id": "bld_...",
  "status": "queued | building | failed | ready",
  "message": "optional progress text",
  "error": "required when failed",
  "board": "m5stack_cardputer_adv",
  "layout": "single",
  "apps": ["dice_app", "tetris"],
  "sourceRevision": "<pinned SHA>",
  "planHash": "<same hash>",
  "artifacts": [
    {
      "kind": "merged",
      "name": "Flipper-cardputer_adv-merged.bin",
      "size": 3189440,
      "sha256": "<hex>",
      "slot": null,
      "offset": 0,
      "url": "https://.../artifacts/bld_.../Flipper-cardputer_adv-merged.bin"
    }
  ]
}
```

Rules:

- Allowlist `layout` to `single` and `dual`; allowlist every app ID from
  `catalog.mjs` (the Worker mirrors that list).
- Use the server's pinned `SOURCE_REVISION`, not a client-supplied revision.
- Reject a plan whose `planHash` does not match the canonical plan.
- Return only artifacts valid for the layout:
  - `single`: `merged` (flash at `0x0`) and/or `app` (flash at `0x10000`)
  - `dual`: `app` (flash at `0x20000`)
- `size` and `sha256` are mandatory and must describe the bytes at `url`.
- The browser re-checks the actual downloaded size, SHA-256, ESP32-S3 image
  header, partition table (for merged images) and the selected slot limit before
  enabling a Download button. A download therefore means "fits the slot and the
  image header/checksum is valid"; it does **not** mean the image boots.

## Runner contract

The runner receives `POST /builds` with the plan above (plus the Worker's
bearer token) and implements:

1. Check out the pinned commit, not a branch tip.
2. Apply the layout and selected app IDs to the build profile. Required
   components from `catalog.mjs` stay; unselected optional apps are removed.
3. Build with `./build.sh --board cardputer_adv --build-only`.
4. Produce the layout-appropriate artifact(s) and record exact byte size and
   SHA-256.
5. Expose `GET /builds/{id}` and `GET /artifacts/{id}/{name}` to the Worker.

The runner must not return a merged image for a dual-boot build: it would
overwrite the partition table and the second app slot.

## Deploying the reference Worker

1. Create a KV namespace for build records. This proxy Worker does not need an R2
   bucket because it streams artifacts from the runner. Set these Worker
   bindings/secrets:
   - `SOURCE_REVISION` — full commit SHA to build
   - `BUILD_RUNNER_URL` — runner base URL
   - `BUILD_RUNNER_TOKEN` — bearer token for the runner
   - `BUILDS` — KV namespace binding
   - `ALLOWED_ORIGIN` — Pages origin, e.g. `https://elicoftz.github.io`
2. Deploy `worker.js`.
3. Check `GET /health` returns `ok: true` and the expected revision.
4. Set `webflasher/build-config.json`:

```json
{
  "board": "m5stack_cardputer_adv",
  "schemaVersion": 1,
  "buildServiceUrl": "https://<worker>.<account>.workers.dev",
  "sourceRevision": "<same full commit SHA>"
}
```

5. Commit the config. The Pages workflow publishes `webflasher/`; no secret is
   ever placed in it.

If the service is reachable but misconfigured, the UI reports the error returned
by the service. It never turns a failed or missing build into a success.
