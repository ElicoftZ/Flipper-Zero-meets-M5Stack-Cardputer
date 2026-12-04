#pragma once
/* API version advertised to hosts (qFlipper, Flipper Mobile).
 *
 * The mobile app compares this against a required minimum of 0.3 and rejects
 * anything below it; "0.25" reads as older than "0.3" to that comparison even
 * though semver would rank minor 25 above minor 3. Report 0.3, the version the
 * app requires, as the single source of truth for both the BLE characteristic
 * and system_protobuf_version. This changes the advertised version only — the
 * RPC surface is whatever this tree implements. */
#define PROTOBUF_MAJOR_VERSION 0
#define PROTOBUF_MINOR_VERSION 25
#define PROTOBUF_PATCH_VERSION 0
