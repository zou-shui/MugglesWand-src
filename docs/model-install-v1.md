# LAN model install v1

Flash the base application once using the normal OTA path on an ESP32-S3-FH4R2
with the public 4 MB `min_spiffs` layout. Future updates of a trained model use
the normal device HTTP API on the trusted local network. The Console retains
the training data and validates its model manifest locally. Only the inference
parameters and INT8 application model cross the network.

## Discover and read state

`GET /api/capabilities` advertises `model_install_version: 1`. A device without
this field does not accept model-only installs. Its existing capability,
control, and firmware-upgrade paths remain available.

`GET /api/device/model` returns the current status and the target's
`device_id` (12 lowercase hexadecimal characters) and `boot_id` (uint32).
The status fields are:

| Field | Meaning |
| --- | --- |
| `model_install_version` | The protocol version, currently `1` |
| `storage_available` | The data area is supported and safe to write |
| `max_model_bytes` | 57,344 bytes for the TFLite payload |
| `active_model_install_sha256` | SHA-256 of the complete envelope in use, or an empty string for the embedded model |
| `pending_model_install_sha256` | SHA-256 of the envelope staged for the next boot, or an empty string |
| `active_model_sha256` | SHA-256 of the model bytes, when available |
| `active_model_bundle_sha256` | The model package identity supplied by the Console, when available |
| `active_model_kind` | `builtin` for the public embedded model, `personal` for a LAN-installed model |

Hashes are lowercase hexadecimal. Use the **complete envelope hash** as the
install receipt, since it covers the model, the preprocessing profile,
normalization, and duration. The model byte hash is computed by the firmware.
The named model bundle hash is a label from the Console's validated manifest.
No endpoint reads out the stored model or the normalization values.

## Stage a model

Send `POST /api/device/model` with these headers:

| Header | Value |
| --- | --- |
| `Content-Type` | `application/octet-stream` |
| `Content-Length` | Exact decimal body size, up to 57,432 bytes |
| `X-Wand-Device-Id` | The selected device ID |
| `X-Wand-Boot-Id` | The decimal boot ID just read from that device |
| `X-Wand-Model-SHA256` | SHA-256 of the complete request body |

The body consists of an 88-byte header and the original TFLite file. In Python,
encode the header with `struct.pack("<4sI32s32s4f", ...)` and these values in
order:

1. `b"MWM1"`
2. Motion duration in milliseconds, 1,000 to 5,000 in steps of 500
3. The 32 raw SHA-256 bytes for `smooth100-v3`, from the Console manifest
4. The 32 raw model-bundle SHA-256 bytes from the same manifest
5. Four little-endian binary32 values in order `mean[0], mean[1], std[0], std[1]`

Normalization values must be finite, with positive standard deviations. The
current V3 profile hash is
`dba4c4e518214314fa877eb56835b596cb64b17afdc652058442f9b07c400298`.
The model must be a compatible single-graph TFLite Micro model with INT8
input `[1,100,2]` and INT8 output `[1,13]`. IDs 0–12 keep their current
mapping, and the confidence threshold is 0.6. The firmware checks the graph
and its supported operators, allocates the tensors, and runs a probe before
writing the model.

| Status | Meaning |
| --- | --- |
| `202` | The exact envelope is staged and verified on flash |
| `200` | The exact envelope is already active |
| `400` | Invalid headers, incomplete request, or mismatched envelope hash |
| `409` | Wrong device or boot, device busy, or a different model already staged |
| `413` | Body size exceeds the device limit |
| `415` | Incorrect media type |
| `422` | Model, normalization, or preprocessing is incompatible |
| `503` | Storage or memory is unavailable |

Responses with status 200 or 202 have the same fields as the status request.
Error responses include `error`. Repeating the same envelope on the same
boot is safe. If the outcome is uncertain, read state before sending again.
A capture session or firmware maintenance may temporarily block the write.

## Activate and confirm

After staging, read `next_action` from `GET /api/device/telemetry` and reboot
with the existing `POST /api/device/actions` JSON operation. Use
`device_id`, `boot_id`, and `request_id` (the observed `next_action`), with
`action: "reboot"`. Rediscover the same physical device after it starts.
Installation is complete when `GET /api/device/model` reports the expected
`active_model_install_sha256`. A staging receipt alone does not establish
activation. If the staged model cannot load, boot tries the previous valid
model, then the embedded model. Bindings and configuration stay in their
existing storage.

## Flash layout and memory

Normal initial OTA writes the application into one of the existing
1,966,080-byte OTA slots. The partition table, NVS, OTA metadata, and crash
dump partition keep their existing addresses and sizes. The model installer
uses the otherwise unused `spiffs` data area at `0x3d0000`, size
`0x20000`, as two raw 64 KiB slots. Each slot has a 4,096-byte metadata
sector and a 61,440-byte payload area. A maximum-size envelope uses 57,432
payload bytes, leaving 4,008 bytes. A different layout, encrypted partition,
or unknown existing contents before the first install leave model writes
unavailable. Once claimed, both slots are reserved for the model installer.

An upload uses one bounded buffer in PSRAM, and a second 50 KiB arena is used
to probe the new model independently of live inference. Active model bytes
also stay in PSRAM. At the protocol maximum these two buffers and two
arenas use 217,264 bytes combined, excluding allocator overhead and the
existing IMU, preprocessing, and network buffers. The running interpreter
keeps its own arena while the candidate is checked.

The inactive slot is erased and written first. Firmware checks the stored
payload digest before writing the slot's commit record. After a reboot, the
commit record and payload digest are checked before loading the newest
compatible record. The previous slot remains readable during an interrupted
write. A lost acknowledgement is resolved by reading the device's model state.
