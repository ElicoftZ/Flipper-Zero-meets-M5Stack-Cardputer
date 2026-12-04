# BLE Detector

Adapted on 2026-11-13 from
[ElicoftZ/Momuntum_Flipper_For_T_Embed](https://github.com/ElicoftZ/Momuntum_Flipper_For_T_Embed/tree/main/applications/main/ble_detector).
The upstream repository provides the accompanying GPL version 3 license.
Source revision: `f04fb27c8da62d73baae295fc629ff05f2d82bce`.
The scanner and result storage have been replaced for Bluedroid and bounded
internal memory. The advertisement parser is based on the upstream parser.

The detector keeps every matching address it sees. The table is allocated on
internal heap and doubles as it fills (32 entries, hard ceiling 256, ~13 KB); a
free-heap guard refuses growth before an allocation can strand the BLE stack and
the header then reads `limit:heap` (or `limit:max` at the ceiling) instead of the
count silently stopping. At the ceiling the oldest entry is reclaimed rather than
rejecting new devices, because phones and earbuds rotate resolvable private
addresses every ~15 minutes and would otherwise fill the table with dead rows.
The scan runs continuously with controller duplicate filtering off, and the table
write rate is bounded per address (one update a second), so RSSI and "last seen"
are at most a second stale instead of freezing between scan restarts.
Results are sorted nearest first and the selection follows the device, not a raw
row index, so the cursor cannot jump to a different device while the order
changes. Results are heuristics, not proof of a device's identity. Scan
responses can be missed.
The table persists until the app exits; category matches for a given address
are retained for that session. Unlike upstream, unmatched advertisements are
not cached, so a name received separately from a match may not be retained.
Bluetooth serial is interrupted while the detector owns the radio. Radio or
memory failures are shown as an error; exit and retry when resources permit.
